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

#include "pipe.h"
#include "serial.h"
#include "stream.h"
#include "terminal/terminal.h"

#include <guacamole/mem.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/user.h>

#include <ctype.h>
#include <stdbool.h>
#include <string.h>

/**
 * The size, in bytes, of the buffer holding a single control command token,
 * including its null terminator. The longest recognized command ("dtr-off" or
 * "rts-off") is 7 bytes, so this leaves generous room for future commands
 * while keeping the per-stream buffer small and fixed. Tokens which do not fit
 * cannot be valid commands and are discarded in their entirety.
 */
#define GUAC_SERIAL_CONTROL_TOKEN_LENGTH 64

/**
 * Per-inbound-stream reassembly state for the control pipe. Control commands
 * are whitespace-delimited plain-text tokens which may span multiple blobs.
 */
typedef struct guac_serial_control_stream {

    /**
     * Buffer accumulating the current (possibly partial) command token.
     */
    char token[GUAC_SERIAL_CONTROL_TOKEN_LENGTH];

    /**
     * The number of bytes currently held in the token buffer.
     */
    int length;

    /**
     * Whether the current token has exceeded the token buffer and is being
     * discarded. While true, all characters up to the next whitespace are
     * ignored, so that no part of an oversized token is dispatched.
     */
    bool discarding;

} guac_serial_control_stream;

/**
 * Executes a single, complete control command token.
 *
 * @param user
 *     The user which sent the command.
 *
 * @param token
 *     The null-terminated command token.
 */
static void guac_serial_control_dispatch(guac_user* user, const char* token) {

    guac_client* client = user->client;
    guac_serial_client* serial_client = (guac_serial_client*) client->data;
    guac_serial_stream* stream = serial_client->stream;

    /* All commands operate on an established stream */
    if (stream == NULL)
        return;

    /* Send a serial break */
    if (strcmp(token, "break") == 0)
        guac_serial_stream_send_break(stream);

    /* Toggle the DTR modem control line */
    else if (strcmp(token, "dtr-on") == 0)
        guac_serial_stream_set_line(stream, GUAC_SERIAL_CONTROL_LINE_DTR, true);
    else if (strcmp(token, "dtr-off") == 0)
        guac_serial_stream_set_line(stream, GUAC_SERIAL_CONTROL_LINE_DTR, false);

    /* Toggle the RTS modem control line */
    else if (strcmp(token, "rts-on") == 0)
        guac_serial_stream_set_line(stream, GUAC_SERIAL_CONTROL_LINE_RTS, true);
    else if (strcmp(token, "rts-off") == 0)
        guac_serial_stream_set_line(stream, GUAC_SERIAL_CONTROL_LINE_RTS, false);

    /* Ignore unrecognized commands */
    else
        guac_client_log(client, GUAC_LOG_DEBUG, "Ignoring unknown serial "
                "control command: \"%s\".", token);

}

/**
 * Handler for "blob" instructions received on the inbound "serial-control"
 * pipe stream, as defined by guac_user_blob_handler. Reassembles the received
 * data into whitespace-delimited plain-text tokens, dispatching each complete
 * token via guac_serial_control_dispatch(). Tokens which exceed the reassembly
 * buffer are dropped. Each blob is acknowledged once processed.
 *
 * @param user
 *     The user that sent the blob.
 *
 * @param stream
 *     The control pipe stream on which the blob was received. Its data member
 *     points to the guac_serial_control_stream holding reassembly state.
 *
 * @param data
 *     The blob data received.
 *
 * @param length
 *     The number of bytes of blob data received.
 *
 * @return
 *     Zero if the blob was handled successfully, non-zero otherwise. This
 *     handler always returns zero.
 */
static int guac_serial_control_blob_handler(guac_user* user,
        guac_stream* stream, void* data, int length) {

    guac_serial_control_stream* cs =
        (guac_serial_control_stream*) stream->data;
    const char* in = (const char*) data;

    for (int i = 0; i < length; i++) {

        char c = in[i];

        /* A whitespace character completes the current token */
        if (isspace((unsigned char) c)) {
            if (cs->length > 0 && !cs->discarding) {
                cs->token[cs->length] = '\0';
                guac_serial_control_dispatch(user, cs->token);
            }
            cs->length = 0;
            cs->discarding = false;
        }

        /* Ignore the remainder of an oversized token */
        else if (cs->discarding)
            continue;

        /* Accumulate non-whitespace characters into the current token */
        else if (cs->length < GUAC_SERIAL_CONTROL_TOKEN_LENGTH - 1)
            cs->token[cs->length++] = c;

        /* Oversized token; discard it up to the next whitespace */
        else
            cs->discarding = true;

    }

    guac_protocol_send_ack(user->socket, stream, "OK",
            GUAC_PROTOCOL_STATUS_SUCCESS);
    guac_socket_flush(user->socket);
    return 0;

}

/**
 * Handler for the "end" instruction received on the inbound "serial-control"
 * pipe stream, as defined by guac_user_end_handler. Dispatches any final token
 * not terminated by whitespace and releases the reassembly state associated
 * with the stream.
 *
 * @param user
 *     The user that closed the control pipe.
 *
 * @param stream
 *     The control pipe stream being closed. Its data member points to the
 *     guac_serial_control_stream holding reassembly state, which is freed by
 *     this handler.
 *
 * @return
 *     Zero if the end of the stream was handled successfully, non-zero
 *     otherwise. This handler always returns zero.
 */
static int guac_serial_control_end_handler(guac_user* user,
        guac_stream* stream) {

    guac_serial_control_stream* cs =
        (guac_serial_control_stream*) stream->data;

    /* Dispatch any trailing token not followed by whitespace, unless it is
     * an oversized token being discarded */
    if (cs != NULL && cs->length > 0 && !cs->discarding) {
        cs->token[cs->length] = '\0';
        guac_serial_control_dispatch(user, cs->token);
    }

    guac_mem_free(stream->data);
    stream->data = NULL;
    return 0;

}

/**
 * Sets up an inbound "serial-control" pipe stream just opened by the given
 * user, installing the blob/end handlers that parse and dispatch control
 * commands.
 *
 * @param user
 *     The user which opened the control pipe.
 *
 * @param stream
 *     The inbound pipe stream.
 */
static void guac_serial_control_open(guac_user* user, guac_stream* stream) {

    guac_serial_control_stream* cs =
        guac_mem_zalloc(sizeof(guac_serial_control_stream));

    stream->data = cs;
    stream->blob_handler = guac_serial_control_blob_handler;
    stream->end_handler = guac_serial_control_end_handler;

    guac_protocol_send_ack(user->socket, stream, "OK",
            GUAC_PROTOCOL_STATUS_SUCCESS);
    guac_socket_flush(user->socket);

}

int guac_serial_pipe_handler(guac_user* user, guac_stream* stream,
        char* mimetype, char* name) {

    guac_client* client = user->client;
    guac_serial_client* serial_client = (guac_serial_client*) client->data;

    /* Skip if terminal not yet ready */
    if (serial_client->term == NULL)
        return 0;

    /* Redirect STDIN if pipe has required name */
    if (strcmp(name, GUAC_SERIAL_STDIN_PIPE_NAME) == 0) {
        guac_terminal_send_stream(serial_client->term, user, stream);
        return 0;
    }

    /* Out-of-band control channel */
    if (strcmp(name, GUAC_SERIAL_CONTROL_PIPE_NAME) == 0) {
        guac_serial_control_open(user, stream);
        return 0;
    }

    /* No other inbound pipe streams are supported */
    guac_protocol_send_ack(user->socket, stream, "No such input stream.",
            GUAC_PROTOCOL_STATUS_RESOURCE_NOT_FOUND);
    guac_socket_flush(user->socket);
    return 0;

}
