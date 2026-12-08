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

/* Required for dladdr() and Dl_info */
#define _GNU_SOURCE

#include "argv.h"
#include "client.h"
#include "control.h"
#include "ipmi.h"
#include "settings.h"
#include "terminal/terminal.h"
#include "user.h"
#include "worker.h"

#include <dlfcn.h>
#include <langinfo.h>
#include <locale.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <guacamole/argv.h>
#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/recording.h>
#include <guacamole/socket.h>

#include <ipmiconsole.h>

/**
 * A pending join handler implementation that will synchronize the connection
 * state for all pending users prior to them being promoted to full user.
 *
 * @param client
 *     The client whose pending users are about to be promoted.
 *
 * @return
 *     Always zero.
 */
static int guac_ipmi_join_pending_handler(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    /* Synchronize the terminal state to all pending users */
    if (ipmi_client->term != NULL) {
        guac_socket* broadcast_socket = client->pending_socket;
        guac_terminal_sync_users(ipmi_client->term, client, broadcast_socket);
        guac_socket_flush(broadcast_socket);

        /* Each user is sent only the arguments they may change */
        guac_client_foreach_pending_user(client, guac_ipmi_send_current_argv,
                NULL);
    }

    /* Resend the chassis state, in case it changed while they joined */
    guac_ipmi_status_sync_pending(client);

    return 0;

}

int guac_client_init(guac_client* client) {

    /* Set client args */
    client->args = GUAC_IPMI_CLIENT_ARGS;

    /* Allocate client instance data */
    guac_ipmi_client* ipmi_client = guac_mem_zalloc(sizeof(guac_ipmi_client));
    client->data = ipmi_client;

    /* Init IPMI client */
    ipmi_client->console_fd = -1;
    ipmi_client->sol_state = GUAC_IPMI_SOL_CONNECTING;
    ipmi_client->power_state = GUAC_IPMI_POWER_STATE_UNKNOWN;
    ipmi_client->power_pending = GUAC_IPMI_POWER_NONE;
    ipmi_client->power_checked = false;
    ipmi_client->status_interval = GUAC_IPMI_DEFAULT_STATUS_INTERVAL;
    ipmi_client->boot_device = GUAC_IPMI_BOOT_NONE;
    ipmi_client->boot_persistent = false;
    ipmi_client->identify_interval = GUAC_IPMI_DEFAULT_IDENTIFY_INTERVAL;
    ipmi_client->stopping = false;
    pthread_mutex_init(&ipmi_client->state_lock, NULL);

    /* Set handlers */
    client->join_handler = guac_ipmi_user_join_handler;
    client->join_pending_handler = guac_ipmi_join_pending_handler;
    client->free_handler = guac_ipmi_client_free_handler;
    client->leave_handler = guac_ipmi_user_leave_handler;

    /* Keep this plugin (and libfreeipmi with it) loaded until the process
     * exits. guac_client_free() unloads the plugin right after the free
     * handler returns, but a chassis worker left detached by the free handler
     * may still be blocked in libfreeipmi and would otherwise resume in
     * unmapped code. The guacd process exits right after, so the handle is
     * deliberately never closed. */
    Dl_info info;
    if (dladdr((void*) guac_client_init, &info) == 0
            || dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD | RTLD_NODELETE)
                == NULL) {
        guac_client_log(client, GUAC_LOG_ERROR, "Unable to keep the IPMI "
                "plugin loaded.");
        return 1;
    }

    /* Start the chassis worker, which accepts jobs once the SOL session is
     * up */
    ipmi_client->worker = guac_ipmi_worker_create(client);
    if (ipmi_client->worker == NULL) {
        guac_client_log(client, GUAC_LOG_ERROR, "Unable to start the IPMI "
                "chassis worker.");
        return 1;
    }

    /* Register handlers for argument values that may be sent after the handshake */
    guac_argv_register(GUAC_IPMI_ARGV_COLOR_SCHEME, guac_ipmi_argv_callback, NULL, GUAC_ARGV_OPTION_ECHO);
    guac_argv_register(GUAC_IPMI_ARGV_FONT_NAME, guac_ipmi_argv_callback, NULL, GUAC_ARGV_OPTION_ECHO);
    guac_argv_register(GUAC_IPMI_ARGV_FONT_SIZE, guac_ipmi_argv_callback, NULL, GUAC_ARGV_OPTION_ECHO);
    guac_argv_register(GUAC_IPMI_ARGV_BOOT_DEVICE, guac_ipmi_argv_callback, NULL, GUAC_ARGV_OPTION_ECHO);
    guac_argv_register(GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT, guac_ipmi_argv_callback, NULL, GUAC_ARGV_OPTION_ECHO);
    guac_argv_register(GUAC_IPMI_ARGV_IDENTIFY_INTERVAL, guac_ipmi_argv_callback, NULL, GUAC_ARGV_OPTION_ECHO);

    /* Set locale and warn if not UTF-8 */
    setlocale(LC_CTYPE, "");
    if (strcmp(nl_langinfo(CODESET), "UTF-8") != 0) {
        guac_client_log(client, GUAC_LOG_INFO,
                "Current locale does not use UTF-8. Some characters may "
                "not render correctly.");
    }

    /* Success */
    return 0;

}

int guac_ipmi_client_free_handler(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    /* Unblock any thread waiting in guac_argv_await(), so that it cannot
     * prevent the client thread from being joined below */
    guac_argv_stop();

    /* Tell the client thread to stop, and wake any thread blocked on the SOL
     * descriptor: shutdown() wakes both a poll()/read() in the read loop and
     * a write() in the input thread that is waiting for buffer space, which
     * close() alone would not. The descriptor itself is closed only after the
     * client thread has been joined below. */
    pthread_mutex_lock(&ipmi_client->state_lock);
    ipmi_client->stopping = true;
    if (ipmi_client->console_fd != -1)
        shutdown(ipmi_client->console_fd, SHUT_RDWR);
    pthread_mutex_unlock(&ipmi_client->state_lock);

    /* Stop the terminal, closing its input pipe to unblock the input thread.
     * It is freed only after the join below, as the client thread may still
     * be writing SOL output to it until then. */
    if (ipmi_client->term != NULL)
        guac_terminal_stop(ipmi_client->term);

    /* Wait for the client thread to exit before touching anything it uses,
     * whether or not it established a SOL session. It notices the stopping
     * flag within one SOL status or read poll interval. */
    guac_thread_join(&ipmi_client->client_thread, NULL);

    /* Stop the chassis worker: joined if idle, otherwise detached and left to
     * finish its chassis call in the background, so that a hung BMC cannot
     * delay teardown */
    if (ipmi_client->worker != NULL)
        guac_ipmi_worker_stop(ipmi_client->worker);

    /* Close the SOL file descriptor and clean up the SOL session, if one was
     * published. As the IPMICONSOLE_ENGINE_CLOSE_FD flag is not used, the
     * descriptor is owned by us and must be closed here. */
    if (ipmi_client->console_fd != -1)
        close(ipmi_client->console_fd);

    if (ipmi_client->console_ctx != NULL) {
        ipmiconsole_ctx_destroy(ipmi_client->console_ctx);
        ipmiconsole_engine_teardown(0);
    }

    /* Clean up recording, if in progress */
    if (ipmi_client->recording != NULL)
        guac_recording_free(ipmi_client->recording);

    /* With no thread left to touch it, the terminal can now be freed safely */
    if (ipmi_client->term != NULL)
        guac_terminal_free(ipmi_client->term);

    /* Free settings */
    if (ipmi_client->settings != NULL)
        guac_ipmi_settings_free(ipmi_client->settings);

    pthread_mutex_destroy(&ipmi_client->state_lock);

    guac_mem_free(ipmi_client);
    return 0;

}
