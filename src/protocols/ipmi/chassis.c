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
#include "ipmi.h"
#include "settings.h"

#include <guacamole/client.h>

#include <freeipmi/freeipmi.h>

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/**
 * The maximum number of System Event Log entries retained by the viewer (the
 * most recent entries).
 */
#define GUAC_IPMI_SEL_MAX_ENTRIES 20

/**
 * The maximum length, in bytes, of a single formatted SEL entry line.
 */
#define GUAC_IPMI_SEL_LINE_LENGTH 160

/**
 * State accumulated while parsing the System Event Log. Formatted entries are
 * stored in a ring buffer such that, after parsing, the buffer holds the most
 * recent GUAC_IPMI_SEL_MAX_ENTRIES entries.
 */
typedef struct guac_ipmi_sel_state {

    /**
     * Ring buffer of formatted SEL entry lines.
     */
    char lines[GUAC_IPMI_SEL_MAX_ENTRIES][GUAC_IPMI_SEL_LINE_LENGTH];

    /**
     * The total number of SEL records parsed so far.
     */
    int total;

} guac_ipmi_sel_state;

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
 * by the given client's settings. The returned context must be closed with
 * ipmi_ctx_close() and freed with ipmi_ctx_destroy() when no longer needed.
 *
 * @param client
 *     The guac_client whose settings describe the BMC to connect to.
 *
 * @return
 *     A connected ipmi_ctx_t on success, or NULL on failure (with an error
 *     logged on behalf of the client).
 */
static ipmi_ctx_t guac_ipmi_chassis_connect(guac_client* client) {

    guac_ipmi_client* ipmi_client = (guac_ipmi_client*) client->data;
    guac_ipmi_settings* settings = ipmi_client->settings;

    /* Refuse to open a session at an unrecognized privilege level rather than
     * guessing one */
    int privilege_level =
        guac_ipmi_map_privilege_level(settings->privilege_level);
    if (privilege_level < 0) {
        guac_client_log(client, GUAC_LOG_ERROR, "Invalid privilege level (%i) "
                "for chassis command.", (int) settings->privilege_level);
        return NULL;
    }

    /* The encryption policy is enforced when the connection arguments are
     * parsed; refuse here as well so that no chassis session can ever be
     * opened in violation of it */
    if (settings->encryption_policy == GUAC_IPMI_ENCRYPTION_REQUIRED
            && !guac_ipmi_cipher_provides_confidentiality(
                settings->cipher_suite)) {
        guac_client_log(client, GUAC_LOG_ERROR, "Cipher suite %i does not "
                "provide confidentiality, but the encryption policy requires "
                "it; refusing chassis command.", settings->cipher_suite);
        return NULL;
    }

    /* ipmi_ctx_create() fails only if memory for the context cannot be
     * allocated, in which case errno describes the failure (no context exists
     * from which ipmi_ctx_errormsg() could report anything further) */
    ipmi_ctx_t ctx = ipmi_ctx_create();
    if (ctx == NULL) {
        guac_client_log(client, GUAC_LOG_ERROR, "Unable to allocate IPMI "
                "context for chassis command: %s", strerror(errno));
        return NULL;
    }

    /* The BMC key (K_g) is optional; its length is stored separately as it may
     * legitimately contain null bytes. */
    const unsigned char* k_g = (const unsigned char*) settings->k_g;
    unsigned int k_g_len = settings->k_g_length;

    /* Open an IPMI 2.0 (RMCP+) out-of-band session using the configured
     * (always positive) chassis session and retransmission timeouts */
    if (ipmi_ctx_open_outofband_2_0(ctx,
                settings->hostname,
                settings->username,
                settings->password,
                k_g, k_g_len,
                (uint8_t) privilege_level,
                (uint8_t) settings->cipher_suite,
                (unsigned int) settings->chassis_timeout,
                (unsigned int) settings->chassis_retransmission_timeout,
                settings->chassis_workaround_flags,
                0 /* flags */) < 0) {
        guac_client_log(client, GUAC_LOG_ERROR,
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

int guac_ipmi_chassis_power(guac_client* client,
        guac_ipmi_power_action action) {

    /* A request for no action always succeeds */
    if (action == GUAC_IPMI_POWER_NONE)
        return 0;

    /* Reject anything unrecognized before a session is even opened */
    int command = guac_ipmi_map_power_action(action);
    if (command < 0) {
        guac_client_log(client, GUAC_LOG_ERROR, "Refusing to perform invalid "
                "chassis power action (%i).", (int) action);
        return 1;
    }

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(client);
    if (ctx == NULL)
        return 1;

    int result = 1;
    fiid_obj_t obj_cmd_rs = fiid_obj_create(tmpl_cmd_chassis_control_rs);
    if (obj_cmd_rs != NULL) {

        if (ipmi_cmd_chassis_control(ctx,
                    (uint8_t) command, obj_cmd_rs) < 0)
            guac_client_log(client, GUAC_LOG_ERROR,
                    "Chassis control command failed: %s",
                    ipmi_ctx_errormsg(ctx));
        else
            result = 0;

        fiid_obj_destroy(obj_cmd_rs);
    }

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}

int guac_ipmi_chassis_set_boot_device(guac_client* client,
        guac_ipmi_boot_device device, bool persistent) {

    /* A request for no override always succeeds */
    if (device == GUAC_IPMI_BOOT_NONE)
        return 0;

    /* Reject anything unrecognized before a session is even opened */
    int boot_device = guac_ipmi_map_boot_device(device);
    if (boot_device < 0) {
        guac_client_log(client, GUAC_LOG_ERROR, "Refusing to apply invalid "
                "boot device override (%i).", (int) device);
        return 1;
    }

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(client);
    if (ctx == NULL)
        return 1;

    int result = 1;
    fiid_obj_t obj_cmd_rs =
        fiid_obj_create(tmpl_cmd_set_system_boot_options_rs);
    if (obj_cmd_rs != NULL) {

        /* Issue a boot flags override. All boot-flag fields other than the
         * boot device, persistence, and "valid" markers are left at their
         * default/disabled (0) values. */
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
            guac_client_log(client, GUAC_LOG_ERROR,
                    "Set system boot options command failed: %s",
                    ipmi_ctx_errormsg(ctx));
        else
            result = 0;

        fiid_obj_destroy(obj_cmd_rs);
    }

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}

guac_ipmi_power_state guac_ipmi_chassis_status(guac_client* client,
        char* buffer, int size) {

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(client);
    if (ctx == NULL)
        return GUAC_IPMI_POWER_STATE_UNKNOWN;

    guac_ipmi_power_state power = GUAC_IPMI_POWER_STATE_UNKNOWN;
    fiid_obj_t obj_cmd_rs = fiid_obj_create(tmpl_cmd_get_chassis_status_rs);
    if (obj_cmd_rs != NULL) {

        if (ipmi_cmd_get_chassis_status(ctx, obj_cmd_rs) < 0)
            guac_client_log(client, GUAC_LOG_ERROR,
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
                guac_client_log(client, GUAC_LOG_ERROR,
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

int guac_ipmi_chassis_identify(guac_client* client, int interval) {

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(client);
    if (ctx == NULL)
        return 1;

    int result = 1;
    fiid_obj_t obj_cmd_rs = fiid_obj_create(tmpl_cmd_chassis_identify_rs);
    if (obj_cmd_rs != NULL) {

        uint8_t interval_value = (uint8_t) interval;
        uint8_t force_value = IPMI_CHASSIS_FORCE_IDENTIFY_OFF;

        if (ipmi_cmd_chassis_identify(ctx, &interval_value,
                    &force_value, obj_cmd_rs) < 0)
            guac_client_log(client, GUAC_LOG_ERROR,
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
 * buffer maintained by the given guac_ipmi_sel_state.
 *
 * @param sel_ctx
 *     The SEL parse context, positioned at the record to format.
 *
 * @param data
 *     A pointer to the guac_ipmi_sel_state accumulating formatted entries.
 *
 * @return
 *     Zero to continue parsing.
 */
static int guac_ipmi_sel_callback(ipmi_sel_ctx_t sel_ctx, void* data) {

    guac_ipmi_sel_state* state = (guac_ipmi_sel_state*) data;
    char* slot = state->lines[state->total % GUAC_IPMI_SEL_MAX_ENTRIES];

    /* Format "<id>  <date> <time>  <sensor>  <event>" using the current record.
     * A NULL record with zero length refers to the record the callback is
     * positioned on. */
    if (ipmi_sel_parse_read_record_string(sel_ctx, "%i  %d %t  %s  %e",
                NULL, 0, slot, GUAC_IPMI_SEL_LINE_LENGTH,
                IPMI_SEL_STRING_FLAGS_DEFAULT) < 0)
        slot[0] = '\0';

    state->total++;
    return 0;

}

int guac_ipmi_chassis_sel(guac_client* client, char* buffer, int size) {

    ipmi_ctx_t ctx = guac_ipmi_chassis_connect(client);
    if (ctx == NULL)
        return 1;

    int result = 1;

    /* A NULL SDR context yields slightly less descriptive sensor names but
     * avoids the cost and complexity of caching the SDR repository. */
    ipmi_sel_ctx_t sel_ctx = ipmi_sel_ctx_create(ctx, NULL);
    if (sel_ctx != NULL) {

        guac_ipmi_sel_state state;
        state.total = 0;

        if (ipmi_sel_parse(sel_ctx, IPMI_SEL_RECORD_ID_FIRST,
                    IPMI_SEL_RECORD_ID_LAST, guac_ipmi_sel_callback,
                    &state) >= 0) {

            int offset = 0;

            if (state.total == 0)
                snprintf(buffer, size, "System Event Log is empty.\r\n");

            else {

                /* Emit only the most recent entries retained in the ring */
                int shown = state.total < GUAC_IPMI_SEL_MAX_ENTRIES
                        ? state.total : GUAC_IPMI_SEL_MAX_ENTRIES;
                int start = state.total - shown;

                offset += snprintf(buffer + offset, size - offset,
                        "Last %i of %i System Event Log entries:\r\n",
                        shown, state.total);

                for (int i = start; i < state.total && offset < size - 1; i++)
                    offset += snprintf(buffer + offset, size - offset, "%s\r\n",
                            state.lines[i % GUAC_IPMI_SEL_MAX_ENTRIES]);

            }

            result = 0;
        }

        else
            guac_client_log(client, GUAC_LOG_ERROR,
                    "Unable to read System Event Log: %s",
                    ipmi_sel_ctx_errormsg(sel_ctx));

        ipmi_sel_ctx_destroy(sel_ctx);
    }

    else
        guac_client_log(client, GUAC_LOG_ERROR,
                "Unable to create System Event Log context.");

    guac_ipmi_chassis_disconnect(ctx);
    return result;

}
