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

#include "chassis.h"
#include "control.h"
#include "ipmi.h"
#include "user.h"
#include "worker.h"

#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/stream.h>
#include <guacamole/string.h>
#include <guacamole/user.h>

#include <ipmiconsole.h>

#include <ctype.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/**
 * The version of the status protocol, announced in the first status line.
 */
#define GUAC_IPMI_STATUS_VERSION 1

/**
 * The size of the buffer receiving a System Event Log file name, in bytes.
 */
#define GUAC_IPMI_SEL_FILENAME_LENGTH 128

/**
 * A System Event Log download in progress, stored in the data of its stream.
 */
typedef struct guac_ipmi_sel_download {

    /**
     * The System Event Log text being sent.
     */
    char* text;

    /**
     * The length of the text, in bytes.
     */
    int length;

    /**
     * The number of bytes sent so far.
     */
    int offset;

} guac_ipmi_sel_download;

/**
 * A mapping between an action name and the action it requests.
 */
typedef struct guac_ipmi_action_name {

    /**
     * The name of the action, as sent by the client.
     */
    const char* name;

    /**
     * The kind of action.
     */
    guac_ipmi_action action;

    /**
     * The power action, for GUAC_IPMI_ACTION_POWER, or GUAC_IPMI_POWER_NONE.
     */
    guac_ipmi_power_action power;

} guac_ipmi_action_name;

/**
 * Every action which may be requested, by name.
 */
static const guac_ipmi_action_name GUAC_IPMI_ACTION_NAMES[] = {
    { "power-on",             GUAC_IPMI_ACTION_POWER,          GUAC_IPMI_POWER_ON },
    { "power-off",            GUAC_IPMI_ACTION_POWER,          GUAC_IPMI_POWER_OFF },
    { "power-cycle",          GUAC_IPMI_ACTION_POWER,          GUAC_IPMI_POWER_CYCLE },
    { "hard-reset",           GUAC_IPMI_ACTION_POWER,          GUAC_IPMI_POWER_RESET },
    { "soft-shutdown",        GUAC_IPMI_ACTION_POWER,          GUAC_IPMI_POWER_SOFT_SHUTDOWN },
    { "diagnostic-interrupt", GUAC_IPMI_ACTION_POWER,          GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT },
    { "identify",             GUAC_IPMI_ACTION_IDENTIFY,       GUAC_IPMI_POWER_NONE },
    { "refresh-status",       GUAC_IPMI_ACTION_REFRESH_STATUS, GUAC_IPMI_POWER_NONE },
    { "read-sel",             GUAC_IPMI_ACTION_READ_SEL,       GUAC_IPMI_POWER_NONE },
    { "break",                GUAC_IPMI_ACTION_BREAK,          GUAC_IPMI_POWER_NONE }
};

void guac_ipmi_control_feed_line(guac_ipmi_control_stream* cs,
        const char* data, int length, guac_ipmi_control_line_handler* handler,
        void* handler_data) {

    for (int i = 0; i < length; i++) {

        char c = data[i];

        /* A newline completes the current line. A line which overflowed the
         * buffer was already abandoned, so only its end is noted here. */
        if (c == '\n') {

            if (!cs->discarding && cs->length > 0) {
                cs->buffer[cs->length] = '\0';
                handler(cs->buffer, handler_data);
            }

            cs->length = 0;
            cs->discarding = false;

        }

        /* Skip the remainder of an oversized line */
        else if (cs->discarding)
            continue;

        else if (cs->length < GUAC_IPMI_CONTROL_BUFFER_LENGTH - 1)
            cs->buffer[cs->length++] = c;

        /* The line does not fit: drop what was buffered and everything up to
         * the next newline, so no fragment of it is ever dispatched */
        else {
            cs->length = 0;
            cs->discarding = true;
        }

    }

}

guac_ipmi_request_status guac_ipmi_control_parse_request(const char* line,
        char* id, size_t id_len, guac_ipmi_action* action,
        guac_ipmi_power_action* power) {

    if (id_len > 0)
        id[0] = '\0';

    if (strlen(line) > GUAC_IPMI_CONTROL_LINE_LENGTH)
        return GUAC_IPMI_REQUEST_MALFORMED;

    /* id = 1*16 ( ALPHA / DIGIT / "-" ), except the reserved "boot" */
    size_t length = 0;
    while (isalnum((unsigned char) line[length]) || line[length] == '-')
        length++;

    if (length == 0 || length > GUAC_IPMI_CONTROL_ID_LENGTH
            || length + 1 > id_len || line[length] != ' ')
        return GUAC_IPMI_REQUEST_MALFORMED;

    /* The id of boot device override results cannot name a request */
    if (length == strlen(GUAC_IPMI_RESULT_ID_BOOT)
            && strncmp(line, GUAC_IPMI_RESULT_ID_BOOT, length) == 0)
        return GUAC_IPMI_REQUEST_MALFORMED;

    /* action, up to the end of the line or the space before an argument */
    const char* name = line + length + 1;
    const char* end = strchr(name, ' ');
    size_t name_length = (end != NULL) ? (size_t) (end - name) : strlen(name);

    if (name_length == 0)
        return GUAC_IPMI_REQUEST_MALFORMED;

    memcpy(id, line, length);
    id[length] = '\0';

    int count = sizeof(GUAC_IPMI_ACTION_NAMES)
            / sizeof(GUAC_IPMI_ACTION_NAMES[0]);

    for (int i = 0; i < count; i++) {

        const char* candidate = GUAC_IPMI_ACTION_NAMES[i].name;
        if (strlen(candidate) != name_length
                || strncmp(candidate, name, name_length) != 0)
            continue;

        *action = GUAC_IPMI_ACTION_NAMES[i].action;
        *power = GUAC_IPMI_ACTION_NAMES[i].power;

        /* No action takes an argument */
        if (end != NULL)
            return GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT;

        return GUAC_IPMI_REQUEST_OK;

    }

    return GUAC_IPMI_REQUEST_UNKNOWN_ACTION;

}

const char* guac_ipmi_control_power_action_name(guac_ipmi_power_action power) {

    int count = sizeof(GUAC_IPMI_ACTION_NAMES)
            / sizeof(GUAC_IPMI_ACTION_NAMES[0]);

    for (int i = 0; i < count; i++) {
        if (GUAC_IPMI_ACTION_NAMES[i].action == GUAC_IPMI_ACTION_POWER
                && GUAC_IPMI_ACTION_NAMES[i].power == power)
            return GUAC_IPMI_ACTION_NAMES[i].name;
    }

    return NULL;

}

/**
 * Formats a status line from the given printf-style format, which must not
 * include the trailing newline. If the line does not fit, it is truncated and
 * still terminated with a newline.
 *
 * @param buffer
 *     The buffer receiving the line.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param format
 *     A printf-style format string.
 *
 * @param ...
 *     The arguments of the format string.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
static int guac_ipmi_status_format_line(char* buffer, int size,
        const char* format, ...) {

    if (size <= 0)
        return 0;

    if (size == 1) {
        buffer[0] = '\0';
        return 0;
    }

    /* Leave room for the newline */
    va_list args;
    va_start(args, format);
    int length = vsnprintf(buffer, size - 1, format, args);
    va_end(args);

    if (length < 0)
        length = 0;
    else if (length > size - 2)
        length = size - 2;

    buffer[length++] = '\n';
    buffer[length] = '\0';
    return length;

}

int guac_ipmi_status_format_version(char* buffer, int size) {
    return guac_ipmi_status_format_line(buffer, size, "version %i",
            GUAC_IPMI_STATUS_VERSION);
}

int guac_ipmi_status_format_access(char* buffer, int size,
        guac_ipmi_access access) {

    const char* name;
    switch (access) {

        case GUAC_IPMI_ACCESS_CONTROL:
            name = "control";
            break;

        case GUAC_IPMI_ACCESS_NO_POWER:
            name = "no-power";
            break;

        default:
            name = "read-only";
            break;

    }

    return guac_ipmi_status_format_line(buffer, size, "access %s", name);

}

int guac_ipmi_status_format_power(char* buffer, int size,
        guac_ipmi_power_state power) {

    const char* name;
    switch (power) {

        case GUAC_IPMI_POWER_STATE_ON:
            name = "on";
            break;

        case GUAC_IPMI_POWER_STATE_OFF:
            name = "off";
            break;

        default:
            name = "unknown";
            break;

    }

    return guac_ipmi_status_format_line(buffer, size, "power %s", name);

}

int guac_ipmi_status_format_power_pending(char* buffer, int size,
        guac_ipmi_power_action action) {

    const char* name = guac_ipmi_control_power_action_name(action);
    if (name == NULL)
        return guac_ipmi_status_format_power(buffer, size,
                GUAC_IPMI_POWER_STATE_UNKNOWN);

    return guac_ipmi_status_format_line(buffer, size, "power pending %s",
            name);

}

int guac_ipmi_status_format_checked(char* buffer, int size, int age) {
    return guac_ipmi_status_format_line(buffer, size, "checked %i", age);
}

int guac_ipmi_status_format_status_interval(char* buffer, int size,
        int seconds) {
    return guac_ipmi_status_format_line(buffer, size, "status-interval %i",
            seconds);
}

int guac_ipmi_status_format_sol(char* buffer, int size,
        guac_ipmi_sol_state sol) {

    const char* name;
    switch (sol) {

        case GUAC_IPMI_SOL_CONNECTED:
            name = "connected";
            break;

        case GUAC_IPMI_SOL_CONNECTING:
            name = "connecting";
            break;

        default:
            name = "disconnected";
            break;

    }

    return guac_ipmi_status_format_line(buffer, size, "sol %s", name);

}

int guac_ipmi_status_format_identify(char* buffer, int size, int seconds) {
    return guac_ipmi_status_format_line(buffer, size, "identify %i", seconds);
}

int guac_ipmi_status_format_result(char* buffer, int size, const char* id,
        guac_ipmi_result_status status, const char* text) {

    const char* name;
    switch (status) {

        case GUAC_IPMI_RESULT_OK:
            name = "ok";
            break;

        case GUAC_IPMI_RESULT_BUSY:
            name = "busy";
            break;

        case GUAC_IPMI_RESULT_DENIED:
            name = "denied";
            break;

        default:
            name = "error";
            break;

    }

    /* Keep the text on one line */
    char clean[GUAC_IPMI_STATUS_LINE_LENGTH];
    int length = 0;
    if (text != NULL) {
        for (; text[length] != '\0' && length < (int) sizeof(clean) - 1;
                length++) {
            unsigned char c = (unsigned char) text[length];
            clean[length] = (c < 0x20 || c == 0x7F) ? ' ' : (char) c;
        }
    }
    clean[length] = '\0';

    if (id == NULL || *id == '\0')
        id = "-";

    if (length == 0)
        return guac_ipmi_status_format_line(buffer, size, "result %s %s",
                id, name);

    return guac_ipmi_status_format_line(buffer, size, "result %s %s %s",
            id, name, clean);

}

/**
 * Sends one status line to the given user over their status pipe, without
 * waiting for any acknowledgement. Nothing is sent if the user has no status
 * pipe.
 *
 * @param user
 *     The user to send the line to.
 *
 * @param line
 *     The newline-terminated line.
 *
 * @param length
 *     The length of the line, in bytes.
 */
static void guac_ipmi_status_send_line(guac_user* user, const char* line,
        int length) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    if (ipmi_user == NULL || ipmi_user->status_stream == NULL || length <= 0)
        return;

    guac_protocol_send_blob(user->socket, ipmi_user->status_stream, line,
            length);
    guac_socket_flush(user->socket);

}

/**
 * Callback for guac_client_foreach_user() and
 * guac_client_foreach_pending_user() which sends a status line to each user.
 *
 * @param user
 *     The user being visited.
 *
 * @param data
 *     The null-terminated, newline-terminated status line.
 *
 * @return
 *     Always NULL.
 */
static void* guac_ipmi_status_broadcast_callback(guac_user* user,
        void* data) {

    const char* line = (const char*) data;
    guac_ipmi_status_send_line(user, line, strlen(line));
    return NULL;

}

/**
 * Sends a status line to every user and every pending user of the given
 * client.
 *
 * @param client
 *     The client whose users should receive the line.
 *
 * @param line
 *     The null-terminated, newline-terminated status line.
 */
static void guac_ipmi_status_broadcast(guac_client* client, char* line) {

    /* Pending users first: a user promoted between the two scans then gets
     * the line twice rather than not at all */
    guac_client_foreach_pending_user(client,
            guac_ipmi_status_broadcast_callback, line);
    guac_client_foreach_user(client, guac_ipmi_status_broadcast_callback,
            line);

}

/**
 * Returns the access the given user has to chassis control.
 *
 * @param ipmi_user
 *     The IPMI data of the user.
 *
 * @return
 *     The access of the user.
 */
static guac_ipmi_access guac_ipmi_status_user_access(
        const guac_ipmi_user* ipmi_user) {

    if (ipmi_user->settings->read_only)
        return GUAC_IPMI_ACCESS_READ_ONLY;

    if (ipmi_user->settings->disable_power_control)
        return GUAC_IPMI_ACCESS_NO_POWER;

    return GUAC_IPMI_ACCESS_CONTROL;

}

/**
 * Returns the number of whole seconds elapsed since the given
 * CLOCK_MONOTONIC time.
 *
 * @param since
 *     The earlier time.
 *
 * @return
 *     The number of whole seconds elapsed, never negative.
 */
static int guac_ipmi_status_age(const struct timespec* since) {

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    long age = (long) (now.tv_sec - since->tv_sec);
    if (now.tv_nsec < since->tv_nsec)
        age--;

    return age > 0 ? (int) age : 0;

}

/**
 * Sends the current "power", "checked", "sol" and "identify" lines to the
 * given user. "checked" is sent only if the power state has been read
 * successfully, and carries the age of that read.
 *
 * @param user
 *     The user to send the lines to.
 */
static void guac_ipmi_status_send_state(guac_user* user) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) user->client->data;
    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    pthread_mutex_lock(&ipmi_client->state_lock);
    guac_ipmi_power_state power = ipmi_client->power_state;
    guac_ipmi_power_action pending = ipmi_client->power_pending;
    bool checked = ipmi_client->power_checked;
    int age = checked ? guac_ipmi_status_age(&ipmi_client->power_checked_at)
                      : 0;
    guac_ipmi_sol_state sol = ipmi_client->sol_state;
    int identify_interval = ipmi_client->identify_interval;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    if (pending != GUAC_IPMI_POWER_NONE)
        guac_ipmi_status_send_line(user, line,
                guac_ipmi_status_format_power_pending(line, sizeof(line),
                    pending));
    else
        guac_ipmi_status_send_line(user, line,
                guac_ipmi_status_format_power(line, sizeof(line), power));

    if (checked)
        guac_ipmi_status_send_line(user, line,
                guac_ipmi_status_format_checked(line, sizeof(line), age));

    guac_ipmi_status_send_line(user, line,
            guac_ipmi_status_format_sol(line, sizeof(line), sol));
    guac_ipmi_status_send_line(user, line,
            guac_ipmi_status_format_identify(line, sizeof(line),
                identify_interval));

}

void guac_ipmi_status_open(guac_user* user) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;

    guac_stream* stream = guac_user_alloc_stream(user);
    if (stream == NULL) {
        guac_user_log(user, GUAC_LOG_WARNING, "No stream available for the "
                "IPMI status pipe; chassis state will not be shown.");
        return;
    }

    guac_protocol_send_pipe(user->socket, stream, "text/plain",
            GUAC_IPMI_STATUS_PIPE_NAME);
    ipmi_user->status_stream = stream;

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_send_line(user, line,
            guac_ipmi_status_format_version(line, sizeof(line)));

    guac_ipmi_status_send_line(user, line,
            guac_ipmi_status_format_access(line, sizeof(line),
                guac_ipmi_status_user_access(ipmi_user)));

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) user->client->data;
    pthread_mutex_lock(&ipmi_client->state_lock);
    int status_interval = ipmi_client->status_interval;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    guac_ipmi_status_send_line(user, line,
            guac_ipmi_status_format_status_interval(line, sizeof(line),
                status_interval));

    guac_ipmi_status_send_state(user);

}

/**
 * Callback for guac_client_foreach_pending_user() which sends the current
 * state to each pending user.
 *
 * @param user
 *     The pending user.
 *
 * @param data
 *     Unused.
 *
 * @return
 *     Always NULL.
 */
static void* guac_ipmi_status_sync_callback(guac_user* user, void* data) {
    guac_ipmi_status_send_state(user);
    return NULL;
}

void guac_ipmi_status_sync_pending(guac_client* client) {
    guac_client_foreach_pending_user(client, guac_ipmi_status_sync_callback,
            NULL);
}

void guac_ipmi_status_set_power(guac_client* client,
        guac_ipmi_power_state power) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    bool read = (power != GUAC_IPMI_POWER_STATE_UNKNOWN);

    pthread_mutex_lock(&ipmi_client->state_lock);
    bool changed = ipmi_client->power_state != power
            || ipmi_client->power_pending != GUAC_IPMI_POWER_NONE;
    ipmi_client->power_state = power;
    ipmi_client->power_pending = GUAC_IPMI_POWER_NONE;
    if (read) {
        ipmi_client->power_checked = true;
        clock_gettime(CLOCK_MONOTONIC, &ipmi_client->power_checked_at);
    }
    pthread_mutex_unlock(&ipmi_client->state_lock);

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    if (changed) {
        guac_ipmi_status_format_power(line, sizeof(line), power);
        guac_ipmi_status_broadcast(client, line);
    }

    if (read) {
        guac_ipmi_status_format_checked(line, sizeof(line), 0);
        guac_ipmi_status_broadcast(client, line);
    }

}

void guac_ipmi_status_set_power_pending(guac_client* client,
        guac_ipmi_power_action action) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    pthread_mutex_lock(&ipmi_client->state_lock);
    ipmi_client->power_pending = action;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    guac_ipmi_status_format_power_pending(line, sizeof(line), action);
    guac_ipmi_status_broadcast(client, line);

}

void guac_ipmi_status_set_checked(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    pthread_mutex_lock(&ipmi_client->state_lock);
    ipmi_client->power_checked = true;
    clock_gettime(CLOCK_MONOTONIC, &ipmi_client->power_checked_at);
    pthread_mutex_unlock(&ipmi_client->state_lock);

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    guac_ipmi_status_format_checked(line, sizeof(line), 0);
    guac_ipmi_status_broadcast(client, line);

}

void guac_ipmi_status_set_sol(guac_client* client, guac_ipmi_sol_state sol) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    pthread_mutex_lock(&ipmi_client->state_lock);
    ipmi_client->sol_state = sol;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    guac_ipmi_status_format_sol(line, sizeof(line), sol);
    guac_ipmi_status_broadcast(client, line);

}

void guac_ipmi_status_set_identify(guac_client* client, int seconds) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    pthread_mutex_lock(&ipmi_client->state_lock);
    ipmi_client->identify_interval = seconds;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    guac_ipmi_status_format_identify(line, sizeof(line), seconds);
    guac_ipmi_status_broadcast(client, line);

}

void guac_ipmi_status_broadcast_result(guac_client* client, const char* id,
        guac_ipmi_result_status status, const char* text) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    guac_ipmi_status_format_result(line, sizeof(line), id, status, text);
    guac_ipmi_status_broadcast(client, line);

}

void guac_ipmi_status_send_result(guac_user* user, const char* id,
        guac_ipmi_result_status status, const char* text) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    guac_ipmi_status_send_line(user, line,
            guac_ipmi_status_format_result(line, sizeof(line), id, status,
                text));

}

/**
 * Frees the given System Event Log download along with its stream, and clears
 * the user's download slot. The user's lock must be held.
 *
 * @param user
 *     The user owning the download.
 *
 * @param stream
 *     The stream of the download.
 */
static void guac_ipmi_sel_download_free(guac_user* user, guac_stream* stream) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    guac_ipmi_sel_download* download = (guac_ipmi_sel_download*) stream->data;

    if (download != NULL) {
        guac_mem_free(download->text);
        guac_mem_free(download);
    }

    stream->data = NULL;
    stream->ack_handler = NULL;
    guac_user_free_stream(user, stream);
    ipmi_user->sel_download = NULL;

}

/**
 * Ack handler of a System Event Log download stream. Each successful ack
 * releases the next chunk; once everything has been sent, the next ack ends
 * the stream. An error ack abandons the download.
 *
 * @param user
 *     The user owning the download.
 *
 * @param stream
 *     The stream of the download.
 *
 * @param message
 *     The message of the ack.
 *
 * @param status
 *     The status of the ack.
 *
 * @return
 *     Always zero.
 */
static int guac_ipmi_sel_ack_handler(guac_user* user, guac_stream* stream,
        char* message, guac_protocol_status status) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;

    pthread_mutex_lock(&ipmi_user->lock);

    guac_ipmi_sel_download* download = (guac_ipmi_sel_download*) stream->data;
    if (ipmi_user->sel_download != stream || download == NULL) {
        pthread_mutex_unlock(&ipmi_user->lock);
        return 0;
    }

    if (status != GUAC_PROTOCOL_STATUS_SUCCESS) {
        guac_user_log(user, GUAC_LOG_DEBUG, "System Event Log download "
                "abandoned by the client: %s", message);
        guac_ipmi_sel_download_free(user, stream);
        pthread_mutex_unlock(&ipmi_user->lock);
        return 0;
    }

    /* Send the next chunk */
    if (download->offset < download->length) {

        int chunk = download->length - download->offset;
        if (chunk > GUAC_PROTOCOL_BLOB_MAX_LENGTH)
            chunk = GUAC_PROTOCOL_BLOB_MAX_LENGTH;

        guac_protocol_send_blob(user->socket, stream,
                download->text + download->offset, chunk);
        download->offset += chunk;

    }

    /* Everything was sent and acknowledged */
    else {
        guac_protocol_send_end(user->socket, stream);
        guac_ipmi_sel_download_free(user, stream);
    }

    guac_socket_flush(user->socket);
    pthread_mutex_unlock(&ipmi_user->lock);
    return 0;

}

void guac_ipmi_control_start_sel_download(guac_user* user, const char* id,
        const char* hostname, char* text, int length, int entries) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;

    pthread_mutex_lock(&ipmi_user->lock);

    /* One download per user */
    if (ipmi_user->sel_download != NULL) {
        pthread_mutex_unlock(&ipmi_user->lock);
        guac_mem_free(text);
        guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_BUSY,
                "SEL download in progress");
        return;
    }

    guac_stream* stream = guac_user_alloc_stream(user);
    if (stream == NULL) {
        pthread_mutex_unlock(&ipmi_user->lock);
        guac_mem_free(text);
        guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_ERROR,
                "No stream available for the download");
        return;
    }

    /* Everything the ack handler needs must be in place before the file is
     * announced, as the first ack may arrive immediately */
    guac_ipmi_sel_download* download =
        guac_mem_alloc(sizeof(guac_ipmi_sel_download));
    download->text = text;
    download->length = length;
    download->offset = 0;

    stream->data = download;
    stream->ack_handler = guac_ipmi_sel_ack_handler;
    ipmi_user->sel_download = stream;

    /* sel-<host>-<YYYYmmdd-HHMMSS>.txt, keeping the host name file-safe */
    char host[64];
    int i;
    for (i = 0; hostname[i] != '\0' && i < (int) sizeof(host) - 1; i++) {
        char c = hostname[i];
        host[i] = (isalnum((unsigned char) c) || c == '.' || c == '-')
                ? c : '_';
    }
    host[i] = '\0';

    char timestamp[16];
    time_t now = time(NULL);
    struct tm now_tm;
    gmtime_r(&now, &now_tm);
    strftime(timestamp, sizeof(timestamp), "%Y%m%d-%H%M%S", &now_tm);

    char filename[GUAC_IPMI_SEL_FILENAME_LENGTH];
    snprintf(filename, sizeof(filename), "sel-%s-%s.txt", host, timestamp);

    guac_protocol_send_file(user->socket, stream, "text/plain", filename);
    guac_socket_flush(user->socket);

    pthread_mutex_unlock(&ipmi_user->lock);

    char message[64];
    snprintf(message, sizeof(message), "SEL download started (%i entries)",
            entries);
    guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_OK, message);

}

void guac_ipmi_control_free_sel_download(guac_user* user) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;

    pthread_mutex_lock(&ipmi_user->lock);
    if (ipmi_user->sel_download != NULL)
        guac_ipmi_sel_download_free(user, ipmi_user->sel_download);
    pthread_mutex_unlock(&ipmi_user->lock);

}

/**
 * Parses and executes a single inbound request line. Every request is
 * answered with a "result" line, either right away or, for chassis
 * operations, once the chassis worker has performed it.
 *
 * @param user
 *     The user which sent the request.
 *
 * @param line
 *     The null-terminated request line.
 */
static void guac_ipmi_control_dispatch(guac_user* user, const char* line) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;

    char id[GUAC_IPMI_CONTROL_ID_LENGTH + 1];
    guac_ipmi_action action;
    guac_ipmi_power_action power;

    switch (guac_ipmi_control_parse_request(line, id, sizeof(id), &action,
                &power)) {

        case GUAC_IPMI_REQUEST_OK:
            break;

        case GUAC_IPMI_REQUEST_MALFORMED:
            guac_ipmi_status_send_result(user, NULL, GUAC_IPMI_RESULT_ERROR,
                    "Malformed request.");
            return;

        case GUAC_IPMI_REQUEST_UNKNOWN_ACTION:
            guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_ERROR,
                    "Unknown action.");
            return;

        case GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT:
            guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_ERROR,
                    "This action takes no argument.");
            return;

    }

    /* A break only signals the existing SOL session's engine thread, so it is
     * performed here. state_lock and the SOL state keep the context from
     * being torn down between the check and its use. */
    if (action == GUAC_IPMI_ACTION_BREAK) {
        pthread_mutex_lock(&ipmi_client->state_lock);
        bool ok = ipmi_client->sol_state == GUAC_IPMI_SOL_CONNECTED
                && ipmiconsole_ctx_generate_break(ipmi_client->console_ctx)
                    == 0;
        pthread_mutex_unlock(&ipmi_client->state_lock);

        /* Audited like the chassis worker's jobs */
        guac_user_log(user, GUAC_LOG_INFO, "User \"%s\" requested a serial "
                "break: %s.", user->info.name != NULL
                    && user->info.name[0] != '\0'
                    ? user->info.name : user->user_id,
                ok ? "succeeded" : "failed");

        guac_ipmi_status_send_result(user, id,
                ok ? GUAC_IPMI_RESULT_OK : GUAC_IPMI_RESULT_ERROR,
                ok ? "Break sent." : "Unable to send break.");
        return;
    }

    /* Every other action is a chassis operation, which is only queued here
     * for the chassis worker. Nothing in this handler waits for the BMC. */
    guac_ipmi_job job;
    memset(&job, 0, sizeof(job));
    guac_ipmi_job_set_requester(&job, user);
    guac_strlcpy(job.request_id, id, sizeof(job.request_id));

    switch (action) {

        case GUAC_IPMI_ACTION_POWER:
            job.type = GUAC_IPMI_JOB_POWER;
            job.action = power;
            break;

        case GUAC_IPMI_ACTION_REFRESH_STATUS:
            job.type = GUAC_IPMI_JOB_STATUS;
            break;

        case GUAC_IPMI_ACTION_READ_SEL:
            job.type = GUAC_IPMI_JOB_SEL;
            job.sel_max_entries = ipmi_user->settings->sel_max_entries;
            break;

        case GUAC_IPMI_ACTION_IDENTIFY:
            job.type = GUAC_IPMI_JOB_IDENTIFY;
            pthread_mutex_lock(&ipmi_client->state_lock);
            job.identify_interval = ipmi_client->identify_interval;
            pthread_mutex_unlock(&ipmi_client->state_lock);
            break;

        /* Nothing is queued for an action without a chassis job */
        default:
            guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_ERROR,
                    "Unknown action.");
            return;

    }

    /* Only one chassis operation runs at a time, so that a single connection
     * cannot open many concurrent RMCP+ sessions and exhaust the BMC's session
     * slots */
    switch (guac_ipmi_worker_submit(ipmi_client->worker, &job)) {

        case GUAC_IPMI_SUBMIT_OK:
            break;

        case GUAC_IPMI_SUBMIT_BUSY:
            guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_BUSY,
                    "Another operation is already in progress.");
            break;

        case GUAC_IPMI_SUBMIT_NOT_READY:
            guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_BUSY,
                    "Not connected yet.");
            break;

        case GUAC_IPMI_SUBMIT_STOPPED:
            guac_ipmi_status_send_result(user, id, GUAC_IPMI_RESULT_ERROR,
                    "The connection is closing.");
            break;

    }

}

/**
 * guac_ipmi_control_line_handler which dispatches a complete inbound request
 * line on behalf of the user owning the control pipe.
 *
 * @param line
 *     The complete, null-terminated line received.
 *
 * @param data
 *     The guac_user which owns the inbound control pipe.
 */
static void guac_ipmi_control_dispatch_line(const char* line, void* data) {
    guac_ipmi_control_dispatch((guac_user*) data, line);
}

/**
 * Blob handler for the inbound control pipe: reassembles request lines and
 * dispatches each complete line.
 *
 * @param user
 *     The user which owns the inbound control pipe.
 *
 * @param stream
 *     The inbound pipe stream, whose data field holds the reassembly state.
 *
 * @param data
 *     The received blob of pipe data.
 *
 * @param length
 *     The length of the received blob, in bytes.
 *
 * @return
 *     Zero on success.
 */
static int guac_ipmi_control_blob_handler(guac_user* user, guac_stream* stream,
        void* data, int length) {

    guac_ipmi_control_stream* cs = (guac_ipmi_control_stream*) stream->data;

    /* Dispatch each complete line as its terminating newline arrives */
    guac_ipmi_control_feed_line(cs, (const char*) data, length,
            guac_ipmi_control_dispatch_line, user);

    guac_protocol_send_ack(user->socket, stream, "OK",
            GUAC_PROTOCOL_STATUS_SUCCESS);
    guac_socket_flush(user->socket);
    return 0;

}

/**
 * End handler for the inbound control pipe: frees the per-stream reassembly
 * state when the client closes the stream, through
 * guac_ipmi_control_close().
 *
 * @param user
 *     The user which owns the inbound control pipe.
 *
 * @param stream
 *     The inbound pipe stream being closed.
 *
 * @return
 *     Zero on success.
 */
static int guac_ipmi_control_end_handler(guac_user* user, guac_stream* stream) {
    guac_ipmi_control_close(user);
    return 0;
}

void guac_ipmi_control_close(guac_user* user) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    guac_stream* stream = ipmi_user->control_stream;
    if (stream == NULL)
        return;

    guac_mem_free(stream->data);
    stream->data = NULL;
    stream->blob_handler = NULL;
    stream->end_handler = NULL;
    ipmi_user->control_stream = NULL;

}

void guac_ipmi_control_open(guac_user* user, guac_stream* stream) {

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;

    /* One control pipe per user, so that its state can be freed if the user
     * leaves without ending it */
    if (ipmi_user->control_stream != NULL) {
        guac_protocol_send_ack(user->socket, stream,
                "A control pipe is already open.",
                GUAC_PROTOCOL_STATUS_RESOURCE_CONFLICT);
        guac_socket_flush(user->socket);
        return;
    }

    guac_ipmi_control_stream* cs =
        guac_mem_zalloc(sizeof(guac_ipmi_control_stream));

    stream->data = cs;
    stream->blob_handler = guac_ipmi_control_blob_handler;
    stream->end_handler = guac_ipmi_control_end_handler;
    ipmi_user->control_stream = stream;

    guac_protocol_send_ack(user->socket, stream, "OK",
            GUAC_PROTOCOL_STATUS_SUCCESS);
    guac_socket_flush(user->socket);

}
