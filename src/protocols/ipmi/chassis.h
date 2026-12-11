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

#ifndef GUAC_IPMI_CHASSIS_H
#define GUAC_IPMI_CHASSIS_H

#include "settings.h"

#include <guacamole/client.h>

#include <stdarg.h>
#include <stdbool.h>

/**
 * The value returned by guac_ipmi_chassis_sel() when the System Event Log walk
 * was stopped early by its cancel check.
 */
#define GUAC_IPMI_CHASSIS_CANCELLED 2

/**
 * Handler receiving the log messages produced by chassis operations.
 *
 * @param data
 *     The log_data of the guac_ipmi_chassis_config in use.
 *
 * @param level
 *     The level of the message.
 *
 * @param format
 *     A printf-style format string.
 *
 * @param args
 *     The arguments of the format string.
 */
typedef void guac_ipmi_chassis_log_handler(void* data,
        guac_client_log_level level, const char* format, va_list args);

/**
 * Function polled by a long-running chassis operation to determine whether it
 * should stop early.
 *
 * @param data
 *     The arbitrary data passed alongside the function.
 *
 * @return
 *     Non-zero if the operation should stop, zero otherwise.
 */
typedef int guac_ipmi_chassis_cancel_check(void* data);

/**
 * Everything needed to open a chassis (IPMI 2.0 out-of-band) session with the
 * BMC. Chassis operations read only this structure, never the connection
 * settings or any other connection state, so that they can run on a thread
 * which may outlive the connection.
 */
typedef struct guac_ipmi_chassis_config {

    /**
     * The hostname or IP address of the BMC, as configured. Used to name
     * System Event Log downloads.
     */
    char* hostname;

    /**
     * The numeric IP address of the BMC, resolved from hostname by the
     * client thread, which chassis sessions connect to so that they never
     * perform name resolution themselves.
     */
    char* address;

    /**
     * The username to authenticate with, or NULL.
     */
    char* username;

    /**
     * The password to authenticate with, or NULL.
     */
    char* password;

    /**
     * The BMC key (K_g), which may contain null bytes, or NULL.
     */
    char* k_g;

    /**
     * The length of k_g, in bytes.
     */
    int k_g_length;

    /**
     * The privilege level to request.
     */
    guac_ipmi_privilege_level privilege_level;

    /**
     * The RMCP+ cipher suite ID.
     */
    int cipher_suite;

    /**
     * The encryption policy, checked again before any session is opened.
     */
    guac_ipmi_encryption_policy encryption_policy;

    /**
     * The libfreeipmi (IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_*) workaround flags.
     */
    unsigned int chassis_workaround_flags;

    /**
     * The session timeout, in milliseconds.
     */
    int chassis_timeout;

    /**
     * The packet retransmission timeout, in milliseconds.
     */
    int chassis_retransmission_timeout;

    /**
     * The handler receiving log messages, or NULL to discard them.
     */
    guac_ipmi_chassis_log_handler* log_handler;

    /**
     * The arbitrary data passed to log_handler.
     */
    void* log_data;

} guac_ipmi_chassis_config;

/**
 * The chassis power state as reported by the BMC, decoded from the chassis
 * status response rather than inferred from a human-readable string.
 */
typedef enum guac_ipmi_power_state {

    /** The power state could not be determined. */
    GUAC_IPMI_POWER_STATE_UNKNOWN,

    /** The chassis is powered off. */
    GUAC_IPMI_POWER_STATE_OFF,

    /** The chassis is powered on. */
    GUAC_IPMI_POWER_STATE_ON

} guac_ipmi_power_state;

/**
 * Performs the given chassis power action against the BMC described by the
 * given chassis configuration. A short-lived IPMI 2.0 out-of-band session,
 * separate from the Serial-over-LAN session, is opened to issue the command
 * and closed immediately afterward.
 *
 * @param config
 *     The chassis configuration describing the BMC to connect to.
 *
 * @param action
 *     The power action to perform. GUAC_IPMI_POWER_NONE is a no-op which
 *     returns success.
 *
 * @return
 *     Zero if the action was issued successfully, non-zero otherwise.
 */
int guac_ipmi_chassis_power(const guac_ipmi_chassis_config* config,
        guac_ipmi_power_action action);

/**
 * Applies or clears a boot device override against the BMC described by the
 * given chassis configuration, affecting either the next boot only or all
 * subsequent boots.
 *
 * @param config
 *     The chassis configuration describing the BMC to connect to.
 *
 * @param device
 *     The boot device to force. GUAC_IPMI_BOOT_NONE clears any existing
 *     override, by setting valid boot flags which select no override (the
 *     same encoding as "ipmitool chassis bootdev none").
 *
 * @param persistent
 *     Whether the override should persist across boots (true) or apply only to
 *     the next boot (false).
 *
 * @return
 *     Zero if the override was applied successfully, non-zero otherwise.
 */
int guac_ipmi_chassis_set_boot_device(const guac_ipmi_chassis_config* config,
        guac_ipmi_boot_device device, bool persistent);

/**
 * Retrieves the current chassis power status from the BMC, writing a
 * human-readable, single-line summary into the given buffer.
 *
 * @param config
 *     The chassis configuration describing the BMC to connect to.
 *
 * @param buffer
 *     The buffer into which the status summary should be written.
 *
 * @param size
 *     The size of the given buffer, in bytes.
 *
 * @return
 *     The power state of the chassis, or GUAC_IPMI_POWER_STATE_UNKNOWN if the
 *     status could not be retrieved, in which case the given buffer is left
 *     untouched.
 */
guac_ipmi_power_state guac_ipmi_chassis_status(
        const guac_ipmi_chassis_config* config, char* buffer, int size);

/**
 * Activates the chassis identify LED for the given duration.
 *
 * @param config
 *     The chassis configuration describing the BMC to connect to.
 *
 * @param interval
 *     The number of seconds the identify LED should remain on.
 *
 * @return
 *     Zero if the identify command was issued successfully, non-zero
 *     otherwise.
 */
int guac_ipmi_chassis_identify(const guac_ipmi_chassis_config* config,
        int interval);

/**
 * Reads the BMC's System Event Log (SEL), keeping the most recent entries, and
 * returns them as human-readable text, one entry per line, oldest first.
 *
 * @param config
 *     The chassis configuration describing the BMC to connect to.
 *
 * @param max_entries
 *     The maximum number of entries to keep. Older entries are dropped.
 *
 * @param text
 *     Receives the newly-allocated, null-terminated text, which must be freed
 *     with guac_mem_free(), or NULL on failure.
 *
 * @param length
 *     Receives the length of the text, in bytes.
 *
 * @param entries
 *     Receives the number of entries in the text.
 *
 * @param cancelled
 *     A function polled before each record is formatted; once it returns
 *     non-zero, the walk stops. May be NULL.
 *
 * @param cancel_data
 *     Arbitrary data to pass to the cancel check.
 *
 * @return
 *     Zero if the System Event Log was read successfully,
 *     GUAC_IPMI_CHASSIS_CANCELLED if the cancel check stopped the walk, or
 *     another non-zero value on failure.
 */
int guac_ipmi_chassis_sel(const guac_ipmi_chassis_config* config,
        int max_entries, char** text, int* length, int* entries,
        guac_ipmi_chassis_cancel_check* cancelled, void* cancel_data);

#endif
