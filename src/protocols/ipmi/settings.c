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
#include "settings.h"
#include "settings-parse.h"
#include "terminal/terminal.h"

#include <guacamole/mem.h>
#include <guacamole/string.h>
#include <guacamole/user.h>

#include <freeipmi/freeipmi.h>
#include <ipmiconsole.h>

#include <sys/types.h>
#include <ctype.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/**
 * A single FreeIPMI workaround flag, mapping a user-facing token to the
 * corresponding libipmiconsole (SOL) and libfreeipmi (chassis) flag bits. A
 * chassis bit of 0 indicates the flag has no equivalent in the chassis
 * (out-of-band 2.0) namespace and applies to the SOL session only.
 */
typedef struct guac_ipmi_workaround_token {

    /**
     * The user-facing token name identifying this workaround flag.
     */
    const char* name;

    /**
     * The corresponding libipmiconsole (SOL) flag bit
     * (IPMICONSOLE_WORKAROUND_*).
     */
    unsigned int sol_flag;

    /**
     * The corresponding libfreeipmi (chassis) flag bit
     * (IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_*), or 0 if the flag has no chassis
     * equivalent.
     */
    unsigned int chassis_flag;

} guac_ipmi_workaround_token;

static const guac_ipmi_workaround_token GUAC_IPMI_WORKAROUND_TOKENS[] = {
    { "authcap",              IPMICONSOLE_WORKAROUND_AUTHENTICATION_CAPABILITIES,     IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_AUTHENTICATION_CAPABILITIES },
    { "intel20",              IPMICONSOLE_WORKAROUND_INTEL_2_0_SESSION,               IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_INTEL_2_0_SESSION },
    { "supermicro20",         IPMICONSOLE_WORKAROUND_SUPERMICRO_2_0_SESSION,          IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_SUPERMICRO_2_0_SESSION },
    { "sun20",                IPMICONSOLE_WORKAROUND_SUN_2_0_SESSION,                 IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_SUN_2_0_SESSION },
    { "opensesspriv",         IPMICONSOLE_WORKAROUND_OPEN_SESSION_PRIVILEGE,          IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_OPEN_SESSION_PRIVILEGE },
    { "integritycheckvalue",  IPMICONSOLE_WORKAROUND_NON_EMPTY_INTEGRITY_CHECK_VALUE, IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_NON_EMPTY_INTEGRITY_CHECK_VALUE },
    { "nochecksumcheck",      IPMICONSOLE_WORKAROUND_NO_CHECKSUM_CHECK,               IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_NO_CHECKSUM_CHECK },
    { "serialalertsdeferred", IPMICONSOLE_WORKAROUND_SERIAL_ALERTS_DEFERRED,          0 },
    { "solpacketseq",         IPMICONSOLE_WORKAROUND_INCREMENT_SOL_PACKET_SEQUENCE,   0 },
    { "solpayloadsize",       IPMICONSOLE_WORKAROUND_IGNORE_SOL_PAYLOAD_SIZE,         0 },
    { "solport",              IPMICONSOLE_WORKAROUND_IGNORE_SOL_PORT,                 0 },
    { "solstatus",            IPMICONSOLE_WORKAROUND_SKIP_SOL_ACTIVATION_STATUS,      0 },
    { "channelpayload",       IPMICONSOLE_WORKAROUND_SKIP_CHANNEL_PAYLOAD_SUPPORT,    0 }
};

/**
 * A vendor preset expanding to a set of individual workaround tokens known to
 * be commonly required for that vendor's BMCs.
 */
typedef struct guac_ipmi_workaround_preset {

    /**
     * The user-facing vendor preset name.
     */
    const char* name;

    /**
     * The comma-separated list of individual workaround tokens this preset
     * expands to.
     */
    const char* tokens;

} guac_ipmi_workaround_preset;

static const guac_ipmi_workaround_preset GUAC_IPMI_WORKAROUND_PRESETS[] = {
    { "none",       "" },
    { "supermicro", "supermicro20,opensesspriv,integritycheckvalue,solpayloadsize,solport,solstatus" },
    { "intel",      "intel20,opensesspriv,integritycheckvalue" },
    { "sun",        "sun20,authcap,opensesspriv,solpayloadsize" },
    { "dell",       "opensesspriv,solpayloadsize" },

    /* Modern HPE iLO and Lenovo XCC generations generally require no
     * workarounds; these presets are provided for discoverability and may be
     * combined with explicit tokens for older firmware. */
    { "hpe",        "" },
    { "lenovo",     "" }
};

/* Client plugin arguments */
const char* GUAC_IPMI_CLIENT_ARGS[] = {
    "hostname",
    "timeout",
    "username",
    "password",
    "allow-anonymous",
    "k-g",
    "privilege-level",
    "cipher-suite",
    "encryption-policy",
    "workaround-flags",
    "sol-payload-instance",
    "power-on-connect",
    "boot-device",
    GUAC_IPMI_ARGV_FONT_NAME,
    GUAC_IPMI_ARGV_FONT_SIZE,
    GUAC_IPMI_ARGV_COLOR_SCHEME,
    "typescript-path",
    "typescript-name",
    "create-typescript-path",
    "typescript-write-existing",
    "recording-path",
    "recording-name",
    "recording-exclude-output",
    "recording-exclude-mouse",
    "recording-include-keys",
    "recording-include-clipboard",
    "create-recording-path",
    "recording-write-existing",
    "read-only",
    "backspace",
    "terminal-type",
    "scrollback",
    "disable-copy",
    "disable-paste",
    "boot-device-persistent",
    "keepalive-interval",
    "chassis-timeout",
    "chassis-retransmission-timeout",
    "sel-max-entries",
    "identify-interval",
    "status-interval",
    "disable-power-control",
    NULL
};

enum IPMI_ARGS_IDX {

    /**
     * The hostname or IP address of the BMC to connect to. Required.
     */
    IDX_HOSTNAME,

    /**
     * The IPMI session timeout, in seconds. Optional.
     */
    IDX_TIMEOUT,

    /**
     * The username to authenticate with. Optional.
     */
    IDX_USERNAME,

    /**
     * The password to authenticate with. Optional.
     */
    IDX_PASSWORD,

    /**
     * "true" if a blank username and/or password (the IPMI null user and/or
     * an empty password) may be used to authenticate, "false" or blank if
     * blank credentials must be prompted for or the connection refused.
     */
    IDX_ALLOW_ANONYMOUS,

    /**
     * The BMC key (K_g) for two-key authentication. Optional.
     */
    IDX_K_G,

    /**
     * The privilege level to authenticate with ("user", "operator", or
     * "admin"). Optional; defaults to "operator". An unrecognized value is
     * rejected.
     */
    IDX_PRIVILEGE_LEVEL,

    /**
     * The RMCP+ cipher suite ID. Optional; defaults to 3.
     */
    IDX_CIPHER_SUITE,

    /**
     * The encryption policy governing whether a non-confidential cipher suite
     * is permitted ("required", "preferred", or "none"). Optional; defaults to
     * "required".
     */
    IDX_ENCRYPTION_POLICY,

    /**
     * A comma-separated list of FreeIPMI workaround flags and/or vendor preset
     * names to apply to the SOL and chassis sessions. Optional; defaults to
     * none.
     */
    IDX_WORKAROUND_FLAGS,

    /**
     * The SOL payload instance (1-15). Optional; defaults to 1.
     */
    IDX_SOL_PAYLOAD_INSTANCE,

    /**
     * The chassis power action to perform once connected, prior to attaching
     * the console ("none", "on", "reset", or "cycle"). Optional; defaults to
     * "none".
     */
    IDX_POWER_ON_CONNECT,

    /**
     * The boot device override to apply for the next boot ("none", "pxe",
     * "disk", "cdrom", or "bios"). Optional; defaults to "none".
     */
    IDX_BOOT_DEVICE,

    /**
     * The name of the font to use within the terminal.
     */
    IDX_FONT_NAME,

    /**
     * The size of the font to use within the terminal, in points.
     */
    IDX_FONT_SIZE,

    /**
     * The color scheme to use, as accepted by the terminal emulator.
     */
    IDX_COLOR_SCHEME,

    /**
     * The full absolute path to the directory in which typescripts should be
     * written.
     */
    IDX_TYPESCRIPT_PATH,

    /**
     * The name that should be given to typescripts which are written in the
     * given path.
     */
    IDX_TYPESCRIPT_NAME,

    /**
     * Whether the specified typescript path should automatically be created if
     * it does not yet exist.
     */
    IDX_CREATE_TYPESCRIPT_PATH,

    /**
     * Whether existing files should be appended to when creating a new
     * typescript.
     */
    IDX_TYPESCRIPT_WRITE_EXISTING,

    /**
     * The full absolute path to the directory in which screen recordings
     * should be written.
     */
    IDX_RECORDING_PATH,

    /**
     * The name that should be given to screen recordings which are written in
     * the given path.
     */
    IDX_RECORDING_NAME,

    /**
     * Whether broadcast output should NOT be included in the session
     * recording.
     */
    IDX_RECORDING_EXCLUDE_OUTPUT,

    /**
     * Whether mouse state should NOT be included in the session recording.
     */
    IDX_RECORDING_EXCLUDE_MOUSE,

    /**
     * Whether keys pressed and released should be included in the session
     * recording.
     */
    IDX_RECORDING_INCLUDE_KEYS,

    /**
     * Whether clipboard data should be included in the session recording.
     * Clipboard data is NOT included by default within the recording,
     * as doing so has privacy and security implications. Including clipboard data
     * may be necessary in certain auditing contexts, but should only be done
     * with caution. Clipboard data can easily contain sensitive information, such
     * as passwords, credit card numbers, etc.
     */
    IDX_RECORDING_INCLUDE_CLIPBOARD,

    /**
     * Whether the specified screen recording path should automatically be
     * created if it does not yet exist.
     */
    IDX_CREATE_RECORDING_PATH,

    /**
     * Whether existing files should be appended to when creating a new
     * recording.
     */
    IDX_RECORDING_WRITE_EXISTING,

    /**
     * "true" if this connection should be read-only, "false" or blank
     * otherwise.
     */
    IDX_READ_ONLY,

    /**
     * ASCII code, as an integer, to use for the backspace key.
     */
    IDX_BACKSPACE,

    /**
     * The terminal emulator type that is exposed to the remote system.
     */
    IDX_TERMINAL_TYPE,

    /**
     * The maximum size of the scrollback buffer in rows.
     */
    IDX_SCROLLBACK,

    /**
     * Whether outbound clipboard access should be blocked.
     */
    IDX_DISABLE_COPY,

    /**
     * Whether inbound clipboard access should be blocked.
     */
    IDX_DISABLE_PASTE,

    /**
     * Whether a configured boot device override should persist across
     * subsequent boots rather than applying only to the next boot. Optional;
     * defaults to false (next boot only).
     */
    IDX_BOOT_DEVICE_PERSISTENT,

    /**
     * The interval, in seconds, at which SOL keepalive packets are sent. Zero
     * uses the libipmiconsole default. Optional.
     */
    IDX_KEEPALIVE_INTERVAL,

    /**
     * The IPMI session timeout, in milliseconds, for the short-lived sessions
     * used to issue chassis commands. Optional; defaults to
     * GUAC_IPMI_DEFAULT_CHASSIS_TIMEOUT.
     */
    IDX_CHASSIS_TIMEOUT,

    /**
     * The IPMI packet retransmission timeout, in milliseconds, for chassis
     * command sessions. Must be less than the chassis session timeout.
     * Optional; defaults to GUAC_IPMI_DEFAULT_CHASSIS_RETRANSMISSION_TIMEOUT.
     */
    IDX_CHASSIS_RETRANSMISSION_TIMEOUT,

    /**
     * The maximum number of System Event Log entries sent by "read-sel"
     * (1-65535). Optional; defaults to GUAC_IPMI_DEFAULT_SEL_MAX_ENTRIES.
     */
    IDX_SEL_MAX_ENTRIES,

    /**
     * The interval, in seconds, the chassis identify LED is turned on for by
     * the "identify" action (0-255, where 0 turns it off). Optional; defaults
     * to GUAC_IPMI_DEFAULT_IDENTIFY_INTERVAL.
     */
    IDX_IDENTIFY_INTERVAL,

    /**
     * The interval, in seconds, at which the chassis power state is read
     * while idle: 0 to disable, or GUAC_IPMI_MIN_STATUS_INTERVAL to
     * GUAC_IPMI_MAX_STATUS_INTERVAL. Optional; defaults to
     * GUAC_IPMI_DEFAULT_STATUS_INTERVAL.
     */
    IDX_STATUS_INTERVAL,

    /**
     * "true" if this user may not control the chassis (power actions,
     * identify, SEL, status refresh and boot device overrides), "false" or
     * blank otherwise.
     */
    IDX_DISABLE_POWER_CONTROL,

    IPMI_ARGS_COUNT
};

guac_ipmi_privilege_level guac_ipmi_parse_privilege_level(
        const char* value) {

    if (value == NULL || *value == '\0')
        return GUAC_IPMI_PRIVILEGE_INVALID;

    if (strcasecmp(value, "admin") == 0)
        return GUAC_IPMI_PRIVILEGE_ADMIN;

    if (strcasecmp(value, "operator") == 0)
        return GUAC_IPMI_PRIVILEGE_OPERATOR;

    if (strcasecmp(value, "user") == 0)
        return GUAC_IPMI_PRIVILEGE_USER;

    return GUAC_IPMI_PRIVILEGE_INVALID;

}

guac_ipmi_power_action guac_ipmi_parse_power_action(
        const char* value) {

    if (value == NULL || *value == '\0')
        return GUAC_IPMI_POWER_INVALID;

    if (strcasecmp(value, "none") == 0)
        return GUAC_IPMI_POWER_NONE;

    if (strcasecmp(value, "on") == 0)
        return GUAC_IPMI_POWER_ON;

    if (strcasecmp(value, "reset") == 0)
        return GUAC_IPMI_POWER_RESET;

    if (strcasecmp(value, "cycle") == 0)
        return GUAC_IPMI_POWER_CYCLE;

    return GUAC_IPMI_POWER_INVALID;

}

guac_ipmi_boot_device guac_ipmi_parse_boot_device(
        const char* value) {

    if (value == NULL || *value == '\0')
        return GUAC_IPMI_BOOT_INVALID;

    if (strcasecmp(value, "none") == 0)
        return GUAC_IPMI_BOOT_NONE;

    if (strcasecmp(value, "pxe") == 0)
        return GUAC_IPMI_BOOT_PXE;

    if (strcasecmp(value, "disk") == 0)
        return GUAC_IPMI_BOOT_DISK;

    if (strcasecmp(value, "cdrom") == 0)
        return GUAC_IPMI_BOOT_CDROM;

    if (strcasecmp(value, "bios") == 0)
        return GUAC_IPMI_BOOT_BIOS;

    return GUAC_IPMI_BOOT_INVALID;

}

guac_ipmi_encryption_policy guac_ipmi_parse_encryption_policy(
        const char* value) {

    if (value == NULL || *value == '\0')
        return GUAC_IPMI_ENCRYPTION_INVALID;

    if (strcasecmp(value, "required") == 0)
        return GUAC_IPMI_ENCRYPTION_REQUIRED;

    if (strcasecmp(value, "preferred") == 0)
        return GUAC_IPMI_ENCRYPTION_PREFERRED;

    if (strcasecmp(value, "none") == 0)
        return GUAC_IPMI_ENCRYPTION_NONE;

    return GUAC_IPMI_ENCRYPTION_INVALID;

}

int guac_ipmi_cipher_provides_confidentiality(int cipher_suite) {

    /* IPMI 2.0 RMCP+ cipher suites whose confidentiality algorithm is NOT
     * "none" (i.e. the payload is encrypted). Suites 0, 1, 2, 6, 7, 11, 15,
     * and 16 provide no confidentiality and are therefore excluded. */
    switch (cipher_suite) {
        case 3:
        case 4:
        case 5:
        case 8:
        case 9:
        case 10:
        case 12:
        case 13:
        case 14:
        case 17:
        case 18:
        case 19:
            return 1;
        default:
            return 0;
    }

}

bool guac_ipmi_credentials_complete(const guac_ipmi_settings* settings) {

    if (settings->allow_anonymous)
        return true;

    return settings->username != NULL && *settings->username != '\0'
        && settings->password != NULL && *settings->password != '\0';

}

/**
 * Applies a single individual workaround flag token (not a preset) to the
 * given SOL and chassis masks.
 *
 * @param token
 *     The individual workaround flag token to apply.
 *
 * @param sol
 *     A pointer to the SOL (libipmiconsole) mask into which the token's SOL
 *     flag bit is ORed.
 *
 * @param chassis
 *     A pointer to the chassis (libfreeipmi) mask into which the token's
 *     chassis flag bit is ORed.
 *
 * @return
 *     Non-zero if the token was recognized and applied, zero otherwise.
 */
static int guac_ipmi_apply_workaround_token(const char* token,
        unsigned int* sol, unsigned int* chassis) {

    int count = sizeof(GUAC_IPMI_WORKAROUND_TOKENS)
            / sizeof(GUAC_IPMI_WORKAROUND_TOKENS[0]);

    for (int i = 0; i < count; i++) {
        if (strcasecmp(token, GUAC_IPMI_WORKAROUND_TOKENS[i].name) == 0) {
            *sol     |= GUAC_IPMI_WORKAROUND_TOKENS[i].sol_flag;
            *chassis |= GUAC_IPMI_WORKAROUND_TOKENS[i].chassis_flag;
            return 1;
        }
    }

    return 0;

}

void guac_ipmi_parse_workaround_flags(guac_user* user,
        const char* value, unsigned int* sol, unsigned int* chassis) {

    *sol = 0;
    *chassis = 0;

    if (value == NULL || strcmp(value, "") == 0) {
        guac_user_log(user, GUAC_LOG_DEBUG, "No IPMI workaround flags "
                "specified.");
        return;
    }

    int preset_count = sizeof(GUAC_IPMI_WORKAROUND_PRESETS)
            / sizeof(GUAC_IPMI_WORKAROUND_PRESETS[0]);

    /* Tokenize a mutable copy of the value on commas */
    char* copy = guac_strdup(value);
    char* saveptr = NULL;
    char* token = strtok_r(copy, ",", &saveptr);

    while (token != NULL) {

        /* Trim leading whitespace */
        while (*token == ' ' || *token == '\t')
            token++;

        /* Trim trailing whitespace */
        char* end = token + strlen(token);
        while (end > token && (end[-1] == ' ' || end[-1] == '\t'))
            *(--end) = '\0';

        if (*token != '\0') {

            /* Check for a vendor preset first */
            int matched = 0;
            for (int i = 0; i < preset_count; i++) {
                if (strcasecmp(token, GUAC_IPMI_WORKAROUND_PRESETS[i].name) == 0) {

                    /* Expand the preset's individual tokens */
                    char* preset_copy =
                        guac_strdup(GUAC_IPMI_WORKAROUND_PRESETS[i].tokens);
                    char* preset_save = NULL;
                    char* sub = strtok_r(preset_copy, ",", &preset_save);
                    while (sub != NULL) {
                        guac_ipmi_apply_workaround_token(sub, sol, chassis);
                        sub = strtok_r(NULL, ",", &preset_save);
                    }
                    guac_mem_free(preset_copy);

                    matched = 1;
                    break;
                }
            }

            /* Otherwise treat as an individual flag token */
            if (!matched && !guac_ipmi_apply_workaround_token(token, sol, chassis))
                guac_user_log(user, GUAC_LOG_WARNING, "Unrecognized IPMI "
                        "workaround flag \"%s\"; ignoring.", token);

        }

        token = strtok_r(NULL, ",", &saveptr);
    }

    guac_mem_free(copy);

}

int guac_ipmi_parse_k_g(guac_user* user, const char* raw, char** key,
        int* length) {

    *key = NULL;
    *length = 0;

    if (raw == NULL || *raw == '\0') {
        guac_user_log(user, GUAC_LOG_DEBUG, "No K_g key provided.");
        return 0;
    }

    /* Hexadecimal form: "0x..." decodes to arbitrary bytes */
    if (raw[0] == '0' && (raw[1] == 'x' || raw[1] == 'X')) {

        const char* hex = raw + 2;
        size_t hex_len = strlen(hex);

        if (hex_len == 0 || (hex_len % 2) != 0) {
            guac_user_log(user, GUAC_LOG_ERROR, "Hexadecimal K_g key must "
                    "have an even, non-zero number of digits.");
            return 1;
        }

        int bytes = (int) (hex_len / 2);
        if (bytes > GUAC_IPMI_K_G_MAX_LENGTH) {
            guac_user_log(user, GUAC_LOG_ERROR, "K_g key exceeds the IPMI "
                    "maximum of %i bytes.", GUAC_IPMI_K_G_MAX_LENGTH);
            return 1;
        }

        char* buffer = guac_mem_alloc(bytes);
        for (int i = 0; i < bytes; i++) {
            char nibbles[3] = { hex[i * 2], hex[i * 2 + 1], '\0' };
            if (!isxdigit((unsigned char) nibbles[0])
                    || !isxdigit((unsigned char) nibbles[1])) {
                guac_user_log(user, GUAC_LOG_ERROR, "K_g key contains an "
                        "invalid hexadecimal digit.");
                explicit_bzero(buffer, bytes);
                guac_mem_free(buffer);
                return 1;
            }
            buffer[i] = (char) strtol(nibbles, NULL, 16);
        }

        *key = buffer;
        *length = bytes;
        return 0;

    }

    /* Passphrase form: the raw bytes of the string */
    size_t raw_len = strlen(raw);
    if (raw_len > GUAC_IPMI_K_G_MAX_LENGTH) {
        guac_user_log(user, GUAC_LOG_ERROR, "K_g key exceeds the IPMI "
                "maximum of %i bytes.", GUAC_IPMI_K_G_MAX_LENGTH);
        return 1;
    }

    char* buffer = guac_mem_alloc(raw_len);
    memcpy(buffer, raw, raw_len);
    *key = buffer;
    *length = (int) raw_len;
    return 0;

}

guac_ipmi_settings* guac_ipmi_parse_args(guac_user* user,
        int argc, const char** argv) {

    /* Validate arg count */
    if (argc != IPMI_ARGS_COUNT) {
        guac_user_log(user, GUAC_LOG_WARNING, "Incorrect number of connection "
                "parameters provided: expected %i, got %i.",
                IPMI_ARGS_COUNT, argc);
        return NULL;
    }

    guac_ipmi_settings* settings = guac_mem_zalloc(sizeof(guac_ipmi_settings));

    /* Read hostname */
    settings->hostname =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_HOSTNAME, "");

    /* Read IPMI session timeout */
    settings->timeout =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_TIMEOUT, GUAC_IPMI_DEFAULT_TIMEOUT);

    /* Read SOL keepalive interval (0 = libipmiconsole default) */
    settings->keepalive_interval =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_KEEPALIVE_INTERVAL, 0);

    /* Read chassis session timeouts, falling back to the defaults for any
     * non-positive value, and for both if the retransmission timeout is not
     * less than the session timeout (which libfreeipmi rejects) */
    settings->chassis_timeout =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_CHASSIS_TIMEOUT, GUAC_IPMI_DEFAULT_CHASSIS_TIMEOUT);

    if (settings->chassis_timeout <= 0) {
        guac_user_log(user, GUAC_LOG_WARNING, "Chassis timeout must be "
                "positive; using the default of %i ms.",
                GUAC_IPMI_DEFAULT_CHASSIS_TIMEOUT);
        settings->chassis_timeout = GUAC_IPMI_DEFAULT_CHASSIS_TIMEOUT;
    }

    settings->chassis_retransmission_timeout =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_CHASSIS_RETRANSMISSION_TIMEOUT,
                GUAC_IPMI_DEFAULT_CHASSIS_RETRANSMISSION_TIMEOUT);

    if (settings->chassis_retransmission_timeout <= 0) {
        guac_user_log(user, GUAC_LOG_WARNING, "Chassis retransmission timeout "
                "must be positive; using the default of %i ms.",
                GUAC_IPMI_DEFAULT_CHASSIS_RETRANSMISSION_TIMEOUT);
        settings->chassis_retransmission_timeout =
            GUAC_IPMI_DEFAULT_CHASSIS_RETRANSMISSION_TIMEOUT;
    }

    if (settings->chassis_retransmission_timeout >= settings->chassis_timeout) {
        guac_user_log(user, GUAC_LOG_WARNING, "Chassis retransmission timeout "
                "(%i ms) must be less than the chassis timeout (%i ms); using "
                "the defaults of %i ms and %i ms.",
                settings->chassis_retransmission_timeout,
                settings->chassis_timeout,
                GUAC_IPMI_DEFAULT_CHASSIS_RETRANSMISSION_TIMEOUT,
                GUAC_IPMI_DEFAULT_CHASSIS_TIMEOUT);
        settings->chassis_timeout = GUAC_IPMI_DEFAULT_CHASSIS_TIMEOUT;
        settings->chassis_retransmission_timeout =
            GUAC_IPMI_DEFAULT_CHASSIS_RETRANSMISSION_TIMEOUT;
    }

    /* Read the System Event Log entry limit */
    settings->sel_max_entries =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_SEL_MAX_ENTRIES, GUAC_IPMI_DEFAULT_SEL_MAX_ENTRIES);

    if (settings->sel_max_entries < 1
            || settings->sel_max_entries > GUAC_IPMI_MAX_SEL_MAX_ENTRIES) {
        guac_user_log(user, GUAC_LOG_WARNING, "SEL entry limit %i is outside "
                "the range 1-%i; using the default of %i.",
                settings->sel_max_entries, GUAC_IPMI_MAX_SEL_MAX_ENTRIES,
                GUAC_IPMI_DEFAULT_SEL_MAX_ENTRIES);
        settings->sel_max_entries = GUAC_IPMI_DEFAULT_SEL_MAX_ENTRIES;
    }

    /* Read the identify interval */
    settings->identify_interval =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_IDENTIFY_INTERVAL, GUAC_IPMI_DEFAULT_IDENTIFY_INTERVAL);

    if (settings->identify_interval < 0
            || settings->identify_interval > GUAC_IPMI_MAX_IDENTIFY_INTERVAL) {
        guac_user_log(user, GUAC_LOG_WARNING, "Identify interval %i is "
                "outside the range 0-%i; using the default of %i.",
                settings->identify_interval, GUAC_IPMI_MAX_IDENTIFY_INTERVAL,
                GUAC_IPMI_DEFAULT_IDENTIFY_INTERVAL);
        settings->identify_interval = GUAC_IPMI_DEFAULT_IDENTIFY_INTERVAL;
    }

    /* Read the status interval */
    settings->status_interval =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_STATUS_INTERVAL, GUAC_IPMI_DEFAULT_STATUS_INTERVAL);

    if (settings->status_interval != 0
            && (settings->status_interval < GUAC_IPMI_MIN_STATUS_INTERVAL
                || settings->status_interval > GUAC_IPMI_MAX_STATUS_INTERVAL)) {
        guac_user_log(user, GUAC_LOG_WARNING, "Status interval %i is neither "
                "0 nor in the range %i-%i; using the default of %i.",
                settings->status_interval, GUAC_IPMI_MIN_STATUS_INTERVAL,
                GUAC_IPMI_MAX_STATUS_INTERVAL,
                GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
        settings->status_interval = GUAC_IPMI_DEFAULT_STATUS_INTERVAL;
    }

    /* Read credentials */
    settings->username =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_USERNAME, NULL);

    settings->password =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_PASSWORD, NULL);

    settings->allow_anonymous =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_ALLOW_ANONYMOUS, false);

    /* Read the BMC key (K_g), decoding a "0x..." value as a raw byte string so
     * that binary keys containing NUL bytes are preserved. */
    char* raw_k_g =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_K_G, NULL);
    int k_g_invalid = guac_ipmi_parse_k_g(user, raw_k_g, &settings->k_g,
            &settings->k_g_length);
    if (raw_k_g != NULL)
        explicit_bzero(raw_k_g, strlen(raw_k_g));
    guac_mem_free(raw_k_g);

    /* An invalid key refuses the connection rather than connecting without
     * it, like an encryption policy the cipher suite cannot satisfy */
    if (k_g_invalid) {
        guac_ipmi_settings_free(settings);
        return NULL;
    }

    /* Read privilege level, applying the default here so the parser itself
     * stays a pure string-to-enum converter. An unrecognized value is
     * rejected outright rather than replaced: silently substituting a level
     * the administrator did not ask for could grant more privilege than
     * intended. */
    char* priv_str =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_PRIVILEGE_LEVEL, NULL);

    guac_ipmi_privilege_level priv;
    if (priv_str == NULL || *priv_str == '\0')
        priv = GUAC_IPMI_DEFAULT_PRIVILEGE_LEVEL;

    else {

        priv = guac_ipmi_parse_privilege_level(priv_str);
        if (priv == GUAC_IPMI_PRIVILEGE_INVALID) {
            guac_user_log(user, GUAC_LOG_ERROR, "Unrecognized privilege level "
                    "\"%s\"; expected \"user\", \"operator\", or "
                    "\"admin\".", priv_str);
            guac_mem_free(priv_str);
            guac_ipmi_settings_free(settings);
            return NULL;
        }

    }

    settings->privilege_level = priv;
    guac_mem_free(priv_str);

    /* Read cipher suite */
    settings->cipher_suite =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_CIPHER_SUITE, GUAC_IPMI_DEFAULT_CIPHER_SUITE);

    /* Warn strongly against the use of cipher suite 0 (no security) */
    if (settings->cipher_suite == 0)
        guac_user_log(user, GUAC_LOG_WARNING, "Cipher suite 0 provides NO "
                "authentication, integrity, or confidentiality. Its use is "
                "strongly discouraged.");

    /* Read encryption policy, applying the (secure) default of "required" and
     * warning here so the parser itself stays a pure converter */
    char* encryption_str =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_ENCRYPTION_POLICY, NULL);
    guac_ipmi_encryption_policy encryption =
        guac_ipmi_parse_encryption_policy(encryption_str);
    if (encryption == GUAC_IPMI_ENCRYPTION_INVALID) {
        if (encryption_str != NULL && *encryption_str != '\0')
            guac_user_log(user, GUAC_LOG_WARNING, "Unrecognized encryption "
                    "policy \"%s\"; requiring encryption.", encryption_str);
        encryption = GUAC_IPMI_ENCRYPTION_REQUIRED;
    }
    settings->encryption_policy = encryption;
    guac_mem_free(encryption_str);

    /* Enforce the encryption policy here, so that a connection whose cipher
     * suite cannot satisfy it is refused before any BMC session exists */
    if (!guac_ipmi_cipher_provides_confidentiality(settings->cipher_suite)) {

        if (encryption == GUAC_IPMI_ENCRYPTION_REQUIRED) {
            guac_user_log(user, GUAC_LOG_ERROR, "Cipher suite %i does not "
                    "provide confidentiality (payload encryption), but the "
                    "encryption policy requires it. Refusing to connect. "
                    "Select an encrypting cipher suite (e.g. 3 or 17) or "
                    "relax the encryption policy.", settings->cipher_suite);
            guac_ipmi_settings_free(settings);
            return NULL;
        }

        if (encryption == GUAC_IPMI_ENCRYPTION_PREFERRED)
            guac_user_log(user, GUAC_LOG_WARNING, "Cipher suite %i does not "
                    "provide confidentiality; the SOL session and credentials "
                    "will NOT be encrypted on the wire.",
                    settings->cipher_suite);

    }

    /* Read vendor workaround flags, resolving into separate SOL and chassis
     * masks */
    char* workaround_value =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_WORKAROUND_FLAGS, NULL);
    guac_ipmi_parse_workaround_flags(user, workaround_value,
            &settings->sol_workaround_flags,
            &settings->chassis_workaround_flags);
    guac_mem_free(workaround_value);

    /* Read SOL payload instance */
    settings->sol_payload_instance =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_SOL_PAYLOAD_INSTANCE, GUAC_IPMI_DEFAULT_SOL_PAYLOAD_INSTANCE);

    int instance = settings->sol_payload_instance;
    if (instance < GUAC_IPMI_MIN_SOL_PAYLOAD_INSTANCE
            || instance > GUAC_IPMI_MAX_SOL_PAYLOAD_INSTANCE) {
        guac_user_log(user, GUAC_LOG_WARNING, "SOL payload instance %i is "
                "outside the range %i-%i; using the default of %i.",
                instance,
                GUAC_IPMI_MIN_SOL_PAYLOAD_INSTANCE,
                GUAC_IPMI_MAX_SOL_PAYLOAD_INSTANCE,
                GUAC_IPMI_DEFAULT_SOL_PAYLOAD_INSTANCE);
        settings->sol_payload_instance = GUAC_IPMI_DEFAULT_SOL_PAYLOAD_INSTANCE;
    }

    /* Read pre-connect power and boot actions, applying their defaults and
     * warnings here so the parsers themselves stay pure converters */
    char* power_str =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_POWER_ON_CONNECT, NULL);
    guac_ipmi_power_action power = guac_ipmi_parse_power_action(power_str);
    if (power == GUAC_IPMI_POWER_INVALID) {
        if (power_str != NULL && *power_str != '\0')
            guac_user_log(user, GUAC_LOG_WARNING, "Unrecognized power-on-connect "
                    "action \"%s\"; no power action will be taken.", power_str);
        power = GUAC_IPMI_POWER_NONE;
    }
    settings->power_on_connect = power;
    guac_mem_free(power_str);

    char* boot_str =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_BOOT_DEVICE, NULL);
    guac_ipmi_boot_device boot = guac_ipmi_parse_boot_device(boot_str);
    if (boot == GUAC_IPMI_BOOT_INVALID) {
        if (boot_str != NULL && *boot_str != '\0')
            guac_user_log(user, GUAC_LOG_WARNING, "Unrecognized boot device "
                    "\"%s\"; boot order will be left unchanged.", boot_str);
        boot = GUAC_IPMI_BOOT_NONE;
    }
    settings->boot_device = boot;
    guac_mem_free(boot_str);

    settings->boot_persistent =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_BOOT_DEVICE_PERSISTENT, false);

    /* Read-only mode */
    settings->read_only =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_READ_ONLY, false);

    /* Chassis control */
    settings->disable_power_control =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_DISABLE_POWER_CONTROL, false);

    /* Read maximum scrollback size */
    settings->max_scrollback =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_SCROLLBACK, GUAC_TERMINAL_DEFAULT_MAX_SCROLLBACK);

    /* Read font name */
    settings->font_name =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_FONT_NAME, GUAC_TERMINAL_DEFAULT_FONT_NAME);

    /* Read font size */
    settings->font_size =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_FONT_SIZE, GUAC_TERMINAL_DEFAULT_FONT_SIZE);

    /* Copy requested color scheme */
    settings->color_scheme =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_COLOR_SCHEME, GUAC_TERMINAL_DEFAULT_COLOR_SCHEME);

    /* Pull width/height/resolution directly from user */
    settings->width      = user->info.optimal_width;
    settings->height     = user->info.optimal_height;
    settings->resolution = user->info.optimal_resolution;

    /* Read typescript path */
    settings->typescript_path =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_TYPESCRIPT_PATH, NULL);

    /* Read typescript name */
    settings->typescript_name =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_TYPESCRIPT_NAME, GUAC_IPMI_DEFAULT_TYPESCRIPT_NAME);

    /* Parse path creation flag */
    settings->create_typescript_path =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_CREATE_TYPESCRIPT_PATH, false);

    /* Parse allow write existing file flag */
    settings->typescript_write_existing =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_TYPESCRIPT_WRITE_EXISTING, false);

    /* Read recording path */
    settings->recording_path =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_PATH, NULL);

    /* Read recording name */
    settings->recording_name =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_NAME, GUAC_IPMI_DEFAULT_RECORDING_NAME);

    /* Parse output exclusion flag */
    settings->recording_exclude_output =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_EXCLUDE_OUTPUT, false);

    /* Parse mouse exclusion flag */
    settings->recording_exclude_mouse =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_EXCLUDE_MOUSE, false);

    /* Parse key event inclusion flag */
    settings->recording_include_keys =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_INCLUDE_KEYS, false);

    /* Parse clipboard inclusion flag */
    settings->recording_include_clipboard =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_INCLUDE_CLIPBOARD, false);

    /* Parse path creation flag */
    settings->create_recording_path =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_CREATE_RECORDING_PATH, false);

    /* Parse allow write existing file flag */
    settings->recording_write_existing =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_RECORDING_WRITE_EXISTING, false);

    /* Parse backspace key code */
    settings->backspace =
        guac_user_parse_args_int(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_BACKSPACE, GUAC_TERMINAL_DEFAULT_BACKSPACE);

    /* Read terminal emulator type */
    settings->terminal_type =
        guac_user_parse_args_string(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_TERMINAL_TYPE, "linux");

    /* Parse clipboard copy disable flag */
    settings->disable_copy =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_DISABLE_COPY, false);

    /* Parse clipboard paste disable flag */
    settings->disable_paste =
        guac_user_parse_args_boolean(user, GUAC_IPMI_CLIENT_ARGS, argv,
                IDX_DISABLE_PASTE, false);

    /* Parsing was successful */
    return settings;

}

void guac_ipmi_settings_free(guac_ipmi_settings* settings) {

    /* Free network connection information */
    guac_mem_free(settings->hostname);
    guac_mem_free(settings->address);

    /* Free credentials, scrubbing the sensitive BMC secrets from memory before
     * releasing them so plaintext does not linger in freed heap. */
    guac_mem_free(settings->username);
    if (settings->password != NULL)
        explicit_bzero(settings->password, strlen(settings->password));
    guac_mem_free(settings->password);
    if (settings->k_g != NULL)
        explicit_bzero(settings->k_g, settings->k_g_length);
    guac_mem_free(settings->k_g);

    /* Free display preferences */
    guac_mem_free(settings->font_name);
    guac_mem_free(settings->color_scheme);

    /* Free typescript settings */
    guac_mem_free(settings->typescript_name);
    guac_mem_free(settings->typescript_path);

    /* Free screen recording settings */
    guac_mem_free(settings->recording_name);
    guac_mem_free(settings->recording_path);

    /* Free terminal emulator type */
    guac_mem_free(settings->terminal_type);

    /* Free overall structure */
    guac_mem_free(settings);

}
