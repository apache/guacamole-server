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

#include "chassis.h"
#include "control.h"
#include "settings.h"
#include "terminal/terminal.h"
#include "worker.h"

#include <guacamole/recording.h>
#include <guacamole/thread.h>
#include <ipmiconsole.h>

#include <pthread.h>
#include <stdbool.h>
#include <time.h>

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
     * The state of the SOL session, as announced on the status pipe. Only
     * GUAC_IPMI_SOL_CONNECTED means console_ctx may be used; console_ctx
     * itself remains non-NULL until teardown so that it can be destroyed.
     * Guarded by state_lock.
     */
    guac_ipmi_sol_state sol_state;

    /**
     * The last chassis power state read from the BMC, as announced on the
     * status pipe. Guarded by state_lock.
     */
    guac_ipmi_power_state power_state;

    /**
     * The power action whose effect is being followed, announced on the
     * status pipe as "power pending" in place of power_state, or
     * GUAC_IPMI_POWER_NONE. Guarded by state_lock.
     */
    guac_ipmi_power_action power_pending;

    /**
     * Whether the power state has been read successfully at least once, in
     * which case power_checked_at is valid. Guarded by state_lock.
     */
    bool power_checked;

    /**
     * When the power state was last read successfully (CLOCK_MONOTONIC).
     * Guarded by state_lock.
     */
    struct timespec power_checked_at;

    /**
     * The interval, in seconds, between periodic reads of the power state, as
     * given by the owner's "status-interval" parameter, or zero if there are
     * none. Announced to every user. Guarded by state_lock.
     */
    int status_interval;

    /**
     * The current boot device override, as set through the "boot-device"
     * argument. It is applied by the connect-time chassis job and again
     * whenever it changes. Guarded by state_lock.
     */
    guac_ipmi_boot_device boot_device;

    /**
     * Whether boot device overrides persist across boots, as set through the
     * "boot-device-persistent" argument. Guarded by state_lock.
     */
    bool boot_persistent;

    /**
     * The current identify interval, in seconds, as set through the
     * "identify-interval" argument. Guarded by state_lock.
     */
    int identify_interval;

    /**
     * Whether the free handler has begun tearing down the connection. Once
     * set, the client thread stops waiting for the SOL session and does not
     * publish console_ctx or console_fd. Guarded by state_lock.
     */
    bool stopping;

    /**
     * Mutex guarding stopping, the power state (power_state, power_pending,
     * power_checked and power_checked_at), status_interval, the values set
     * through argv
     * (boot_device, boot_persistent and identify_interval), and the SOL
     * connection state
     * (console_ctx, console_fd and sol_state), which the client thread
     * publishes together once the SOL session is established.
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
     * The worker performing every chassis operation of this connection.
     */
    guac_ipmi_worker* worker;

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
