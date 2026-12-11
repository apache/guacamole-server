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

#ifndef GUAC_IPMI_SETTINGS_PARSE_H
#define GUAC_IPMI_SETTINGS_PARSE_H

/*
 * Internal parsers used by guac_ipmi_parse_args(). They are declared here,
 * rather than in settings.h, so that the unit tests can exercise them
 * directly. Besides settings.c and the tests, only argv.c includes this
 * header, to parse boot devices received through argv the same way as the
 * connection parameter.
 */

#include "settings.h"

#include <guacamole/user.h>

/**
 * The maximum length of an IPMI 2.0 K_g (BMC) key, in bytes.
 */
#define GUAC_IPMI_K_G_MAX_LENGTH 20

/**
 * Converts the given privilege level string to the corresponding
 * guac_ipmi_privilege_level value. This is a pure converter: it performs no
 * logging and applies no default. GUAC_IPMI_PRIVILEGE_INVALID is returned if
 * the value is NULL, empty, or unrecognized, leaving the caller responsible for
 * applying any default and warning.
 *
 * @param value
 *     The privilege level string ("user", "operator", or "admin").
 *
 * @return
 *     The parsed privilege level, or GUAC_IPMI_PRIVILEGE_INVALID if the value
 *     is NULL, empty, or unrecognized.
 */
guac_ipmi_privilege_level guac_ipmi_parse_privilege_level(
        const char* value);

/**
 * Converts the given power action string to the corresponding
 * guac_ipmi_power_action value. Only the actions appropriate for an automatic
 * "on connect" action are accepted ("none", "on", "reset", "cycle"). This is a
 * pure converter: it performs no logging and applies no default.
 * GUAC_IPMI_POWER_INVALID is returned if the value is NULL, empty, or
 * unrecognized, leaving the caller responsible for applying any default and
 * warning.
 *
 * @param value
 *     The power action string.
 *
 * @return
 *     The parsed power action, or GUAC_IPMI_POWER_INVALID if the value is NULL,
 *     empty, or unrecognized.
 */
guac_ipmi_power_action guac_ipmi_parse_power_action(
        const char* value);

/**
 * Converts the given boot device string to the corresponding
 * guac_ipmi_boot_device value. This is a pure converter: it performs no logging
 * and applies no default. GUAC_IPMI_BOOT_INVALID is returned if the value is
 * NULL, empty, or unrecognized, leaving the caller responsible for applying any
 * default and warning.
 *
 * @param value
 *     The boot device string ("none", "pxe", "disk", "cdrom", or "bios").
 *
 * @return
 *     The parsed boot device, or GUAC_IPMI_BOOT_INVALID if the value is NULL,
 *     empty, or unrecognized.
 */
guac_ipmi_boot_device guac_ipmi_parse_boot_device(
        const char* value);

/**
 * Converts the given string to the corresponding guac_ipmi_encryption_policy
 * value. This is a pure converter: it performs no logging and applies no
 * default. GUAC_IPMI_ENCRYPTION_INVALID is returned if the value is NULL,
 * empty, or unrecognized, leaving the caller responsible for applying any
 * default and warning.
 *
 * @param value
 *     The encryption policy string ("required", "preferred", or "none").
 *
 * @return
 *     The parsed encryption policy, or GUAC_IPMI_ENCRYPTION_INVALID if the
 *     value is NULL, empty, or unrecognized.
 */
guac_ipmi_encryption_policy guac_ipmi_parse_encryption_policy(
        const char* value);

/**
 * Parses a comma-separated list of workaround flag tokens and/or vendor preset
 * names, accumulating the resulting flags into the given SOL (libipmiconsole)
 * and chassis (libfreeipmi) masks. Both masks are cleared to 0 first.
 *
 * @param user
 *     The user who provided the value, on whose behalf warnings are logged.
 *
 * @param value
 *     The comma-separated list of workaround tokens and/or preset names, or
 *     NULL/empty for no workarounds.
 *
 * @param sol
 *     A pointer to the SOL (libipmiconsole) mask to populate.
 *
 * @param chassis
 *     A pointer to the chassis (libfreeipmi) mask to populate.
 */
void guac_ipmi_parse_workaround_flags(guac_user* user,
        const char* value, unsigned int* sol, unsigned int* chassis);

/**
 * Parses the raw K_g argument into a newly-allocated byte buffer. If the value
 * begins with "0x", it is decoded as a hexadecimal byte string (allowing
 * binary keys that may contain NUL bytes); otherwise it is treated as a raw
 * passphrase. An invalid value, including a key longer than
 * GUAC_IPMI_K_G_MAX_LENGTH bytes once decoded, is logged as an error and
 * reported to the caller, which refuses the connection: connecting without
 * the key the administrator configured would silently weaken or break
 * authentication.
 *
 * @param user
 *     The user who provided the value, on whose behalf errors are logged.
 *
 * @param raw
 *     The raw K_g argument string, or NULL if unspecified.
 *
 * @param key
 *     Receives a newly-allocated byte buffer containing the decoded K_g key,
 *     which must be freed by the caller, or NULL if no key was given or the
 *     value is invalid.
 *
 * @param length
 *     Receives the length of the key, in bytes, or 0 if *key is NULL.
 *
 * @return
 *     Zero if the value is valid or absent, non-zero if it is invalid.
 */
int guac_ipmi_parse_k_g(guac_user* user, const char* raw, char** key,
        int* length);

#endif
