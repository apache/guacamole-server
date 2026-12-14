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
#include "clipboard.h"
#include "control.h"
#include "input.h"
#include "ipmi.h"
#include "pipe.h"
#include "settings.h"
#include "terminal/terminal.h"
#include "user.h"

#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/user.h>

#include <pthread.h>

int guac_ipmi_user_join_handler(guac_user* user, int argc, char** argv) {

    guac_client* client = user->client;
    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;

    /* Parse provided arguments */
    guac_ipmi_settings* settings = guac_ipmi_parse_args(user,
            argc, (const char**) argv);

    /* Fail if settings cannot be parsed */
    if (settings == NULL) {
        guac_user_log(user, GUAC_LOG_INFO,
                "Badly formatted client arguments.");
        return 1;
    }

    /* Store settings at user level */
    guac_ipmi_user* ipmi_user = guac_mem_zalloc(sizeof(guac_ipmi_user));
    ipmi_user->settings = settings;
    pthread_mutex_init(&ipmi_user->lock, NULL);
    user->data = ipmi_user;

    /* The owner's settings seed the values changeable through argv, and the
     * status interval, before any of them is announced */
    if (user->owner) {
        pthread_mutex_lock(&ipmi_client->state_lock);
        ipmi_client->boot_device = settings->boot_device;
        ipmi_client->boot_persistent = settings->boot_persistent;
        ipmi_client->identify_interval = settings->identify_interval;
        ipmi_client->status_interval = settings->status_interval;
        pthread_mutex_unlock(&ipmi_client->state_lock);
    }

    /* Every user, read-only included, receives the chassis state */
    guac_ipmi_status_open(user);

    /* Connect via IPMI if owner */
    if (user->owner) {

        /* Store owner's settings at client level */
        ipmi_client->settings = settings;

        /* Start client thread */
        if (guac_thread_create(&ipmi_client->client_thread,
                    guac_ipmi_client_thread, (void*) client, "ipmi-client")) {
            guac_client_abort(client, GUAC_PROTOCOL_STATUS_SERVER_ERROR,
                    "Unable to start IPMI client thread");

            /* A failed join is never followed by the leave handler. The
             * settings stay with the client, which frees them. */
            if (ipmi_user->status_stream != NULL)
                guac_user_free_stream(user, ipmi_user->status_stream);
            pthread_mutex_destroy(&ipmi_user->lock);
            guac_mem_free(ipmi_user);
            user->data = NULL;
            return 1;
        }

    }

    /* Only handle events if not read-only */
    if (!settings->read_only) {

        /* General mouse/keyboard events */
        user->key_handler = guac_ipmi_user_key_handler;
        user->mouse_handler = guac_ipmi_user_mouse_handler;

        /* Inbound (client to server) clipboard transfer */
        if (!settings->disable_paste)
            user->clipboard_handler = guac_ipmi_clipboard_handler;

        /* STDIN redirection */
        user->pipe_handler = guac_ipmi_pipe_handler;

        /* Updates to connection parameters */
        user->argv_handler = guac_ipmi_argv_handler;

        /* Display size change events */
        user->size_handler = guac_ipmi_user_size_handler;

    }

    return 0;

}

int guac_ipmi_user_leave_handler(guac_user* user) {

    guac_ipmi_client* ipmi_client =
        (guac_ipmi_client*) user->client->data;

    /* Remove the user from the terminal, if the terminal exists yet */
    if (ipmi_client->term != NULL)
        guac_terminal_remove_user(ipmi_client->term, user);

    guac_ipmi_user* ipmi_user = (guac_ipmi_user*) user->data;
    if (ipmi_user == NULL)
        return 0;

    /* Abandon any System Event Log download still in progress, and free the
     * state of a control pipe left open */
    guac_ipmi_control_free_sel_download(user);
    guac_ipmi_control_close(user);

    if (ipmi_user->status_stream != NULL)
        guac_user_free_stream(user, ipmi_user->status_stream);

    /* Free settings if not owner (owner settings will be freed with client) */
    if (!user->owner)
        guac_ipmi_settings_free(ipmi_user->settings);

    pthread_mutex_destroy(&ipmi_user->lock);
    guac_mem_free(ipmi_user);
    user->data = NULL;

    return 0;
}
