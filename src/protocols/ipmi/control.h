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

#ifndef GUAC_IPMI_CONTROL_H
#define GUAC_IPMI_CONTROL_H

#include "chassis.h"

#include <guacamole/client.h>
#include <guacamole/stream.h>
#include <guacamole/user.h>

#include <stdbool.h>
#include <stddef.h>

/**
 * The name of the inbound (client to server) pipe carrying chassis action
 * requests. Each request is one line of plain text:
 *
 *     request  = id SP action [SP arg] LF
 *     id       = 1*16 ( ALPHA / DIGIT / "-" )
 *     action   = "power-on" / "power-off" / "power-cycle" / "hard-reset"
 *              / "soft-shutdown" / "diagnostic-interrupt"
 *              / "identify" / "refresh-status" / "read-sel" / "break"
 *
 * No action currently takes an argument. Every request is answered with a
 * "result" line on the GUAC_IPMI_STATUS_PIPE_NAME pipe carrying its id.
 */
#define GUAC_IPMI_CONTROL_PIPE_NAME "ipmi-control"

/**
 * The name of the outbound (server to client) pipe carrying connection state
 * and request results, opened for every user when they join. Each line is
 * plain text terminated by a newline:
 *
 *     version 1                       (always first)
 *     access control|read-only|no-power
 *     status-interval <seconds>
 *     power on|off|unknown
 *     power pending <action>
 *     checked <age>
 *     sol connected|connecting|disconnected
 *     identify <seconds>
 *     result <id|-> ok|busy|denied|error <text>
 *
 * "power" is sent only when it changes; "power pending" names the power
 * action whose effect is being followed. "checked" is sent after each
 * successful read of the power state, with the number of seconds since that
 * read (0, except for a joining user). "status-interval" is the number of
 * seconds between periodic reads, or 0 if there are none. The server never
 * waits for acknowledgements of this stream.
 */
#define GUAC_IPMI_STATUS_PIPE_NAME "ipmi-status"

/**
 * The maximum length, in bytes, of an inbound request line, excluding its
 * newline.
 */
#define GUAC_IPMI_CONTROL_LINE_LENGTH 256

/**
 * The size of the buffer reassembling an inbound request line, including its
 * null terminator.
 */
#define GUAC_IPMI_CONTROL_BUFFER_LENGTH (GUAC_IPMI_CONTROL_LINE_LENGTH + 1)

/**
 * The maximum length of a request id, in characters.
 */
#define GUAC_IPMI_CONTROL_ID_LENGTH 16

/**
 * The id carried by every "result" line which reports the outcome of a boot
 * device override set through the "boot-device" argument. Such an override
 * has no request id, so this id is reserved, and is refused in requests.
 */
#define GUAC_IPMI_RESULT_ID_BOOT "boot"

/**
 * The maximum length, in bytes, of an outbound status line, including its
 * newline.
 */
#define GUAC_IPMI_STATUS_LINE_LENGTH 256

/**
 * The kind of action which may be requested over the
 * GUAC_IPMI_CONTROL_PIPE_NAME pipe. Which power action a
 * GUAC_IPMI_ACTION_POWER request asks for is given separately, as a
 * guac_ipmi_power_action.
 */
typedef enum guac_ipmi_action {

    /**
     * A chassis power action: power on, power off, power cycle, hard reset,
     * soft shutdown or diagnostic interrupt.
     */
    GUAC_IPMI_ACTION_POWER,

    /**
     * Turn the chassis identify LED on for the identify interval.
     */
    GUAC_IPMI_ACTION_IDENTIFY,

    /**
     * Read the chassis power state.
     */
    GUAC_IPMI_ACTION_REFRESH_STATUS,

    /**
     * Read the System Event Log and send it to the user as a file.
     */
    GUAC_IPMI_ACTION_READ_SEL,

    /**
     * Send a serial break over the SOL session.
     */
    GUAC_IPMI_ACTION_BREAK

} guac_ipmi_action;

/**
 * The outcome of parsing an inbound request line.
 */
typedef enum guac_ipmi_request_status {

    /**
     * The request is valid.
     */
    GUAC_IPMI_REQUEST_OK,

    /**
     * The line is not a request at all: the id is missing or invalid, the
     * action is missing, or the line is too long. The id must not be used.
     */
    GUAC_IPMI_REQUEST_MALFORMED,

    /**
     * The id is valid but the action is not recognized.
     */
    GUAC_IPMI_REQUEST_UNKNOWN_ACTION,

    /**
     * The id and action are valid, but an argument was given to an action
     * which takes none.
     */
    GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT

} guac_ipmi_request_status;

/**
 * The access a user has to chassis control, as announced in the "access"
 * status line.
 */
typedef enum guac_ipmi_access {

    /**
     * The user may request any action.
     */
    GUAC_IPMI_ACCESS_CONTROL,

    /**
     * The user is read-only and may request nothing.
     */
    GUAC_IPMI_ACCESS_READ_ONLY,

    /**
     * The user may use the console but not control the chassis.
     */
    GUAC_IPMI_ACCESS_NO_POWER

} guac_ipmi_access;

/**
 * The state of the SOL session, as announced in the "sol" status line.
 */
typedef enum guac_ipmi_sol_state {

    /**
     * The SOL session is being established.
     */
    GUAC_IPMI_SOL_CONNECTING,

    /**
     * The SOL session is established.
     */
    GUAC_IPMI_SOL_CONNECTED,

    /**
     * There is no SOL session.
     */
    GUAC_IPMI_SOL_DISCONNECTED

} guac_ipmi_sol_state;

/**
 * The status of a request result, as announced in a "result" status line.
 */
typedef enum guac_ipmi_result_status {

    /**
     * The request succeeded.
     */
    GUAC_IPMI_RESULT_OK,

    /**
     * The request was refused because another operation is in progress, or
     * the connection is not ready yet. It may be retried.
     */
    GUAC_IPMI_RESULT_BUSY,

    /**
     * The user may not perform the request.
     */
    GUAC_IPMI_RESULT_DENIED,

    /**
     * The request failed.
     */
    GUAC_IPMI_RESULT_ERROR

} guac_ipmi_result_status;

/**
 * Per-inbound-stream reassembly state for the control pipe.
 */
typedef struct guac_ipmi_control_stream {

    /**
     * Buffer accumulating the current (possibly partial) inbound line.
     */
    char buffer[GUAC_IPMI_CONTROL_BUFFER_LENGTH];

    /**
     * The number of bytes currently held in the buffer.
     */
    int length;

    /**
     * Whether the current line has overflowed the buffer, in which case all
     * bytes up to and including the next newline are skipped rather than
     * buffered.
     */
    bool discarding;

} guac_ipmi_control_stream;

/**
 * Handler invoked by guac_ipmi_control_feed_line() for each complete inbound
 * line.
 *
 * @param line
 *     The complete, null-terminated line, excluding its newline. The buffer
 *     is reused once the handler returns.
 *
 * @param data
 *     The arbitrary data passed to guac_ipmi_control_feed_line().
 */
typedef void guac_ipmi_control_line_handler(const char* line, void* data);

/**
 * Appends the given bytes to the reassembly state of an inbound control pipe
 * stream, invoking the given handler for each complete, non-empty line as its
 * terminating newline arrives. Lines may span any number of calls. A line
 * longer than GUAC_IPMI_CONTROL_LINE_LENGTH is discarded entirely, up to and
 * including its newline, so that no fragment of it is ever passed to the
 * handler.
 *
 * @param cs
 *     The reassembly state of the inbound stream.
 *
 * @param data
 *     The bytes received.
 *
 * @param length
 *     The number of bytes received.
 *
 * @param handler
 *     The handler to invoke for each complete line.
 *
 * @param handler_data
 *     Arbitrary data to pass to the handler.
 */
void guac_ipmi_control_feed_line(guac_ipmi_control_stream* cs,
        const char* data, int length, guac_ipmi_control_line_handler* handler,
        void* handler_data);

/**
 * Parses one inbound request line. This performs no I/O. A request whose id
 * is GUAC_IPMI_RESULT_ID_BOOT is malformed, as that id is reserved for the
 * results of boot device overrides.
 *
 * @param line
 *     The null-terminated line, excluding its newline.
 *
 * @param id
 *     The buffer receiving the request id. It is set to an empty string
 *     unless the id is valid.
 *
 * @param id_len
 *     The size of the id buffer, which must be at least
 *     GUAC_IPMI_CONTROL_ID_LENGTH + 1 bytes for any id to be accepted.
 *
 * @param action
 *     The variable receiving the kind of action, set only when
 *     GUAC_IPMI_REQUEST_OK or GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT is
 *     returned.
 *
 * @param power
 *     The variable receiving the power action of a GUAC_IPMI_ACTION_POWER
 *     request, or GUAC_IPMI_POWER_NONE for any other kind of action. Set
 *     whenever action is set.
 *
 * @return
 *     The outcome of parsing the line.
 */
guac_ipmi_request_status guac_ipmi_control_parse_request(const char* line,
        char* id, size_t id_len, guac_ipmi_action* action,
        guac_ipmi_power_action* power);

/**
 * Returns the name under which the given power action is requested over the
 * GUAC_IPMI_CONTROL_PIPE_NAME pipe, such as "power-cycle".
 *
 * @param power
 *     The power action.
 *
 * @return
 *     The static name of the power action, or NULL if it has none (such as
 *     GUAC_IPMI_POWER_NONE).
 */
const char* guac_ipmi_control_power_action_name(guac_ipmi_power_action power);

/**
 * Formats the "version" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_version(char* buffer, int size);

/**
 * Formats an "access" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param access
 *     The access to announce.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_access(char* buffer, int size,
        guac_ipmi_access access);

/**
 * Formats a "power" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param power
 *     The power state to announce.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_power(char* buffer, int size,
        guac_ipmi_power_state power);

/**
 * Formats a "power pending" status line, naming the power action whose effect
 * is being followed.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param action
 *     The power action being followed. An action without a name (such as
 *     GUAC_IPMI_POWER_NONE) is announced as "power unknown".
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_power_pending(char* buffer, int size,
        guac_ipmi_power_action action);

/**
 * Formats a "checked" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param age
 *     The number of seconds since the power state was last read
 *     successfully.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_checked(char* buffer, int size, int age);

/**
 * Formats a "status-interval" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param seconds
 *     The number of seconds between periodic reads of the power state, or 0
 *     if there are none.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_status_interval(char* buffer, int size,
        int seconds);

/**
 * Formats a "sol" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param sol
 *     The SOL state to announce.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_sol(char* buffer, int size,
        guac_ipmi_sol_state sol);

/**
 * Formats an "identify" status line.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param seconds
 *     The identify interval to announce, in seconds.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_identify(char* buffer, int size, int seconds);

/**
 * Formats a "result" status line. Control characters in the text are replaced
 * with spaces, and the text is truncated as needed so that the line, newline
 * included, fits the buffer.
 *
 * @param buffer
 *     The buffer receiving the line, which is always null-terminated and,
 *     if size is at least 2, newline-terminated.
 *
 * @param size
 *     The size of the buffer, in bytes.
 *
 * @param id
 *     The id of the request answered, or NULL or "" for none ("-").
 *
 * @param status
 *     The status of the result.
 *
 * @param text
 *     A human-readable description of the result, or NULL for none.
 *
 * @return
 *     The length of the formatted line, excluding the null terminator.
 */
int guac_ipmi_status_format_result(char* buffer, int size, const char* id,
        guac_ipmi_result_status status, const char* text);

/**
 * Opens the GUAC_IPMI_STATUS_PIPE_NAME pipe to a joining user and sends the
 * "version", "access", "status-interval", "power", "checked" (if the power
 * state has been read), "sol" and "identify" lines. The user's
 * guac_ipmi_user must already be stored in user->data.
 *
 * @param user
 *     The joining user.
 */
void guac_ipmi_status_open(guac_user* user);

/**
 * Sends the current "power", "checked", "sol" and "identify" lines to every
 * pending user, so that a state change made while they were joining is not
 * missed.
 *
 * @param client
 *     The client whose pending users should be synchronized.
 */
void guac_ipmi_status_sync_pending(guac_client* client);

/**
 * Records a chassis power state just read, ending any "power pending" state,
 * and announces it to every user and pending user if it differs from what was
 * last announced. A state other than GUAC_IPMI_POWER_STATE_UNKNOWN is a
 * successful read, which is also announced with a "checked" line.
 *
 * @param client
 *     The client whose power state was read.
 *
 * @param power
 *     The power state read, or GUAC_IPMI_POWER_STATE_UNKNOWN if it could not
 *     be read.
 */
void guac_ipmi_status_set_power(guac_client* client,
        guac_ipmi_power_state power);

/**
 * Records that the effect of the given power action is being followed, and
 * announces it to every user and pending user as "power pending".
 *
 * @param client
 *     The client whose chassis received the power action.
 *
 * @param action
 *     The power action which succeeded.
 */
void guac_ipmi_status_set_power_pending(guac_client* client,
        guac_ipmi_power_action action);

/**
 * Records a successful read of the power state which does not change what is
 * announced (a passing state read while a power action is followed), and
 * announces the read to every user and pending user with a "checked" line.
 *
 * @param client
 *     The client whose power state was read.
 */
void guac_ipmi_status_set_checked(guac_client* client);

/**
 * Records the SOL state and announces it to every user and pending user.
 *
 * @param client
 *     The client whose SOL state changed.
 *
 * @param sol
 *     The new SOL state.
 */
void guac_ipmi_status_set_sol(guac_client* client, guac_ipmi_sol_state sol);

/**
 * Records the identify interval and announces it to every user and pending
 * user.
 *
 * @param client
 *     The client whose identify interval changed.
 *
 * @param seconds
 *     The new identify interval, in seconds.
 */
void guac_ipmi_status_set_identify(guac_client* client, int seconds);

/**
 * Sends a "result" line which answers no request of any user to every user
 * and pending user.
 *
 * @param client
 *     The client whose users should receive the result.
 *
 * @param id
 *     GUAC_IPMI_RESULT_ID_BOOT for the outcome of a boot device override, or
 *     NULL for any other result (sent with id "-").
 *
 * @param status
 *     The status of the result.
 *
 * @param text
 *     A human-readable description of the result.
 */
void guac_ipmi_status_broadcast_result(guac_client* client, const char* id,
        guac_ipmi_result_status status, const char* text);

/**
 * Sends a "result" line to the given user.
 *
 * @param user
 *     The user to send the result to.
 *
 * @param id
 *     The id of the request answered, or NULL or "" for none.
 *
 * @param status
 *     The status of the result.
 *
 * @param text
 *     A human-readable description of the result.
 */
void guac_ipmi_status_send_result(guac_user* user, const char* id,
        guac_ipmi_result_status status, const char* text);

/**
 * Starts sending the given System Event Log text to the given user as a file
 * download, paced by the user's acknowledgements, and reports the outcome
 * with a "result" line. Only one download per user may be in progress.
 *
 * @param user
 *     The user which requested the System Event Log.
 *
 * @param id
 *     The id of the request.
 *
 * @param hostname
 *     The hostname of the BMC, used in the file name.
 *
 * @param text
 *     The System Event Log text. Ownership passes to this function, which
 *     frees it when the download ends or cannot start.
 *
 * @param length
 *     The length of the text, in bytes.
 *
 * @param entries
 *     The number of entries in the text.
 */
void guac_ipmi_control_start_sel_download(guac_user* user, const char* id,
        const char* hostname, char* text, int length, int entries);

/**
 * Frees any System Event Log download still in progress for the given user.
 * Called when the user leaves.
 *
 * @param user
 *     The leaving user.
 */
void guac_ipmi_control_free_sel_download(guac_user* user);

/**
 * Sets up an inbound GUAC_IPMI_CONTROL_PIPE_NAME pipe stream just opened by
 * the given user, installing the handlers that parse and dispatch requests.
 *
 * @param user
 *     The user which opened the control pipe.
 *
 * @param stream
 *     The inbound pipe stream.
 */
void guac_ipmi_control_open(guac_user* user, guac_stream* stream);

/**
 * Frees the reassembly state of the user's inbound
 * GUAC_IPMI_CONTROL_PIPE_NAME pipe stream, if one is open. Called when the
 * stream ends, and when the user leaves without ending it.
 *
 * @param user
 *     The user owning the control pipe.
 */
void guac_ipmi_control_close(guac_user* user);

#endif
