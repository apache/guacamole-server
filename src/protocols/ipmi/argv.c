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
 * Stores a new boot device override and submits a job applying it. The
 * result of the job is sent to every user as a "result" line without a
 * request id.
 *
 * @param user
 *     The user which changed the boot device.
 *
 * @param value
 *     The new value of the "boot-device" argument.
 *
 * @return
 *     Zero if the value was accepted and should be echoed as received,
 *     non-zero if it is not a boot device, could not be applied, or was
 *     already echoed.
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
        return 1;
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
    guac_ipmi_submit_result submitted = GUAC_IPMI_SUBMIT_OK;
    if (device != GUAC_IPMI_BOOT_NONE)
        submitted = guac_ipmi_worker_submit(ipmi_client->worker, &job);

    /* A refused override keeps the previous value, and is not echoed */
    if (submitted == GUAC_IPMI_SUBMIT_BUSY
            || submitted == GUAC_IPMI_SUBMIT_STOPPED)
        ipmi_client->boot_device = previous;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    switch (submitted) {

        case GUAC_IPMI_SUBMIT_BUSY:
            guac_ipmi_status_send_result(user, NULL, GUAC_IPMI_RESULT_BUSY,
                    "Another operation is already in progress; the boot "
                    "device override was not applied.");
            return 1;

        case GUAC_IPMI_SUBMIT_STOPPED:
            guac_ipmi_status_send_result(user, NULL, GUAC_IPMI_RESULT_ERROR,
                    "The connection is closing.");
            return 1;

        /* A worker which is not started yet applies the stored value as part
         * of its connect-time job */
        default:
            break;

    }

    /* No override is always echoed as an empty value, never as "none" */
    if (device == GUAC_IPMI_BOOT_NONE && *value != '\0') {
        guac_client_stream_argv(user->client, user->client->socket,
                "text/plain", GUAC_IPMI_ARGV_BOOT_DEVICE, "");
        return 1;
    }

    return 0;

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

int guac_ipmi_argv_callback(guac_user* user, const char* mimetype,
        const char* name, const char* value, void* data) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_terminal* terminal = ipmi_client->term;

    /* A boot device override is a BMC write, refused (and not echoed) for
     * users who may not control the chassis */
    bool boot_argument = strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE) == 0
            || strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT) == 0;

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    if (boot_argument && ipmi_user->settings->disable_power_control) {
        guac_user_log(user, GUAC_LOG_WARNING, "Ignoring \"%s\": chassis "
                "control is disabled for this user.", name);
        return 1;
    }

    /* Apply a new boot device override */
    if (strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE) == 0)
        return guac_ipmi_argv_set_boot_device(user, value);

    /* Store boot device persistence, used by the next override */
    if (strcmp(name, GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT) == 0) {

        bool persistent;
        if (guac_ipmi_argv_parse_boolean(value, &persistent))
            return 1;

        pthread_mutex_lock(&ipmi_client->state_lock);
        ipmi_client->boot_persistent = persistent;
        pthread_mutex_unlock(&ipmi_client->state_lock);
        return 0;

    }

    /* Store the identify interval and announce it */
    if (strcmp(name, GUAC_IPMI_ARGV_IDENTIFY_INTERVAL) == 0) {

        int interval;
        if (guac_ipmi_argv_parse_interval(value, &interval))
            return 1;

        guac_ipmi_status_set_identify(client, interval);
        return 0;

    }

    /* Skip if terminal not yet ready */
    if (terminal == NULL)
        return 0;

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

    return 0;

}

int guac_ipmi_argv_credential_callback(guac_user* user,
        const char* mimetype, const char* name, const char* value,
        void* data) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) user->client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    /* Only the owner was asked */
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

void* guac_ipmi_send_current_argv(guac_user* user, void* data) {

    /* Defer to the batch handler, using the user's socket to send the data */
    guac_ipmi_send_current_argv_batch(user->client, user->socket);

    return NULL;

}

void guac_ipmi_send_current_argv_batch(
        guac_client* client, guac_socket* socket) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_terminal* terminal = ipmi_client->term;

    /* Send current color scheme */
    guac_client_stream_argv(client, socket, "text/plain",
            GUAC_IPMI_ARGV_COLOR_SCHEME,
            guac_terminal_get_color_scheme(terminal));

    /* Send current font name */
    guac_client_stream_argv(client, socket, "text/plain",
            GUAC_IPMI_ARGV_FONT_NAME,
            guac_terminal_get_font_name(terminal));

    /* Send current font size */
    char font_size[64];
    snprintf(font_size, sizeof(font_size), "%i",
            guac_terminal_get_font_size(terminal));
    guac_client_stream_argv(client, socket, "text/plain",
            GUAC_IPMI_ARGV_FONT_SIZE, font_size);

    pthread_mutex_lock(&ipmi_client->state_lock);
    guac_ipmi_boot_device boot_device = ipmi_client->boot_device;
    bool boot_persistent = ipmi_client->boot_persistent;
    int identify_interval = ipmi_client->identify_interval;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    /* Send current boot device override (empty for none) */
    guac_client_stream_argv(client, socket, "text/plain",
            GUAC_IPMI_ARGV_BOOT_DEVICE,
            guac_ipmi_argv_boot_device_name(boot_device));

    /* Send current boot device persistence, as a Guacamole client checkbox
     * expects it */
    guac_client_stream_argv(client, socket, "text/plain",
            GUAC_IPMI_ARGV_BOOT_DEVICE_PERSISTENT,
            boot_persistent ? "true" : "");

    /* Send current identify interval */
    char interval[16];
    snprintf(interval, sizeof(interval), "%i", identify_interval);
    guac_client_stream_argv(client, socket, "text/plain",
            GUAC_IPMI_ARGV_IDENTIFY_INTERVAL, interval);

}
