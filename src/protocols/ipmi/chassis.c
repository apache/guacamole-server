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
#include "settings.h"

#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/string.h>

#include <freeipmi/freeipmi.h>

#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/**
 * The maximum length, in bytes, of a single formatted SEL entry line.
 */
#define GUAC_IPMI_SEL_LINE_LENGTH 160

/**
 * The initial number of SEL entry lines for which room is allocated. The
 * room doubles as needed, up to the maximum number of entries retained.
 */
#define GUAC_IPMI_SEL_INITIAL_CAPACITY 64

/**
 * State accumulated while parsing the System Event Log. Formatted entries are
 * stored in a ring of lines such that, after parsing, it holds the most recent
 * max_entries entries.
 */
typedef struct guac_ipmi_sel_state {

    /**
     * Ring of formatted SEL entry lines, each allocated separately.
     */
    char** lines;

    /**
     * The number of lines for which room is allocated in the ring.
     */
    int capacity;

    /**
     * The maximum number of entries retained.
     */
    int max_entries;

    /**
     * The total number of SEL records parsed so far.
     */
    int total;

    /**
     * The function polled before each record to determine whether the walk
     * should stop early, or NULL if it cannot be cancelled.
     */
    guac_ipmi_chassis_cancel_check* cancelled;

    /**
     * The arbitrary data passed to the cancel check.
     */
    void* cancel_data;

    /**
     * Whether the walk was stopped early by the cancel check.
     */
    bool was_cancelled;

} guac_ipmi_sel_state;

/**
 * Logs a message through the log handler of the given chassis configuration,
 * if it has one.
 *
 * @param config
 *     The chassis configuration whose log handler should receive the message.
 *
 * @param level
 *     The level of the message.
 *
 * @param format
 *     A printf-style format string.
 *
 * @param ...
 *     The arguments of the format string.
 */
static void guac_ipmi_chassis_log(const guac_ipmi_chassis_config* config,
        guac_client_log_level level, const char* format, ...) {

    if (config->log_handler == NULL)
        return;

    va_list args;
    va_start(args, format);
    config->log_handler(config->log_data, level, format, args);
    va_end(args);

}

/**
 * Maps a guac_ipmi_privilege_level to the corresponding libfreeipmi
 * IPMI_PRIVILEGE_LEVEL_* constant. There is deliberately no fallback level: an
 * unrecognized value is reported as an error rather than being mapped to some
 * privilege the administrator did not request.
 *
 * @param privilege_level
 *     The privilege level to map.
 *
 * @return
 *     The equivalent IPMI_PRIVILEGE_LEVEL_* constant, or -1 if the given
 *     privilege level is not recognized.
 */
static int guac_ipmi_map_privilege_level(
        guac_ipmi_privilege_level privilege_level) {

    switch (privilege_level) {

        case GUAC_IPMI_PRIVILEGE_USER:
            return IPMI_PRIVILEGE_LEVEL_USER;

        case GUAC_IPMI_PRIVILEGE_OPERATOR:
            return IPMI_PRIVILEGE_LEVEL_OPERATOR;

        case GUAC_IPMI_PRIVILEGE_ADMIN:
            return IPMI_PRIVILEGE_LEVEL_ADMIN;

        default:
            return -1;

    }

}

/**
 * Maps a guac_ipmi_power_action to the corresponding libfreeipmi
 * IPMI_CHASSIS_CONTROL_* constant. There is deliberately no fallback action:
 * an unrecognized value is reported as an error so that it can never be
 * translated into a disruptive command such as a power-down.
 *
 * @param action
 *     The power action to map.
 *
 * @return
 *     The equivalent IPMI_CHASSIS_CONTROL_* constant, or -1 if the given
 *     action is GUAC_IPMI_POWER_NONE or is not recognized.
 */
static int guac_ipmi_map_power_action(guac_ipmi_power_action action) {

    switch (action) {

        case GUAC_IPMI_POWER_ON:
            return IPMI_CHASSIS_CONTROL_POWER_UP;

        case GUAC_IPMI_POWER_OFF:
            return IPMI_CHASSIS_CONTROL_POWER_DOWN;

        case GUAC_IPMI_POWER_CYCLE:
            return IPMI_CHASSIS_CONTROL_POWER_CYCLE;

        case GUAC_IPMI_POWER_RESET:
            return IPMI_CHASSIS_CONTROL_HARD_RESET;

        case GUAC_IPMI_POWER_SOFT_SHUTDOWN:
            return IPMI_CHASSIS_CONTROL_INITIATE_SOFT_SHUTDOWN;

        case GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT:
            return IPMI_CHASSIS_CONTROL_PULSE_DIAGNOSTIC_INTERRUPT;

        default:
            return -1;

    }

}

/**
 * Maps a guac_ipmi_boot_device to the corresponding libfreeipmi
 * IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_DEVICE_FORCE_* constant.
 *
 * @param device
 *     The boot device to map.
 *
 * @return
 *     The equivalent boot device constant, or -1 if the given device is
 *     GUAC_IPMI_BOOT_NONE or is not recognized.
 */
static int guac_ipmi_map_boot_device(guac_ipmi_boot_device device) {

    switch (device) {

        case GUAC_IPMI_BOOT_NONE:
            return IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_DEVICE_NO_OVERRIDE;

        case GUAC_IPMI_BOOT_PXE:
            return IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_DEVICE_FORCE_PXE;

        case GUAC_IPMI_BOOT_DISK:
            return IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_DEVICE_FORCE_HARD_DRIVE;

        case GUAC_IPMI_BOOT_CDROM:
            return IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_DEVICE_FORCE_CD_DVD;

        case GUAC_IPMI_BOOT_BIOS:
            return IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_DEVICE_FORCE_BIOS_SETUP;

        default:
            return -1;

    }

}

/**
 * Opens a short-lived IPMI 2.0 out-of-band session against the BMC described
 * by the given chassis configuration. The returned context must be closed with
 * ipmi_ctx_close() and freed with ipmi_ctx_destroy() when no longer needed.
 *
 * @param config
 *     The chassis configuration describing the BMC to connect to.
 *
 * @return
 *     A connected ipmi_ctx_t on success, or NULL on failure (with an error
 *     logged through the configuration's log handler).
 */
static ipmi_ctx_t guac_ipmi_chassis_connect(
        const guac_ipmi_chassis_config* config) {

    /* Refuse to open a session at an unrecognized privilege level rather than
     * guessing one */
    int privilege_level =
        guac_ipmi_map_privilege_level(config->privilege_level);
    if (privilege_level < 0) {
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR, "Invalid privilege "
                "level (%i) for chassis command.",
                (int) config->privilege_level);
        return NULL;
    }

    /* The encryption policy is enforced when the connection arguments are
     * parsed; refuse here as well so that no chassis session can ever be
     * opened in violation of it */
    if (config->encryption_policy == GUAC_IPMI_ENCRYPTION_REQUIRED
            && !guac_ipmi_cipher_provides_confidentiality(
                config->cipher_suite)) {
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR, "Cipher suite %i does "
                "not provide confidentiality, but the encryption policy "
                "requires it; refusing chassis command.", config->cipher_suite);
        return NULL;
    }

    /* ipmi_ctx_create() fails only if memory for the context cannot be
     * allocated, in which case errno describes the failure (no context exists
     * from which ipmi_ctx_errormsg() could report anything further) */
    ipmi_ctx_t ctx = ipmi_ctx_create();
    if (ctx == NULL) {
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR, "Unable to allocate IPMI "
                "context for chassis command: %s", strerror(errno));
        return NULL;
    }

    /* The BMC key (K_g) is optional; its length is stored separately as it may
     * legitimately contain null bytes. */
    const unsigned char* k_g = (const unsigned char*) config->k_g;
    unsigned int k_g_len = config->k_g_length;

    /* Open an IPMI 2.0 (RMCP+) out-of-band session using the configured
     * (always positive) chassis session and retransmission timeouts */
    if (ipmi_ctx_open_outofband_2_0(ctx,
                config->address,
                config->username,
                config->password,
                k_g, k_g_len,
                (uint8_t) privilege_level,
                (uint8_t) config->cipher_suite,
                (unsigned int) config->chassis_timeout,
                (unsigned int) config->chassis_retransmission_timeout,
                config->chassis_workaround_flags,
                0 /* flags */) < 0) {
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                "Unable to open IPMI session for chassis command: %s",
                ipmi_ctx_errormsg(ctx));
        ipmi_ctx_destroy(ctx);
        return NULL;
    }

    return ctx;

}

/**
 * Closes and destroys the given IPMI context.
 *
 * @param ctx
 *     The context to close and destroy.
 */
static void guac_ipmi_chassis_disconnect(ipmi_ctx_t ctx) {
    ipmi_ctx_close(ctx);
    ipmi_ctx_destroy(ctx);
}

int guac_ipmi_chassis_power(const guac_ipmi_chassis_config* config,
        guac_ipmi_power_action action) {

    /* A request for no action always succeeds */
    if (action == GUAC_IPMI_POWER_NONE)
        return 0;

    /* Reject anything unrecognized before a session is even opened */
    int command = guac_ipmi_map_power_action(action);
    if (command < 0) {
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR, "Refusing to perform "
                "invalid chassis power action (%i).", (int) action);
        return 1;
    }

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(config);
    if (ctx == NULL)
        return 1;

    int result = 1;
    fiid_obj_t obj_cmd_rs = fiid_obj_create(tmpl_cmd_chassis_control_rs);
    if (obj_cmd_rs != NULL) {

        if (ipmi_cmd_chassis_control(ctx,
                    (uint8_t) command, obj_cmd_rs) < 0)
            guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                    "Chassis control command failed: %s",
                    ipmi_ctx_errormsg(ctx));
        else
            result = 0;

        fiid_obj_destroy(obj_cmd_rs);
    }

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}

int guac_ipmi_chassis_set_boot_device(const guac_ipmi_chassis_config* config,
        guac_ipmi_boot_device device, bool persistent) {

    /* Reject anything unrecognized before a session is even opened */
    int boot_device = guac_ipmi_map_boot_device(device);
    if (boot_device < 0) {
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR, "Refusing to apply "
                "invalid boot device override (%i).", (int) device);
        return 1;
    }

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(config);
    if (ctx == NULL)
        return 1;

    int result = 1;
    fiid_obj_t obj_cmd_rs =
        fiid_obj_create(tmpl_cmd_set_system_boot_options_rs);
    if (obj_cmd_rs != NULL) {

        /* Issue a boot flags override. All boot-flag fields other than the
         * boot device, persistence, and "valid" markers are left at their
         * default/disabled (0) values. Writing the whole parameter avoids
         * the read-modify-write of "ipmi-chassis --set-boot-flags", which
         * some BMCs reject. For no override with persistence off, this is
         * the same five bytes "ipmitool chassis bootdev none" sends (valid,
         * legacy, next boot, device "no override"). With persistence on, it
         * is valid-persistently with device "no override", which clears the
         * override as well. */
        if (ipmi_cmd_set_system_boot_options_boot_flags(ctx,
                    IPMI_SYSTEM_BOOT_OPTIONS_PARAMETER_VALID_UNLOCKED,
                    IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_BOOT_TYPE_PC_COMPATIBLE,
                    persistent
                        ? IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_VALID_PERSISTENTLY
                        : IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_VALID_FOR_NEXT_BOOT,
                    IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_VALID,
                    0 /* lock out reset button */,
                    0 /* screen blank */,
                    (uint8_t) boot_device,
                    0 /* lock keyboard */,
                    0 /* CMOS clear */,
                    IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_CONSOLE_REDIRECTION_DEFAULT,
                    0 /* lock out sleep button */,
                    0 /* user password bypass */,
                    0 /* force progress event traps */,
                    IPMI_SYSTEM_BOOT_OPTION_BOOT_FLAG_FIRMWARE_BIOS_VERBOSITY_DEFAULT,
                    0 /* lock out via power button */,
                    0 /* BIOS mux control override (recommended setting) */,
                    0 /* BIOS shared mode override (recommended setting) */,
                    0 /* device instance selector */,
                    obj_cmd_rs) < 0)
            guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                    "Set system boot options command failed: %s",
                    ipmi_ctx_errormsg(ctx));
        else
            result = 0;

        fiid_obj_destroy(obj_cmd_rs);
    }

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}

guac_ipmi_power_state guac_ipmi_chassis_status(
        const guac_ipmi_chassis_config* config, char* buffer, int size) {

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(config);
    if (ctx == NULL)
        return GUAC_IPMI_POWER_STATE_UNKNOWN;

    guac_ipmi_power_state power = GUAC_IPMI_POWER_STATE_UNKNOWN;
    fiid_obj_t obj_cmd_rs = fiid_obj_create(tmpl_cmd_get_chassis_status_rs);
    if (obj_cmd_rs != NULL) {

        if (ipmi_cmd_get_chassis_status(ctx, obj_cmd_rs) < 0)
            guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                    "Get chassis status command failed: %s",
                    ipmi_ctx_errormsg(ctx));

        else {

            uint64_t power_is_on = 0;
            uint64_t power_fault = 0;
            uint64_t power_overload = 0;

            /* The power state field is mandatory; treat its absence as a
             * failure rather than silently reporting a fabricated "OFF". The
             * fault/overload fields are informational and tolerated if
             * unreadable. */
            if (fiid_obj_get(obj_cmd_rs, "current_power_state.power_is_on",
                        &power_is_on) < 0) {
                guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                        "Chassis status response missing power state.");
            }
            else {

                fiid_obj_get(obj_cmd_rs, "current_power_state.power_fault",
                        &power_fault);
                fiid_obj_get(obj_cmd_rs, "current_power_state.power_overload",
                        &power_overload);

                snprintf(buffer, size, "Power: %s%s%s",
                        power_is_on ? "ON" : "OFF",
                        power_fault ? " (fault)" : "",
                        power_overload ? " (overload)" : "");

                power = power_is_on
                        ? GUAC_IPMI_POWER_STATE_ON
                        : GUAC_IPMI_POWER_STATE_OFF;
            }
        }

        fiid_obj_destroy(obj_cmd_rs);
    }

    guac_ipmi_chassis_disconnect(ctx);
    return power;

}

int guac_ipmi_chassis_identify(const guac_ipmi_chassis_config* config,
        int interval) {

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(config);
    if (ctx == NULL)
        return 1;

    int result = 1;
    fiid_obj_t obj_cmd_rs = fiid_obj_create(tmpl_cmd_chassis_identify_rs);
    if (obj_cmd_rs != NULL) {

        uint8_t interval_value = (uint8_t) interval;
        uint8_t force_value = IPMI_CHASSIS_FORCE_IDENTIFY_OFF;

        if (ipmi_cmd_chassis_identify(ctx, &interval_value,
                    &force_value, obj_cmd_rs) < 0)
            guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                    "Chassis identify command failed: %s",
                    ipmi_ctx_errormsg(ctx));
        else
            result = 0;

        fiid_obj_destroy(obj_cmd_rs);
    }

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}

/**
 * libfreeipmi SEL parse callback. Formats the current SEL record into the ring
 * of lines maintained by the given guac_ipmi_sel_state.
 *
 * @param sel_ctx
 *     The SEL parse context, positioned at the record to format.
 *
 * @param data
 *     A pointer to the guac_ipmi_sel_state accumulating formatted entries.
 *
 * @return
 *     Zero to continue parsing, or -1 to stop parsing because the cancel check
 *     reported that the walk should stop.
 */
static int guac_ipmi_sel_callback(ipmi_sel_ctx_t sel_ctx, void* data) {

    guac_ipmi_sel_state* state = (guac_ipmi_sel_state*) data;

    /* A negative return stops ipmi_sel_parse(), which then fails with
     * IPMI_SEL_ERR_CALLBACK_ERROR */
    if (state->cancelled != NULL && state->cancelled(state->cancel_data)) {
        state->was_cancelled = true;
        return -1;
    }

    /* Format "<id>  <date> <time>  <sensor>  <event>" using the current record.
     * A NULL record with zero length refers to the record the callback is
     * positioned on. */
    char line[GUAC_IPMI_SEL_LINE_LENGTH];
    if (ipmi_sel_parse_read_record_string(sel_ctx, "%i  %d %t  %s  %e",
                NULL, 0, line, sizeof(line),
                IPMI_SEL_STRING_FLAGS_DEFAULT) < 0)
        snprintf(line, sizeof(line), "(unreadable record)");

    /* Grow the ring until it can hold every retained entry */
    int index = state->total % state->max_entries;
    if (index >= state->capacity) {
        int capacity = state->capacity * 2;
        if (capacity > state->max_entries)
            capacity = state->max_entries;
        state->lines = guac_mem_realloc_or_die(state->lines,
                sizeof(char*), capacity);
        memset(state->lines + state->capacity, 0,
                sizeof(char*) * (capacity - state->capacity));
        state->capacity = capacity;
    }

    guac_mem_free(state->lines[index]);
    state->lines[index] = guac_strdup(line);

    state->total++;
    return 0;

}

int guac_ipmi_chassis_sel(const guac_ipmi_chassis_config* config,
        int max_entries, char** text, int* length, int* entries,
        guac_ipmi_chassis_cancel_check* cancelled, void* cancel_data) {

    *text = NULL;
    *length = 0;
    *entries = 0;

    if (max_entries < 1)
        max_entries = 1;

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(config);
    if (ctx == NULL)
        return 1;

    int result = 1;

    guac_ipmi_sel_state state = {
        .capacity = max_entries < GUAC_IPMI_SEL_INITIAL_CAPACITY
                ? max_entries : GUAC_IPMI_SEL_INITIAL_CAPACITY,
        .max_entries = max_entries,
        .total = 0,
        .cancelled = cancelled,
        .cancel_data = cancel_data,
        .was_cancelled = false
    };
    state.lines = guac_mem_zalloc(sizeof(char*), state.capacity);

    /* A NULL SDR context yields slightly less descriptive sensor names but
     * avoids the cost and complexity of caching the SDR repository. */
    ipmi_sel_ctx_t sel_ctx = ipmi_sel_ctx_create(ctx, NULL);
    if (sel_ctx != NULL) {

        if (ipmi_sel_parse(sel_ctx, IPMI_SEL_RECORD_ID_FIRST,
                    IPMI_SEL_RECORD_ID_LAST, guac_ipmi_sel_callback,
                    &state) >= 0) {

            /* Join the most recent entries, oldest first, one per line */
            int shown = state.total < max_entries ? state.total : max_entries;
            int start = state.total - shown;

            size_t size = 1;
            for (int i = start; i < state.total; i++)
                size += strlen(state.lines[i % max_entries]) + 1;

            char* buffer = guac_mem_alloc(size);
            size_t offset = 0;
            for (int i = start; i < state.total; i++) {
                const char* line = state.lines[i % max_entries];
                size_t line_length = strlen(line);
                memcpy(buffer + offset, line, line_length);
                offset += line_length;
                buffer[offset++] = '\n';
            }
            buffer[offset] = '\0';

            *text = buffer;
            *length = (int) offset;
            *entries = shown;
            result = 0;
        }

        else if (state.was_cancelled)
            result = GUAC_IPMI_CHASSIS_CANCELLED;

        else
            guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                    "Unable to read System Event Log: %s",
                    ipmi_sel_ctx_errormsg(sel_ctx));

        ipmi_sel_ctx_destroy(sel_ctx);
    }

    else
        guac_ipmi_chassis_log(config, GUAC_LOG_ERROR,
                "Unable to create System Event Log context.");

    for (int i = 0; i < state.capacity; i++)
        guac_mem_free(state.lines[i]);
    guac_mem_free(state.lines);

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}
