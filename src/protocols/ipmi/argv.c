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
#include "settings-parse.h"
#include "terminal/terminal.h"
#include "user.h"
#include "worker.h"

#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/string.h>
#include <guacamole/user.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Returned by the handlers below when a value is accepted and should be
 * echoed to every user as received.
 */
#define GUAC_IPMI_ARGV_ACCEPTED 0

/**
 * Returned by the handlers below when a value is refused. The sender is sent
 * the current value back, so that a client waiting for the outcome of its
 * change (such as the Guacamole webapp's pending ManagedArgument) settles on
 * the value actually in effect.
 */
#define GUAC_IPMI_ARGV_REFUSED 1

/**
 * Returned by the handlers below when a value is accepted and its echo to
 * every user was already sent in a normalized form.
 */
#define GUAC_IPMI_ARGV_ECHOED 2

/**
 * Returns the argv value of the given boot device.
 *
 * @param device
 *     The boot device.
 *
 * @return
 *     The value of the "boot-device" argument naming the device, which is
 *     empty for no override.
 */
static const char* guac_ipmi_argv_boot_device_name(
        guac_ipmi_boot_device device) {

    switch (device) {

        case GUAC_IPMI_BOOT_PXE:
            return "pxe";

        case GUAC_IPMI_BOOT_DISK:
            return "disk";

        case GUAC_IPMI_BOOT_CDROM:
            return "cdrom";

        case GUAC_IPMI_BOOT_BIOS:
            return "bios";

        default:
            return "";

    }

}

/**
 * Stores a new boot device override and submits a job applying it, or, for
 * no override, clearing any existing one. The result of the job is sent to
 * every user as a "result" line without a request id.
 *
 * @param user
 *     The user which changed the boot device.
 *
 * @param value
 *     The new value of the "boot-device" argument.
 *
 * @return
 *     GUAC_IPMI_ARGV_ACCEPTED, GUAC_IPMI_ARGV_REFUSED if the value is not a
 *     boot device or could not be submitted, or GUAC_IPMI_ARGV_ECHOED if no
 *     override was echoed as an empty value.
 */
static int guac_ipmi_argv_set_boot_device(guac_user* user,
        const char* value) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) user->client->data;

    guac_ipmi_boot_device device = GUAC_IPMI_BOOT_NONE;
    if (*value != '\0')
        device = guac_ipmi_parse_boot_device(value);

    if (device == GUAC_IPMI_BOOT_INVALID) {
        guac_user_log(user, GUAC_LOG_WARNING, "Ignoring unrecognized boot "
                "device \"%s\".", value);
        return GUAC_IPMI_ARGV_REFUSED;
    }

    guac_ipmi_job job;
    memset(&job, 0, sizeof(job));
    job.type = GUAC_IPMI_JOB_BOOT;
    job.boot = device;
    guac_ipmi_job_set_requester(&job, user);

    /* Storing and submitting under state_lock ensures that, if the worker is
     * not started yet, the connect-time job applies the new value instead */
    pthread_mutex_lock(&ipmi_client->state_lock);
    guac_ipmi_boot_device previous = ipmi_client->boot_device;
    ipmi_client->boot_device = device;
    job.boot_persistent = ipmi_client->boot_persistent;
    guac_ipmi_submit_result submitted =
        guac_ipmi_worker_submit(ipmi_client->worker, &job);

    /* A refused override keeps the previous value, and is not echoed */
    if (submitted == GUAC_IPMI_SUBMIT_BUSY
            || submitted == GUAC_IPMI_SUBMIT_STOPPED)
        ipmi_client->boot_device = previous;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    switch (submitted) {

        case GUAC_IPMI_SUBMIT_BUSY:
            guac_ipmi_status_send_result(user, GUAC_IPMI_RESULT_ID_BOOT,
                    GUAC_IPMI_RESULT_BUSY, "Another operation is already in progress; the boot "
                    "device override was not changed.");
            return GUAC_IPMI_ARGV_REFUSED;

        case GUAC_IPMI_SUBMIT_STOPPED:
            guac_ipmi_status_send_result(user, GUAC_IPMI_RESULT_ID_BOOT,
                    GUAC_IPMI_RESULT_ERROR, "The connection is closing.");
            return GUAC_IPMI_ARGV_REFUSED;

        /* A worker which is not started yet applies the stored value as part
         * of its connect-time job (where no override means leaving the BMC's
         * boot flags alone) */
        default:
            break;

    }

    /* No override is always echoed as an empty value, never as "none" */
    if (device == GUAC_IPMI_BOOT_NONE && *value != '\0') {
        guac_client_stream_argv(user->client, user->client->socket,
                "text/plain", GUAC_IPMI_ARGV_BOOT_DEVICE, "");
        return GUAC_IPMI_ARGV_ECHOED;
    }

    return GUAC_IPMI_ARGV_ACCEPTED;

}

/**
 * Parses an argv boolean, accepting "true" for true, and "false" or an empty
 * value (an unchecked box in the Guacamole client) for false.
 *
 * @param value
 *     The value to parse.
 *
 * @param result
 *     Receives the parsed value.
 *
 * @return
 *     Zero if the value was parsed, non-zero otherwise.
 */
static int guac_ipmi_argv_parse_boolean(const char* value, bool* result) {

    if (strcmp(value, "true") == 0)
        *result = true;
    else if (strcmp(value, "false") == 0 || *value == '\0')
        *result = false;
    else
        return 1;

    return 0;

}

/**
 * Parses an identify interval, accepting only a decimal integer between 0 and
 * GUAC_IPMI_MAX_IDENTIFY_INTERVAL.
 *
 * @param value
 *     The value to parse.
 *
 * @param result
 *     Receives the parsed value.
 *
 * @return
 *     Zero if the value was parsed, non-zero otherwise.
 */
static int guac_ipmi_argv_parse_interval(const char* value, int* result) {

    if (*value == '\0' || strlen(value) > 3)
        return 1;

    for (const char* c = value; *c != '\0'; c++) {
        if (*c < '0' || *c > '9')
            return 1;
    }

    int interval = atoi(value);
    if (interval > GUAC_IPMI_MAX_IDENTIFY_INTERVAL)
        return 1;

    *result = interval;
    return 0;

}

/**
 * Applies a received argument value.
 *
 * @param user
 *     The user which sent the value.
 *
 * @param name
 *     The name of the argument.
 *
 * @param value
 *     The received value.
 *
 * @return
 *     GUAC_IPMI_ARGV_ACCEPTED, GUAC_IPMI_ARGV_REFUSED or
 *     GUAC_IPMI_ARGV_ECHOED.
 */
static int guac_ipmi_argv_apply(guac_user* user, const char* name,
        const char* value) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_terminal* terminal = ipmi_client->term;

    /* The boot device override and the identify interval change the
     * chassis, and are refused (and not echoed) for users who may not control
     * it. guac_ipmi_argv_handler() already refuses their streams; this also
     * covers any stream opened before that check. */
    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    if (!guac_ipmi_argv_is_permitted(ipmi_user->settings, name)) {
        guac_user_log(user, GUAC_LOG_WARNING, "Ignoring \"%s\": chassis "
                "control is disabled for this user.", name);
        return GUAC_IPMI_ARGV_REFUSED;
    }

    /* Apply a new boot device override */
    if (strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE) == 0)
        return guac_ipmi_argv_set_boot_device(user, value);

    /* Store boot device persistence, used by the next override */
    if (strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT) == 0) {

        bool persistent;
        if (guac_ipmi_argv_parse_boolean(value, &persistent))
            return GUAC_IPMI_ARGV_REFUSED;

        pthread_mutex_lock(&ipmi_client->state_lock);
        ipmi_client->boot_persistent = persistent;
        pthread_mutex_unlock(&ipmi_client->state_lock);
        return GUAC_IPMI_ARGV_ACCEPTED;

    }

    /* Store the identify interval and announce it */
    if (strcmp(name, GUAC_IPMI_ARGV_IDENTIFY_INTERVAL) == 0) {

        int interval;
        if (guac_ipmi_argv_parse_interval(value, &interval))
            return GUAC_IPMI_ARGV_REFUSED;

        guac_ipmi_status_set_identify(client, interval);
        return GUAC_IPMI_ARGV_ACCEPTED;

    }

    /* Skip if terminal not yet ready */
    if (terminal == NULL)
        return GUAC_IPMI_ARGV_ACCEPTED;

    /* Update color scheme */
    if (strcmp(name, GUAC_IPMI_ARGV_COLOR_SCHEME) == 0)
        guac_terminal_apply_color_scheme(terminal, value);

    /* Update font name */
    else if (strcmp(name, GUAC_IPMI_ARGV_FONT_NAME) == 0)
        guac_terminal_apply_font(terminal, value, -1, 0);

    /* Update only if font size is sane */
    else if (strcmp(name, GUAC_IPMI_ARGV_FONT_SIZE) == 0) {
        int size = atoi(value);
        if (size > 0)
            guac_terminal_apply_font(terminal, NULL, size,
                    ipmi_client->settings->resolution);
    }

    return GUAC_IPMI_ARGV_ACCEPTED;

}

/**
 * Formats the current value of one of the IPMI-specific arguments
 * (boot-device, boot-device-persistent or identify-interval) as it is sent to
 * clients.
 *
 * @param client
 *     The client whose current value is wanted.
 *
 * @param name
 *     The name of the argument.
 *
 * @param buffer
 *     The buffer receiving the value.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @return
 *     Zero if the value was formatted, non-zero if the argument is not one of
 *     the IPMI-specific arguments.
 */
static int guac_ipmi_argv_current_value(guac_client* client, const char* name,
        char* buffer, int size) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    pthread_mutex_lock(&ipmi_client->state_lock);
    guac_ipmi_boot_device boot_device = ipmi_client->boot_device;
    bool boot_persistent = ipmi_client->boot_persistent;
    int identify_interval = ipmi_client->identify_interval;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    /* No override is sent as an empty value */
    if (strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE) == 0)
        guac_strlcpy(buffer, guac_ipmi_argv_boot_device_name(boot_device),
                size);

    /* Persistence is sent the way a Guacamole client checkbox expects it */
    else if (strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT) == 0)
        guac_strlcpy(buffer, boot_persistent ? "true" : "", size);

    else if (strcmp(name, GUAC_IPMI_ARGV_IDENTIFY_INTERVAL) == 0)
        snprintf(buffer, size, "%i", identify_interval);

    else
        return 1;

    return 0;

}

int guac_ipmi_argv_callback(guac_user* user, const char* mimetype,
        const char* name, const char* value, void* data) {

    int result = guac_ipmi_argv_apply(user, name, value);

    /* Tell the sender which value is actually in effect. This runs within
     * libguac's argv end handler, on the sender's own input thread, which may
     * write to the sender's socket like libguac's own echo does there. */
    if (result == GUAC_IPMI_ARGV_REFUSED) {
        char current[64];
        if (!guac_ipmi_argv_current_value(user->client, name, current,
                    sizeof(current))) {
            guac_user_stream_argv(user, user->socket, "text/plain", name,
                    current);
            guac_socket_flush(user->socket);
        }
    }

    /* Anything but an accepted value must not be echoed by libguac */
    return result != GUAC_IPMI_ARGV_ACCEPTED;

}

int guac_ipmi_argv_credential_callback(guac_user* user,
        const char* mimetype, const char* name, const char* value,
        void* data) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) user->client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    /* Only the owner was asked. Note that libguac marks a
     * GUAC_ARGV_OPTION_ONCE argument as received even when this callback
     * refuses it, so a non-owner answering first ends the owner's prompt with
     * the value still unset; the client thread then aborts the connection. */
    if (!user->owner) {
        guac_user_log(user, GUAC_LOG_WARNING, "Ignoring \"%s\" from a user "
                "other than the connection owner.", name);
        return 1;
    }

    if (strcmp(name, GUAC_IPMI_ARGV_USERNAME) == 0) {
        guac_mem_free(settings->username);
        settings->username = guac_strdup(value);
    }

    else if (strcmp(name, GUAC_IPMI_ARGV_PASSWORD) == 0) {
        if (settings->password != NULL)
            explicit_bzero(settings->password, strlen(settings->password));
        guac_mem_free(settings->password);
        settings->password = guac_strdup(value);
    }

    return 0;

}

bool guac_ipmi_argv_is_permitted(const guac_ipmi_settings* settings,
        const char* name) {

    bool chassis_argument = strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE) == 0
            || strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT) == 0
            || strcmp(name, GUAC_IPMI_ARGV_IDENTIFY_INTERVAL) == 0;

    return !(chassis_argument && settings->disable_power_control);

}

int guac_ipmi_argv_handler(guac_user* user, guac_stream* stream,
        char* mimetype, char* name) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    if (!guac_ipmi_argv_is_permitted(ipmi_user->settings, name)) {
        guac_protocol_send_ack(user->socket, stream, "Chassis control is "
                "disabled for this user.", GUAC_PROTOCOL_STATUS_CLIENT_FORBIDDEN);
        guac_socket_flush(user->socket);
        return 0;
    }

    return guac_argv_handler(user, stream, mimetype, name);

}

void* guac_ipmi_send_current_argv(guac_user* user, void* data) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_terminal* terminal = ipmi_client->term;
    guac_socket* socket = user->socket;

    /* Send current color scheme */
    guac_user_stream_argv(user, socket, "text/plain",
            GUAC_IPMI_ARGV_COLOR_SCHEME,
            guac_terminal_get_color_scheme(terminal));

    /* Send current font name */
    guac_user_stream_argv(user, socket, "text/plain",
            GUAC_IPMI_ARGV_FONT_NAME,
            guac_terminal_get_font_name(terminal));

    /* Send current font size */
    char font_size[64];
    snprintf(font_size, sizeof(font_size), "%i",
            guac_terminal_get_font_size(terminal));
    guac_user_stream_argv(user, socket, "text/plain",
            GUAC_IPMI_ARGV_FONT_SIZE, font_size);

    /* Boot device persistence is announced before the boot device: the
     * Guacamole webapp sends changed arguments in the order they were
     * announced, so a change to both made at once then stores the new
     * persistence before the boot device job that uses it is submitted */
    const char* names[] = {
        GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT,
        GUAC_IPMI_ARGV_BOOT_DEVICE,
        GUAC_IPMI_ARGV_IDENTIFY_INTERVAL
    };

    /* The chassis arguments are withheld from users who may not change
     * them, so that they never appear in those users' menus */
    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    for (int i = 0; i < (int) (sizeof(names) / sizeof(names[0])); i++) {

        if (ipmi_user == NULL
                || !guac_ipmi_argv_is_permitted(ipmi_user->settings, names[i]))
            continue;

        char value[64];
        guac_ipmi_argv_current_value(client, names[i], value, sizeof(value));
        guac_user_stream_argv(user, socket, "text/plain", names[i], value);

    }

    guac_socket_flush(socket);
    return NULL;

}
