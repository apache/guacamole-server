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

#include "control.h"
#include "ipmi.h"
#include "pipe.h"
#include "terminal/terminal.h"
#include "user.h"

#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/user.h>

#include <string.h>

int guac_ipmi_pipe_handler(guac_user* user, guac_stream* stream,
        char* mimetype, char* name) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    /* Redirect STDIN if pipe has required name */
    if (strcmp(name, GUAC_IPMI_STDIN_PIPE_NAME) == 0) {

        /* Refuse the stream until the terminal exists */
        if (ipmi_client->term == NULL) {
            guac_protocol_send_ack(user->socket, stream,
                    "Terminal not yet available.",
                    GUAC_PROTOCOL_STATUS_RESOURCE_CONFLICT);
            guac_socket_flush(user->socket);
            return 0;
        }

        guac_terminal_send_stream(ipmi_client->term, user, stream);
        return 0;
    }

    /* Chassis action requests, unless this user may not control the
     * chassis */
    if (strcmp(name, GUAC_IPMI_CONTROL_PIPE_NAME) == 0) {

        guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
        if (ipmi_user->settings->disable_power_control) {
            guac_protocol_send_ack(user->socket, stream,
                    "Chassis control is disabled for this user.",
                    GUAC_PROTOCOL_STATUS_CLIENT_FORBIDDEN);
            guac_socket_flush(user->socket);
            return 0;
        }

        guac_ipmi_control_open(user, stream);
        return 0;
    }

    /* No other inbound pipe streams are supported */
    guac_protocol_send_ack(user->socket, stream, "No such input stream.",
            GUAC_PROTOCOL_STATUS_RESOURCE_NOT_FOUND);
    guac_socket_flush(user->socket);
    return 0;

}
