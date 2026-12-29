/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#include "argv.h"
#include "control.h"
#include "ipmi.h"
#include "settings.h"
#include "terminal/terminal.h"

#include <guacamole/client.h>
#include <guacamole/error.h>
#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/recording.h>
#include <guacamole/string.h>
#include <guacamole/thread.h>
#include <guacamole/timestamp.h>
#include <ipmiconsole.h>

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/**
 * The maximum time to wait for SOL output in a single poll() of the read
 * loop, in milliseconds. This bounds how long the client thread takes to
 * notice that the connection is stopping.
 */
#define GUAC_IPMI_READ_POLL_TIMEOUT 250

/**
 * The interval at which the status of a SOL session being established is
 * checked, in milliseconds.
 */
#define GUAC_IPMI_ESTABLISH_POLL_INTERVAL 100

/**
 * The interval, in milliseconds, at which the client thread checks whether
 * the connection is stopping while waiting for the hostname to resolve.
 */
#define GUAC_IPMI_RESOLVE_INTERVAL 100

/**
 * The state of one hostname resolution, shared between the client thread and
 * the detached resolver thread performing it. Whichever of the two finishes
 * with it last frees it: the resolver if the client thread abandoned it, the
 * client thread otherwise. The resolver thread touches nothing else, so that
 * it may safely outlive the connection (the module pin keeps its code
 * mapped).
 */
typedef struct guac_ipmi_resolution {

    /**
     * Lock guarding every field below.
     */
    pthread_mutex_t lock;

    /**
     * Signalled when the resolver thread has finished.
     */
    pthread_cond_t finished_cond;

    /**
     * The hostname to resolve.
     */
    char* hostname;

    /**
     * The resolved numeric address, valid once finished is set and error is
     * zero.
     */
    char address[NI_MAXHOST];

    /**
     * Zero if the hostname was resolved, otherwise the getaddrinfo() error
     * code, valid once finished is set.
     */
    int error;

    /**
     * Whether the resolver thread has finished.
     */
    bool finished;

    /**
     * Whether the client thread stopped waiting, leaving the resolver thread
     * to free this structure.
     */
    bool abandoned;

} guac_ipmi_resolution;

/**
 * The longest time, in milliseconds, the client thread waits for the owner's
 * protocol version to become known before deciding whether the owner can be
 * prompted for credentials.
 */
#define GUAC_IPMI_OWNER_VERSION_TIMEOUT 2000

/**
 * The interval, in milliseconds, at which the owner's protocol version is
 * checked while waiting for it to become known.
 */
#define GUAC_IPMI_OWNER_VERSION_INTERVAL 10

/**
 * Write the entire buffer given to the specified file descriptor, retrying the
 * write automatically if necessary.
 *
 * @param fd
 *     The file descriptor to write to.
 *
 * @param buffer
 *     The buffer to write.
 *
 * @param size
 *     The number of bytes from the buffer to write.
 *
 * @return
 *     The number of bytes written (equal to size) on success, or a value not
 *     equal to size if an error occurs which prevents all future writes.
 */
static int __guac_ipmi_write_all(int fd, const char* buffer, int size) {

    int remaining = size;
    while (remaining > 0) {

        /* Attempt to write data */
        int ret_val;
        GUAC_RETRY_EINTR(ret_val, write(fd, buffer, remaining));

        /* Continue with whatever data remains after a partial write */
        if (ret_val > 0) {
            remaining -= ret_val;
            buffer += ret_val;
            continue;
        }

        /* If the write would block (should the libipmiconsole descriptor ever
         * be non-blocking), wait for it to become writable and retry rather
         * than dropping input; any other error, or EOF, is fatal. */
        if (ret_val < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int wait_result;
            GUAC_RETRY_EINTR(wait_result, poll(&pfd, 1, -1));
            if (wait_result < 0)
                return -1;
            continue;
        }

        return -1;

    }

    return size;

}

/**
 * Returns whether the IPMI client thread should stop: either the free handler
 * has begun teardown, or the client is no longer running.
 *
 * @param client
 *     The guac_client associated with the IPMI connection.
 *
 * @return
 *     true if the client thread should stop, false otherwise.
 */
static bool __guac_ipmi_should_stop(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    pthread_mutex_lock(&ipmi_client->state_lock);
    bool stopping = ipmi_client->stopping;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    return stopping || client->state != GUAC_CLIENT_RUNNING;

}

/**
 * Waits for data on the given file descriptor for up to
 * GUAC_IPMI_READ_POLL_TIMEOUT milliseconds.
 *
 * @param console_fd
 *     The file descriptor to wait for.
 *
 * @return
 *     A value greater than zero on success, zero on timeout, and less than
 *     zero on error.
 */
static int __guac_ipmi_wait(int console_fd) {

    /* Build array of file descriptors */
    struct pollfd fds[] = {{
        .fd      = console_fd,
        .events  = POLLIN,
        .revents = 0,
    }};

    int wait_result;

    GUAC_RETRY_EINTR(wait_result,
            poll(fds, 1, GUAC_IPMI_READ_POLL_TIMEOUT));

    return wait_result;

}

/**
 * Input thread, started by the main IPMI client thread. This thread
 * continuously reads from the terminal's STDIN and transfers all read data to
 * the SOL session.
 *
 * @param data
 *     The current guac_client instance.
 *
 * @return
 *     Always NULL.
 */
static void* __guac_ipmi_input_thread(void* data) {

    guac_client* client = (guac_client*) data;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    char buffer[8192];
    int bytes_read;

    /* Forward all data read from the terminal to the serial console */
    while ((bytes_read = guac_terminal_read_stdin(ipmi_client->term, buffer,
                    sizeof(buffer))) > 0) {
        if (__guac_ipmi_write_all(ipmi_client->console_fd, buffer, bytes_read)
                != bytes_read)
            break;
    }

    return NULL;

}

/**
 * Maps a guac_ipmi_privilege_level to the corresponding libipmiconsole
 * IPMICONSOLE_PRIVILEGE_* constant. This is the SOL-path counterpart to the
 * chassis path's guac_ipmi_map_privilege_level(); the internal enum values are
 * independent of either library, so the value must be translated here rather
 * than passed through raw.
 *
 * @param privilege_level
 *     The privilege level to map.
 *
 * @return
 *     The equivalent IPMICONSOLE_PRIVILEGE_* constant, or -1 if the given
 *     privilege level is not recognized. There is deliberately no fallback
 *     level, so that an unrecognized value can never be mapped to a privilege
 *     the administrator did not request.
 */
static int guac_ipmi_map_privilege_level_ipmiconsole(
        guac_ipmi_privilege_level privilege_level) {

    switch (privilege_level) {

        case GUAC_IPMI_PRIVILEGE_USER:
            return IPMICONSOLE_PRIVILEGE_USER;

        case GUAC_IPMI_PRIVILEGE_OPERATOR:
            return IPMICONSOLE_PRIVILEGE_OPERATOR;

        case GUAC_IPMI_PRIVILEGE_ADMIN:
            return IPMICONSOLE_PRIVILEGE_ADMIN;

        default:
            return -1;

    }

}

/**
 * Establishes the IPMI 2.0 Serial-over-LAN session described by the given
 * client's settings, waiting until the session has been established, an error
 * occurs, or the connection begins stopping. The context is submitted to the
 * engine without blocking, and its status is checked every
 * GUAC_IPMI_ESTABLISH_POLL_INTERVAL milliseconds, so that teardown never waits
 * for the libipmiconsole session timeout. The libipmiconsole engine must
 * already have been initialized.
 *
 * @param client
 *     The guac_client whose settings describe the SOL session to establish.
 *
 * @return
 *     The established libipmiconsole context on success, or NULL on failure
 *     (with the connection aborted) or if the connection began stopping first.
 */
static ipmiconsole_ctx_t __guac_ipmi_create_session(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    /* Refuse to establish a session at an unrecognized privilege level rather
     * than guessing one */
    int privilege_level =
        guac_ipmi_map_privilege_level_ipmiconsole(settings->privilege_level);
    if (privilege_level < 0) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                "Invalid IPMI privilege level.");
        return NULL;
    }

    /* IPMI authentication and protocol configuration. Values of < 0 (or NULL)
     * request the libipmiconsole defaults. */
    struct ipmiconsole_ipmi_config ipmi_config = {
        .username         = settings->username,
        .password         = settings->password,
        .k_g              = (unsigned char*) settings->k_g,
        .k_g_len          = settings->k_g_length,
        .privilege_level  = privilege_level,
        .cipher_suite_id  = settings->cipher_suite,
        .workaround_flags = settings->sol_workaround_flags
    };

    struct ipmiconsole_protocol_config protocol_config = {
        .session_timeout_len                  =
            settings->timeout > 0 ? settings->timeout * 1000 : -1,
        .retransmission_timeout_len           = -1,
        .retransmission_backoff_count         = -1,
        .keepalive_timeout_len                =
            settings->keepalive_interval > 0
                ? settings->keepalive_interval * 1000 : -1,
        .retransmission_keepalive_timeout_len = -1,
        .acceptable_packet_errors_count       = -1,
        .maximum_retransmission_count         = -1
    };

    struct ipmiconsole_engine_config engine_config = {
        .engine_flags   = 0,
        .behavior_flags = 0,
        .debug_flags    = 0
    };

    /* Create the SOL context */
    ipmiconsole_ctx_t ctx = ipmiconsole_ctx_create(settings->address,
            &ipmi_config, &protocol_config, &engine_config);
    if (ctx == NULL) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                "IPMI console context allocation failed.");
        return NULL;
    }

    /* Select the requested SOL payload instance */
    unsigned int instance = settings->sol_payload_instance;
    if (ipmiconsole_ctx_set_config(ctx,
                IPMICONSOLE_CTX_CONFIG_OPTION_SOL_PAYLOAD_INSTANCE,
                &instance) < 0)
        guac_client_log(client, GUAC_LOG_WARNING, "Unable to set SOL payload "
                "instance; using the default.");

    /* Begin establishing the SOL session without blocking. libipmiconsole
     * will, by default, attempt to deactivate any pre-existing SOL session on
     * the BMC ("SOL already active"). */
    if (ipmiconsole_engine_submit(ctx, NULL, NULL) < 0) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_UPSTREAM_ERROR,
                "Unable to establish IPMI SOL session: %s",
                ipmiconsole_ctx_errormsg(ctx));
        ipmiconsole_ctx_destroy(ctx);
        return NULL;
    }

    /* Wait for the session to be established, giving up as soon as the
     * connection begins stopping. The libipmiconsole session timeout still
     * bounds the wait otherwise. */
    for (;;) {

        ipmiconsole_ctx_status_t status = ipmiconsole_ctx_status(ctx);

        if (status == IPMICONSOLE_CTX_STATUS_SOL_ESTABLISHED)
            return ctx;

        if (status == IPMICONSOLE_CTX_STATUS_ERROR
                || status == IPMICONSOLE_CTX_STATUS_SOL_ERROR) {
            if (!__guac_ipmi_should_stop(client))
                guac_client_abort(client, GUAC_PROTOCOL_STATUS_UPSTREAM_ERROR,
                        "Unable to establish IPMI SOL session: %s",
                        ipmiconsole_ctx_errormsg(ctx));
            ipmiconsole_ctx_destroy(ctx);
            return NULL;
        }

        if (__guac_ipmi_should_stop(client)) {
            guac_client_log(client, GUAC_LOG_DEBUG, "Connection stopping; "
                    "abandoning IPMI SOL session establishment.");
            ipmiconsole_ctx_destroy(ctx);
            return NULL;
        }

        guac_timestamp_msleep(GUAC_IPMI_ESTABLISH_POLL_INTERVAL);

    }

}

/**
 * Callback for guac_client_for_owner() which records the owner as the
 * requester of the given job, so that it is logged on their behalf.
 *
 * @param user
 *     The owner of the connection, or NULL if the owner has left.
 *
 * @param data
 *     The guac_ipmi_job to update.
 *
 * @return
 *     Always NULL.
 */
static void* __guac_ipmi_set_owner_requester(guac_user* user, void* data) {

    guac_ipmi_job* job = (guac_ipmi_job*) data;

    if (user != NULL)
        guac_ipmi_job_set_requester(job, user);
    else
        guac_strlcpy(job->requester_name, "connect-time",
                sizeof(job->requester_name));

    return NULL;

}

/**
 * Frees the given resolution state.
 *
 * @param resolution
 *     The resolution state to free.
 */
static void __guac_ipmi_resolution_free(guac_ipmi_resolution* resolution) {
    pthread_cond_destroy(&resolution->finished_cond);
    pthread_mutex_destroy(&resolution->lock);
    guac_mem_free(resolution->hostname);
    guac_mem_free(resolution);
}

/**
 * Resolves the given hostname to a numeric address, preferring the first
 * IPv4 address over IPv6 addresses.
 *
 * @param hostname
 *     The hostname (or numeric address) to resolve.
 *
 * @param flags
 *     Additional getaddrinfo() flags, such as AI_NUMERICHOST.
 *
 * @param address
 *     The buffer receiving the numeric address.
 *
 * @param size
 *     The size of the address buffer, in bytes.
 *
 * @return
 *     Zero on success, or a getaddrinfo() error code.
 */
static int __guac_ipmi_resolve(const char* hostname, int flags,
        char* address, size_t size) {

    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_DGRAM,
        .ai_flags = flags
    };

    struct addrinfo* results;
    int error = getaddrinfo(hostname, NULL, &hints, &results);
    if (error)
        return error;

    struct addrinfo* chosen = NULL;
    for (struct addrinfo* current = results; current != NULL;
            current = current->ai_next) {

        if (current->ai_family == AF_INET) {
            chosen = current;
            break;
        }

        if (current->ai_family == AF_INET6 && chosen == NULL)
            chosen = current;

    }

    if (chosen == NULL)
        error = EAI_FAMILY;
    else
        error = getnameinfo(chosen->ai_addr, chosen->ai_addrlen, address,
                size, NULL, 0, NI_NUMERICHOST);

    freeaddrinfo(results);
    return error;

}

/**
 * Detached thread which resolves the hostname of the given resolution state,
 * then either signals the waiting client thread or, if it was abandoned,
 * frees the state.
 *
 * @param data
 *     The guac_ipmi_resolution.
 *
 * @return
 *     Always NULL.
 */
static void* __guac_ipmi_resolver_thread(void* data) {

    guac_ipmi_resolution* resolution = (guac_ipmi_resolution*) data;

    char address[NI_MAXHOST];
    int error = __guac_ipmi_resolve(resolution->hostname, 0, address,
            sizeof(address));

    pthread_mutex_lock(&resolution->lock);

    resolution->error = error;
    if (!error)
        guac_strlcpy(resolution->address, address,
                sizeof(resolution->address));

    resolution->finished = true;
    bool abandoned = resolution->abandoned;
    pthread_cond_signal(&resolution->finished_cond);

    pthread_mutex_unlock(&resolution->lock);

    if (abandoned)
        __guac_ipmi_resolution_free(resolution);

    return NULL;

}

/**
 * Resolves the configured hostname to the numeric address that every IPMI
 * session connects to, storing it in the settings. Neither libipmiconsole nor
 * libfreeipmi then performs name resolution, which cannot be interrupted and
 * would otherwise delay teardown. A numeric address is used as is. A name is
 * resolved by a detached thread, waited for in short steps so that the wait
 * ends as soon as the connection begins stopping, or once the SOL timeout
 * elapses.
 *
 * @param client
 *     The client whose hostname should be resolved.
 *
 * @return
 *     Zero if the hostname was resolved, non-zero if it could not be (with
 *     the connection aborted) or the connection began stopping.
 */
static int __guac_ipmi_resolve_hostname(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    char address[NI_MAXHOST];

    /* A numeric address needs no lookup */
    if (__guac_ipmi_resolve(settings->hostname, AI_NUMERICHOST, address,
                sizeof(address)) == 0) {
        settings->address = guac_strdup(address);
        return 0;
    }

    guac_ipmi_resolution* resolution =
        guac_mem_zalloc(sizeof(guac_ipmi_resolution));
    pthread_mutex_init(&resolution->lock, NULL);
    pthread_condattr_t cond_attr;
    pthread_condattr_init(&cond_attr);
    pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
    pthread_cond_init(&resolution->finished_cond, &cond_attr);
    pthread_condattr_destroy(&cond_attr);
    resolution->hostname = guac_strdup(settings->hostname);

    pthread_t resolver;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int created = pthread_create(&resolver, &attr,
            __guac_ipmi_resolver_thread, resolution);
    pthread_attr_destroy(&attr);

    if (created != 0) {
        __guac_ipmi_resolution_free(resolution);
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                "Unable to start hostname resolution.");
        return 1;
    }

    int timeout = settings->timeout > 0
            ? settings->timeout : GUAC_IPMI_DEFAULT_TIMEOUT;
    guac_timestamp deadline = guac_timestamp_current() + timeout * 1000;

    pthread_mutex_lock(&resolution->lock);

    while (!resolution->finished) {

        if (__guac_ipmi_should_stop(client)
                || guac_timestamp_current() >= deadline)
            break;

        struct timespec wake;
        clock_gettime(CLOCK_MONOTONIC, &wake);
        wake.tv_nsec += GUAC_IPMI_RESOLVE_INTERVAL * 1000000L;
        if (wake.tv_nsec >= 1000000000L) {
            wake.tv_sec++;
            wake.tv_nsec -= 1000000000L;
        }

        pthread_cond_timedwait(&resolution->finished_cond, &resolution->lock,
                &wake);

    }

    /* Leave an unfinished lookup to the resolver thread, which frees the
     * state when it returns */
    if (!resolution->finished) {

        resolution->abandoned = true;
        pthread_mutex_unlock(&resolution->lock);

        if (!__guac_ipmi_should_stop(client))
            guac_client_abort(client, GUAC_PROTOCOL_STATUS_UPSTREAM_NOT_FOUND,
                    "Unable to resolve hostname \"%s\": no answer within "
                    "%i seconds.", settings->hostname, timeout);
        return 1;

    }

    int error = resolution->error;
    if (!error)
        settings->address = guac_strdup(resolution->address);
    pthread_mutex_unlock(&resolution->lock);
    __guac_ipmi_resolution_free(resolution);

    if (error) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_UPSTREAM_NOT_FOUND,
                "Unable to resolve hostname \"%s\": %s", settings->hostname,
                gai_strerror(error));
        return 1;
    }

    guac_client_log(client, GUAC_LOG_DEBUG, "Resolved hostname \"%s\" to "
            "%s.", settings->hostname, settings->address);
    return 0;

}

/**
 * Callback for guac_client_for_owner() which returns the protocol version of
 * the owner.
 *
 * @param user
 *     The owner of the connection, or NULL if the owner has left.
 *
 * @param data
 *     Unused.
 *
 * @return
 *     The owner's guac_protocol_version, cast to a pointer, or
 *     GUAC_PROTOCOL_VERSION_UNKNOWN if there is no owner.
 */
static void* __guac_ipmi_owner_version(guac_user* user, void* data) {

    if (user == NULL)
        return (void*) ((intptr_t) GUAC_PROTOCOL_VERSION_UNKNOWN);

    return (void*) ((intptr_t) user->info.protocol_version);

}

/**
 * Ensures the connection has the credentials it needs before anything touches
 * the BMC. If anonymous access is allowed, or both the username and password
 * are non-empty, the connection continues as configured. Otherwise the owner
 * is prompted for each blank (missing or empty) value with a "required"
 * instruction, and the wait lasts until the values arrive or the connection
 * begins stopping. The connection is aborted as unauthorized if the owner
 * cannot be prompted (a read-only owner, or a client without "required"
 * support), or if the prompt ends without the owner supplying a non-empty
 * value for each (libguac also ends it when another user sends a value, which
 * is refused).
 *
 * @param client
 *     The client whose credentials may be blank.
 *
 * @return
 *     Zero if the connection should continue, non-zero if it began stopping
 *     while waiting or was aborted because the credentials were not
 *     supplied.
 */
static int __guac_ipmi_prompt_credentials(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    if (guac_ipmi_credentials_complete(settings))
        return 0;

    /* libguac records the owner's protocol version only after the join
     * handler (which started this thread) returns, so wait briefly for it
     * before asking whether the owner supports "required". This also lets
     * the owner finish joining, so that an abort below reaches it. */
    for (int waited = 0; waited < GUAC_IPMI_OWNER_VERSION_TIMEOUT;
            waited += GUAC_IPMI_OWNER_VERSION_INTERVAL) {

        if (__guac_ipmi_should_stop(client))
            return 1;

        if ((intptr_t) guac_client_for_owner(client,
                    __guac_ipmi_owner_version, NULL)
                != GUAC_PROTOCOL_VERSION_UNKNOWN)
            break;

        guac_timestamp_msleep(GUAC_IPMI_OWNER_VERSION_INTERVAL);

    }

    /* A read-only owner has no argv handler, so could never answer */
    if (settings->read_only) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_CLIENT_UNAUTHORIZED,
                "A username and password are required, and a read-only "
                "connection owner cannot be prompted for them.");
        return 1;
    }

    if (!guac_client_owner_supports_required(client)) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_CLIENT_UNAUTHORIZED,
                "A username and password are required, and the connection "
                "owner's client cannot be prompted for them.");
        return 1;
    }

    const char* params[3] = { NULL };
    int count = 0;

    if (settings->username == NULL || *settings->username == '\0') {
        guac_argv_register(GUAC_IPMI_ARGV_USERNAME,
                guac_ipmi_argv_credential_callback, NULL,
                GUAC_ARGV_OPTION_ONCE);
        params[count++] = GUAC_IPMI_ARGV_USERNAME;
    }

    if (settings->password == NULL || *settings->password == '\0') {
        guac_argv_register(GUAC_IPMI_ARGV_PASSWORD,
                guac_ipmi_argv_credential_callback, NULL,
                GUAC_ARGV_OPTION_ONCE);
        params[count++] = GUAC_IPMI_ARGV_PASSWORD;
    }

    guac_client_owner_send_required(client, params);

    /* The values are stored in the settings before guac_argv_await()
     * returns, which is non-zero only if the free handler called
     * guac_argv_stop() */
    if (guac_argv_await(params))
        return 1;

    /* An empty answer counts as missing. libguac also counts a refused value
     * as received, so a value sent by any user other than the owner ends the
     * wait with the setting still unset. */
    if (!guac_ipmi_credentials_complete(settings)) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_CLIENT_UNAUTHORIZED,
                "A username and password were not supplied by the "
                "connection owner.");
        return 1;
    }

    return 0;

}

void* guac_ipmi_client_thread(void* data) {

    guac_client* client = (guac_client*) data;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    guac_thread input_thread;
    char buffer[8192];
    int wait_result;

    /* Obtain any missing credentials before anything touches the BMC */
    if (__guac_ipmi_prompt_credentials(client)) {
        guac_client_log(client, GUAC_LOG_DEBUG, "Connection stopped before "
                "credentials were obtained.");
        return NULL;
    }

    /* Resolve the hostname once, before any IPMI session is opened; both the
     * SOL session and the chassis worker connect to the resulting address */
    if (__guac_ipmi_resolve_hostname(client)) {
        guac_ipmi_status_set_sol(client, GUAC_IPMI_SOL_DISCONNECTED);
        return NULL;
    }

    guac_client_set_info(client, &(guac_client_info) {
        .username = settings->username,
        .hostname = settings->hostname
    });

    /* Set up screen recording, if requested */
    if (settings->recording_path != NULL) {
        ipmi_client->recording = guac_recording_create(client,
                settings->recording_path,
                settings->recording_name,
                settings->create_recording_path,
                !settings->recording_exclude_output,
                !settings->recording_exclude_mouse,
                0, /* Touch events not supported */
                settings->recording_include_keys,
                settings->recording_write_existing,
                settings->recording_include_clipboard);
    }

    /* Create terminal options with required parameters */
    guac_terminal_options* options = guac_terminal_options_create(
            settings->width, settings->height, settings->resolution);

    /* Set optional parameters */
    options->disable_copy = settings->disable_copy;
    options->max_scrollback = settings->max_scrollback;
    options->font_name = settings->font_name;
    options->font_size = settings->font_size;
    options->color_scheme = settings->color_scheme;
    options->backspace = settings->backspace;
    options->linux_console_keys = (strcmp(settings->terminal_type, "linux") == 0);

    /* Create terminal */
    ipmi_client->term = guac_terminal_create(client, options);

    /* Free options struct now that it's been used */
    guac_mem_free(options);

    /* Fail if terminal init failed */
    if (ipmi_client->term == NULL) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                "Terminal initialization failed");
        return NULL;
    }

    /* Send current values of exposed arguments to owner only */
    guac_client_for_owner(client, guac_ipmi_send_current_argv, NULL);

    /* Set up typescript, if requested */
    if (settings->typescript_path != NULL) {
        guac_terminal_create_typescript(ipmi_client->term,
                settings->typescript_path,
                settings->typescript_name,
                settings->create_typescript_path,
                settings->typescript_write_existing);
    }

    /* Initialize the libipmiconsole engine. guacd forks a dedicated process per
     * connection, so this engine is private to this connection despite being
     * process-global to libipmiconsole. */
    if (ipmiconsole_engine_init(0, 0) < 0) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                "Unable to initialize IPMI console engine.");
        return NULL;
    }

    /* Establish the SOL session. The context stays local until it is
     * published below, so that only a published context is ever destroyed by
     * the free handler. */
    ipmiconsole_ctx_t ctx = __guac_ipmi_create_session(client);
    if (ctx == NULL) {
        /* Already aborted within __guac_ipmi_create_session(), if needed */
        ipmiconsole_engine_teardown(0);
        guac_ipmi_status_set_sol(client, GUAC_IPMI_SOL_DISCONNECTED);
        return NULL;
    }

    /* Retrieve the file descriptor used to read/write the serial console */
    int console_fd = ipmiconsole_ctx_fd(ctx);
    if (console_fd < 0) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_UPSTREAM_ERROR,
                "Unable to retrieve IPMI SOL file descriptor.");
        ipmiconsole_ctx_destroy(ctx);
        ipmiconsole_engine_teardown(0);
        guac_ipmi_status_set_sol(client, GUAC_IPMI_SOL_DISCONNECTED);
        return NULL;
    }

    /* Publish the context, descriptor and connected state together, unless
     * the free handler has already begun teardown (in which case it will not
     * look at them again) */
    pthread_mutex_lock(&ipmi_client->state_lock);
    bool stopping = ipmi_client->stopping;
    if (!stopping) {
        ipmi_client->console_ctx = ctx;
        ipmi_client->console_fd = console_fd;
        ipmi_client->sol_state = GUAC_IPMI_SOL_CONNECTED;
    }
    pthread_mutex_unlock(&ipmi_client->state_lock);

    if (stopping) {
        close(console_fd);
        ipmiconsole_ctx_destroy(ctx);
        ipmiconsole_engine_teardown(0);
        return NULL;
    }

    guac_client_log(client, GUAC_LOG_INFO, "IPMI SOL session established.");
    guac_ipmi_status_set_sol(client, GUAC_IPMI_SOL_CONNECTED);

    /* Allow the terminal to begin rendering immediately, before any
     * (potentially slow) pre-connect chassis actions are applied. SOL output
     * produced during those actions is buffered by the libipmiconsole engine
     * and rendered once the read loop below begins. */
    guac_terminal_start(ipmi_client->term);

    /* Start the chassis worker. Its first job applies any configured boot
     * device override and power action (establishing the console before
     * powering the system on lets the user observe the earliest stages of
     * boot) and then reads the power state for every user. Being first, it
     * runs before any job requested by a user. */
    guac_ipmi_job connect_job = {
        .type = GUAC_IPMI_JOB_CONNECT_ACTIONS,
        .action = settings->power_on_connect
    };

    /* The connect-time actions are logged as requested by the owner */
    guac_client_for_owner(client, __guac_ipmi_set_owner_requester,
            &connect_job);

    /* The current boot device is read and the worker started under
     * state_lock, so that a boot device set through argv in the meantime is
     * either applied by this job or submitted to the started worker */
    pthread_mutex_lock(&ipmi_client->state_lock);
    connect_job.boot = ipmi_client->boot_device;
    connect_job.boot_persistent = ipmi_client->boot_persistent;
    guac_ipmi_worker_start(ipmi_client->worker, settings, &connect_job);
    pthread_mutex_unlock(&ipmi_client->state_lock);

    /* Start input thread */
    if (guac_thread_create(&input_thread, __guac_ipmi_input_thread,
                (void*) client, "ipmi-stdin")) {
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                "Unable to start input thread");
        return NULL;
    }

    /* While data is available, write SOL output to the terminal, until the
     * SOL session ends or the connection begins stopping */
    while (!__guac_ipmi_should_stop(client)
            && (wait_result = __guac_ipmi_wait(console_fd)) >= 0) {

        /* Resume waiting if no data is available */
        if (wait_result == 0)
            continue;

        int bytes_read;
        GUAC_RETRY_EINTR(bytes_read, read(console_fd, buffer, sizeof(buffer)));
        if (bytes_read <= 0)
            break;

        guac_terminal_write(ipmi_client->term, buffer, bytes_read);

    }

    guac_ipmi_status_set_sol(client, GUAC_IPMI_SOL_DISCONNECTED);

    /* If the SOL session ended on its own (for example, because another
     * console took over the SOL payload, or the BMC stopped responding),
     * report why. A disconnect initiated on this side is not an error. */
    if (!__guac_ipmi_should_stop(client))
        guac_client_abort(client, GUAC_PROTOCOL_STATUS_UPSTREAM_UNAVAILABLE,
                "IPMI SOL session lost: %s", ipmiconsole_ctx_errormsg(ctx));

    /* Kill client and wait for input thread to die */
    guac_client_stop(client);
    guac_thread_join(&input_thread, NULL);

    guac_client_log(client, GUAC_LOG_INFO, "IPMI connection ended.");
    return NULL;

}
