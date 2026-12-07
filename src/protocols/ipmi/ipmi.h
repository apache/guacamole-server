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

#ifndef GUAC_IPMI_H
#define GUAC_IPMI_H

#include "settings.h"
#include "terminal/terminal.h"

#include <guacamole/recording.h>
#include <guacamole/thread.h>
#include <ipmiconsole.h>

#include <pthread.h>
#include <stdbool.h>

/**
 * IPMI-specific client data.
 */
typedef struct guac_ipmi_client {

    /**
     * IPMI connection settings.
     */
    guac_ipmi_settings* settings;

    /**
     * The IPMI client thread.
     */
    guac_thread client_thread;

    /**
     * The libipmiconsole context managing the Serial-over-LAN session, or NULL
     * if no session has been established.
     */
    ipmiconsole_ctx_t console_ctx;

    /**
     * Whether the SOL session is currently considered established. This is
     * intentionally separate from console_ctx, which remains non-NULL until
     * teardown so the libipmiconsole context can be destroyed.
     */
    bool sol_connected;

    /**
     * Whether the free handler has begun tearing down the connection. Once
     * set, the client thread stops waiting for the SOL session and does not
     * publish console_ctx or console_fd. Guarded by state_lock.
     */
    bool stopping;

    /**
     * Mutex guarding stopping, and the SOL connection state (console_ctx,
     * console_fd and sol_connected), which the client thread publishes
     * together once the SOL session is established.
     */
    pthread_mutex_t state_lock;

    /**
     * The file descriptor of the established SOL session, as returned by
     * ipmiconsole_ctx_fd(), or -1 if no session has been established. All
     * serial console input/output is read from and written to this descriptor.
     */
    int console_fd;

    /**
     * The terminal which will render all output from the SOL session.
     */
    guac_terminal* term;

    /**
     * Mutex guarding chassis_busy. Held only briefly around the test-and-set
     * and the release.
     */
    pthread_mutex_t chassis_lock;

    /**
     * Whether a chassis operation requested through the control channel is
     * currently in progress.
     */
    bool chassis_busy;

    /**
     * A background thread performing a chassis operation. No code path starts
     * this thread at present; the free handler's join of it returns at once
     * when it was never started.
     */
    guac_thread chassis_thread;

    /**
     * The in-progress session recording, or NULL if no recording is in
     * progress.
     */
    guac_recording* recording;

} guac_ipmi_client;

/**
 * Main IPMI client thread, establishing the Serial-over-LAN session and
 * transferring SOL output to the terminal.
 *
 * @param data
 *     The guac_client associated with the IPMI connection.
 *
 * @return
 *     Always NULL.
 */
void* guac_ipmi_client_thread(void* data);

#endif
