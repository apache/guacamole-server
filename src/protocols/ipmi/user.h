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

#ifndef GUAC_IPMI_USER_H
#define GUAC_IPMI_USER_H

#include "settings.h"

#include <guacamole/stream.h>
#include <guacamole/user.h>

#include <pthread.h>

/**
 * IPMI-specific data of a single user, stored in user->data.
 */
typedef struct guac_ipmi_user {

    /**
     * The connection settings parsed from this user's arguments. The owner's
     * settings are shared with (and freed along with) the client.
     */
    guac_ipmi_settings* settings;

    /**
     * The outbound "ipmi-status" pipe stream opened for this user, or NULL if
     * none could be allocated.
     */
    guac_stream* status_stream;

    /**
     * The stream of the System Event Log download in progress for this user,
     * or NULL if none.
     */
    guac_stream* sel_download;

    /**
     * The inbound "ipmi-control" pipe stream currently open for this user,
     * or NULL if none. Only one may be open at a time. Its reassembly state is
     * freed when the stream ends, or when the user leaves without ending it.
     * Accessed only by the user's input thread.
     */
    guac_stream* control_stream;

    /**
     * Lock guarding sel_download and the state of the download it refers to.
     */
    pthread_mutex_t lock;

} guac_ipmi_user;

/**
 * Handler for joining users.
 */
guac_user_join_handler guac_ipmi_user_join_handler;

/**
 * Handler for leaving users.
 */
guac_user_leave_handler guac_ipmi_user_leave_handler;

#endif
