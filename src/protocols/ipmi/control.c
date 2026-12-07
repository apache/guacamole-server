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
#include "worker.h"

#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/stream.h>
#include <guacamole/string.h>
#include <guacamole/user.h>

#include <ipmiconsole.h>

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/**
 * The interval, in seconds, the chassis identify LED is activated for.
 */
#define GUAC_IPMI_CONTROL_IDENTIFY_INTERVAL 15

void guac_ipmi_control_json_escape(char* dst, int dstlen,
        const char* src) {

    int j = 0;
    for (int i = 0; src[i] != '\0' && j < dstlen - 2; i++) {
        char c = src[i];
        switch (c) {

            /* Quotes and backslashes are escaped as-is */
            case '"':
            case '\\':
                dst[j++] = '\\';
                dst[j++] = c;
                break;

            /* Common whitespace control characters use their short escapes */
            case '\n':
                dst[j++] = '\\';
                dst[j++] = 'n';
                break;

            case '\r':
                dst[j++] = '\\';
                dst[j++] = 'r';
                break;

            case '\t':
                dst[j++] = '\\';
                dst[j++] = 't';
                break;

            /* Drop other control characters; pass everything else */
            default:
                if ((unsigned char) c >= 0x20)
                    dst[j++] = c;
                break;

        }
    }
    dst[j] = '\0';

}

int guac_ipmi_control_json_get(const char* json, const char* key,
        char* out, int outlen) {

    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    int needle_len = strlen(needle);

    /* Search each occurrence of the quoted token, accepting it only when it is
     * used as an object key (immediately followed, ignoring whitespace, by a
     * colon). This avoids matching an identical string that appears as a value
     * (e.g. the "command" in "type":"command"). */
    const char* p = json;
    while ((p = strstr(p, needle)) != NULL) {

        const char* q = p + needle_len;
        while (*q == ' ' || *q == '\t')
            q++;

        if (*q == ':') {
            q++;
            while (*q == ' ' || *q == '\t')
                q++;

            int j = 0;

            /* Quoted string value; copy, resolving escapes */
            if (*q == '"') {

                q++;
                while (*q != '\0' && *q != '"' && j < outlen - 1) {
                    if (*q == '\\' && q[1] != '\0')
                        q++;
                    out[j++] = *q++;
                }

                out[j] = '\0';
                return 1;
            }

            /* Objects and arrays are beyond the flat structure this parser
             * handles; treat them as no match rather than copying a fragment */
            if (*q == '{' || *q == '[')
                return 0;

            /* Bare scalar (number, true, false, null); copy the literal token
             * up to whatever ends the value, so that a client sending e.g.
             * {"id":123} is not read as having omitted the key */
            while (*q != '\0' && *q != ',' && *q != '}' && *q != ' '
                    && *q != '\t' && *q != '\n' && *q != '\r'
                    && j < outlen - 1)
                out[j++] = *q++;

            out[j] = '\0';
            return j > 0;
        }

        /* This occurrence was a value, not a key; keep searching */
        p += needle_len;
    }

    return 0;

}

/**
 * Sends one JSON message to the given user on a fresh outbound
 * "ipmi-control" pipe stream. Each outbound stream carries exactly one message
 * and is ended immediately afterward.
 *
 * @param user
 *     The user to which the message should be sent.
 *
 * @param json
 *     The null-terminated JSON message to send.
 */
static void guac_ipmi_control_send(guac_user* user, const char* json) {

    guac_stream* stream = guac_user_alloc_stream(user);
    if (stream == NULL) {
        guac_user_log(user, GUAC_LOG_WARNING, "No stream available for an "
                "IPMI control message; dropping it.");
        return;
    }

    guac_protocol_send_pipe(user->socket, stream, "application/json",
            GUAC_IPMI_CONTROL_PIPE_NAME);
    guac_protocol_send_blob(user->socket, stream, json, strlen(json));
    guac_protocol_send_end(user->socket, stream);
    guac_socket_flush(user->socket);
    guac_user_free_stream(user, stream);

}

void guac_ipmi_control_send_state(guac_user* user, guac_client* client,
        bool include_power, guac_ipmi_power_state power) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    /* Snapshot the SOL health under the state lock */
    pthread_mutex_lock(&ipmi_client->state_lock);
    bool sol_connected = ipmi_client->sol_connected;
    pthread_mutex_unlock(&ipmi_client->state_lock);

    const char* health = sol_connected ? "sol-connected" : "sol-disconnected";

    char json[256];

    if (include_power) {

        const char* power_name = "unknown";
        if (power == GUAC_IPMI_POWER_STATE_ON)
            power_name = "on";
        else if (power == GUAC_IPMI_POWER_STATE_OFF)
            power_name = "off";

        snprintf(json, sizeof(json),
                "{\"type\":\"state\",\"power\":\"%s\",\"health\":\"%s\"}",
                power_name, health);

    }

    /* Health-only update; leave the client's last-known power value untouched */
    else
        snprintf(json, sizeof(json),
                "{\"type\":\"state\",\"health\":\"%s\"}", health);

    guac_ipmi_control_send(user, json);

}

/**
 * Callback for guac_client_foreach_user() which pushes a health-only state
 * message to each connected user.
 *
 * @param user
 *     The user to which the state message should be sent.
 *
 * @param data
 *     The guac_client associated with the IPMI connection.
 *
 * @return
 *     Always NULL.
 */
static void* guac_ipmi_control_broadcast_state_callback(guac_user* user,
        void* data) {

    guac_ipmi_control_send_state(user, (guac_client*) data, false,
            GUAC_IPMI_POWER_STATE_UNKNOWN);
    return NULL;

}

void guac_ipmi_control_broadcast_state(guac_client* client) {

    guac_client_foreach_user(client,
            guac_ipmi_control_broadcast_state_callback, client);

}

void guac_ipmi_control_send_result(guac_user* user, const char* id,
        bool ok, const char* message) {

    char id_esc[128], msg_esc[256], json[512];
    guac_ipmi_control_json_escape(id_esc, sizeof(id_esc), id);
    guac_ipmi_control_json_escape(msg_esc, sizeof(msg_esc), message);

    snprintf(json, sizeof(json),
            "{\"id\":\"%s\",\"type\":\"result\",\"ok\":%s,\"message\":\"%s\"}",
            id_esc, ok ? "true" : "false", msg_esc);
    guac_ipmi_control_send(user, json);

}

void guac_ipmi_control_send_sel(guac_user* user, const char* text,
        const char* error) {

    char* json;

    /* JSON-escape the rendered log into the "text" field; the escaped form may
     * be up to twice the size of the raw log */
    if (text != NULL) {
        int esc_length = (int) strlen(text) * 2 + 3;
        char* esc = guac_mem_alloc(esc_length);
        guac_ipmi_control_json_escape(esc, esc_length, text);
        int json_length = esc_length + 32;
        json = guac_mem_alloc(json_length);
        snprintf(json, json_length, "{\"type\":\"sel\",\"text\":\"%s\"}",
                esc);
        guac_mem_free(esc);
    }

    /* Otherwise report the failure to the client rather than an empty log */
    else {
        char esc[256];
        guac_ipmi_control_json_escape(esc, sizeof(esc), error);
        int json_length = sizeof(esc) + 32;
        json = guac_mem_alloc(json_length);
        snprintf(json, json_length, "{\"type\":\"sel\",\"error\":\"%s\"}",
                esc);
    }

    guac_ipmi_control_send(user, json);
    guac_mem_free(json);

}

/**
 * Maps a command string to a chassis power action, or GUAC_IPMI_POWER_NONE if
 * the command is not a power action.
 *
 * @param cmd
 *     The control command string to map.
 *
 * @return
 *     The corresponding power action, or GUAC_IPMI_POWER_NONE if the command is
 *     not a power action.
 */
static guac_ipmi_power_action guac_ipmi_control_power_action(const char* cmd) {
    if (strcmp(cmd, "power-on") == 0)             return GUAC_IPMI_POWER_ON;
    if (strcmp(cmd, "power-off") == 0)            return GUAC_IPMI_POWER_OFF;
    if (strcmp(cmd, "power-cycle") == 0)          return GUAC_IPMI_POWER_CYCLE;
    if (strcmp(cmd, "hard-reset") == 0)           return GUAC_IPMI_POWER_RESET;
    if (strcmp(cmd, "soft-shutdown") == 0)        return GUAC_IPMI_POWER_SOFT_SHUTDOWN;
    if (strcmp(cmd, "diagnostic-interrupt") == 0) return GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT;
    return GUAC_IPMI_POWER_NONE;
}

/**
 * Parses and executes a single inbound control command line.
 *
 * @param user
 *     The user which sent the control command.
 *
 * @param line
 *     The null-terminated JSON command line to parse and execute.
 */
static void guac_ipmi_control_dispatch(guac_user* user, const char* line) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    char type[32] = "", command[48] = "", id[128] = "";
    guac_ipmi_control_json_get(line, "type", type, sizeof(type));
    guac_ipmi_control_json_get(line, "command", command, sizeof(command));
    guac_ipmi_control_json_get(line, "id", id, sizeof(id));

    if (strcmp(type, "command") != 0)
        return;

    /* Break operates on the existing SOL session, not a new chassis session.
     * Hold state_lock and test sol_connected so the context cannot be torn
     * down between the liveness check and its use. */
    if (strcmp(command, "send-break") == 0) {
        pthread_mutex_lock(&ipmi_client->state_lock);
        int ok = ipmi_client->sol_connected
                && ipmiconsole_ctx_generate_break(ipmi_client->console_ctx) == 0;
        pthread_mutex_unlock(&ipmi_client->state_lock);
        guac_ipmi_control_send_result(user, id, ok,
                ok ? "Break sent." : "Unable to send break.");
        return;
    }

    /* Every remaining command is a chassis operation, which is only queued
     * here for the chassis worker. Nothing in this handler waits for the
     * BMC; the result is sent once the worker has performed the operation. */
    guac_ipmi_job job;
    memset(&job, 0, sizeof(job));
    guac_ipmi_job_set_requester(&job, user);
    guac_strlcpy(job.request_id, id, sizeof(job.request_id));

    guac_ipmi_power_action action = guac_ipmi_control_power_action(command);

    if (strcmp(command, "refresh-status") == 0 || strcmp(command, "status") == 0)
        job.type = GUAC_IPMI_JOB_STATUS;

    else if (strcmp(command, "read-sel") == 0)
        job.type = GUAC_IPMI_JOB_SEL;

    else if (strcmp(command, "identify") == 0) {
        job.type = GUAC_IPMI_JOB_IDENTIFY;
        job.identify_interval = GUAC_IPMI_CONTROL_IDENTIFY_INTERVAL;
    }

    else if (action != GUAC_IPMI_POWER_NONE) {
        job.type = GUAC_IPMI_JOB_POWER;
        job.action = action;
    }

    /* The command matched nothing; reject it rather than infer intent, as guacd
     * may be driven by any client implementation */
    else {
        guac_ipmi_control_send_result(user, id, false, "Unknown command.");
        return;
    }

    /* Only one chassis operation runs at a time, so that a single connection
     * cannot open many concurrent RMCP+ sessions and exhaust the BMC's session
     * slots */
    switch (guac_ipmi_worker_submit(ipmi_client->worker, &job)) {

        case GUAC_IPMI_SUBMIT_OK:
            break;

        case GUAC_IPMI_SUBMIT_BUSY:
            guac_ipmi_control_send_result(user, id, false,
                    "Another operation is already in progress.");
            break;

        case GUAC_IPMI_SUBMIT_NOT_READY:
            guac_ipmi_control_send_result(user, id, false,
                    "Not connected yet.");
            break;

        case GUAC_IPMI_SUBMIT_STOPPED:
            guac_ipmi_control_send_result(user, id, false,
                    "The connection is closing.");
            break;

    }

}

void guac_ipmi_control_feed(guac_ipmi_control_stream* cs, const char* data,
        int length, guac_ipmi_control_line_handler* handler,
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

/**
 * guac_ipmi_control_line_handler which dispatches a complete inbound control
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
 * Blob handler for the inbound control pipe: reassembles newline-delimited JSON
 * and dispatches each complete line.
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
    guac_ipmi_control_feed(cs, (const char*) data, length,
            guac_ipmi_control_dispatch_line, user);

    guac_protocol_send_ack(user->socket, stream, "OK",
            GUAC_PROTOCOL_STATUS_SUCCESS);
    guac_socket_flush(user->socket);
    return 0;

}

/**
 * End handler for the inbound control pipe: frees the per-stream reassembly
 * state when the client closes the stream.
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
    guac_mem_free(stream->data);
    stream->data = NULL;
    return 0;
}

void guac_ipmi_control_open(guac_user* user, guac_stream* stream) {

    guac_ipmi_control_stream* cs =
        guac_mem_zalloc(sizeof(guac_ipmi_control_stream));

    stream->data = cs;
    stream->blob_handler = guac_ipmi_control_blob_handler;
    stream->end_handler = guac_ipmi_control_end_handler;

    guac_protocol_send_ack(user->socket, stream, "OK",
            GUAC_PROTOCOL_STATUS_SUCCESS);
    guac_socket_flush(user->socket);

    /* Send an immediate, non-blocking state so the client has something to
     * render; the client may request an authoritative value with
     * "refresh-status". */
    guac_ipmi_control_send_state(user, user->client, false,
            GUAC_IPMI_POWER_STATE_UNKNOWN);

}
