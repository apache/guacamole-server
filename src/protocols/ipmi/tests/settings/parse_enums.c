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

#include "settings.h"
#include "settings-parse.h"

#include <CUnit/CUnit.h>
#include <freeipmi/freeipmi.h>
#include <guacamole/client.h>
#include <guacamole/mem.h>
#include <guacamole/user.h>
#include <ipmiconsole.h>

#include <stdarg.h>
#include <string.h>

/**
 * The number of messages logged at GUAC_LOG_WARNING since the last call to
 * test_parse_begin().
 */
static int test_parse_warnings = 0;

/**
 * The number of messages logged at GUAC_LOG_ERROR since the last call to
 * test_parse_begin().
 */
static int test_parse_errors = 0;

/**
 * The client allocated by test_parse_begin().
 */
static guac_client* test_parse_client = NULL;

/**
 * guac_client_log_handler which counts warnings in test_parse_warnings and
 * errors in test_parse_errors, and otherwise discards all messages.
 *
 * @param client
 *     The client the message was logged for.
 *
 * @param level
 *     The level of the message.
 *
 * @param format
 *     The printf-style format string of the message.
 *
 * @param args
 *     The arguments of the format string.
 */
static void test_parse_log(guac_client* client, guac_client_log_level level,
        const char* format, va_list args) {
    if (level == GUAC_LOG_WARNING)
        test_parse_warnings++;
    else if (level == GUAC_LOG_ERROR)
        test_parse_errors++;
}

/**
 * Allocates a client and user whose log messages are counted by
 * test_parse_log(), and resets the warning and error counts.
 *
 * @return
 *     The allocated user, which must be freed with test_parse_end().
 */
static guac_user* test_parse_begin(void) {

    test_parse_client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(test_parse_client);
    test_parse_client->log_handler = test_parse_log;

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = test_parse_client;

    test_parse_warnings = 0;
    test_parse_errors = 0;
    return user;

}

/**
 * Frees the user and client allocated by test_parse_begin().
 *
 * @param user
 *     The user returned by test_parse_begin().
 */
static void test_parse_end(guac_user* user) {
    guac_user_free(user);
    guac_client_free(test_parse_client);
    test_parse_client = NULL;
}

/**
 * Verifies privilege level parsing, including case-insensitivity and the
 * rejection of empty and unrecognized values.
 */
void test_parse_enums__privilege_level(void) {

    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("user"),
            GUAC_IPMI_PRIVILEGE_USER);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("operator"),
            GUAC_IPMI_PRIVILEGE_OPERATOR);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("admin"),
            GUAC_IPMI_PRIVILEGE_ADMIN);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("ADMIN"),
            GUAC_IPMI_PRIVILEGE_ADMIN);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("Operator"),
            GUAC_IPMI_PRIVILEGE_OPERATOR);

    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level(NULL),
            GUAC_IPMI_PRIVILEGE_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level(""),
            GUAC_IPMI_PRIVILEGE_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("administrator"),
            GUAC_IPMI_PRIVILEGE_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level(" admin"),
            GUAC_IPMI_PRIVILEGE_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_privilege_level("4"),
            GUAC_IPMI_PRIVILEGE_INVALID);

}

/**
 * Verifies power-on-connect action parsing, including case-insensitivity and
 * the rejection of actions not permitted on connect.
 */
void test_parse_enums__power_action(void) {

    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("none"),
            GUAC_IPMI_POWER_NONE);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("on"),
            GUAC_IPMI_POWER_ON);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("reset"),
            GUAC_IPMI_POWER_RESET);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("cycle"),
            GUAC_IPMI_POWER_CYCLE);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("CYCLE"),
            GUAC_IPMI_POWER_CYCLE);

    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action(NULL),
            GUAC_IPMI_POWER_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action(""),
            GUAC_IPMI_POWER_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("off"),
            GUAC_IPMI_POWER_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("soft"),
            GUAC_IPMI_POWER_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_power_action("onn"),
            GUAC_IPMI_POWER_INVALID);

}

/**
 * Verifies boot device parsing, including case-insensitivity and the
 * rejection of unrecognized values and former aliases.
 */
void test_parse_enums__boot_device(void) {

    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("none"),
            GUAC_IPMI_BOOT_NONE);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("pxe"),
            GUAC_IPMI_BOOT_PXE);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("PXE"),
            GUAC_IPMI_BOOT_PXE);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("disk"),
            GUAC_IPMI_BOOT_DISK);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("cdrom"),
            GUAC_IPMI_BOOT_CDROM);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("CDROM"),
            GUAC_IPMI_BOOT_CDROM);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("bios"),
            GUAC_IPMI_BOOT_BIOS);

    /* Each device has exactly one name */
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("hd"),
            GUAC_IPMI_BOOT_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("cd"),
            GUAC_IPMI_BOOT_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("setup"),
            GUAC_IPMI_BOOT_INVALID);

    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device(NULL),
            GUAC_IPMI_BOOT_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device(""),
            GUAC_IPMI_BOOT_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("floppy"),
            GUAC_IPMI_BOOT_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_boot_device("pxe "),
            GUAC_IPMI_BOOT_INVALID);

}

/**
 * Verifies encryption policy parsing, including case-insensitivity and the
 * rejection of empty and unrecognized values.
 */
void test_parse_enums__encryption_policy(void) {

    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("required"),
            GUAC_IPMI_ENCRYPTION_REQUIRED);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("preferred"),
            GUAC_IPMI_ENCRYPTION_PREFERRED);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("none"),
            GUAC_IPMI_ENCRYPTION_NONE);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("Required"),
            GUAC_IPMI_ENCRYPTION_REQUIRED);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("NONE"),
            GUAC_IPMI_ENCRYPTION_NONE);

    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy(NULL),
            GUAC_IPMI_ENCRYPTION_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy(""),
            GUAC_IPMI_ENCRYPTION_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("optional"),
            GUAC_IPMI_ENCRYPTION_INVALID);
    CU_ASSERT_EQUAL(guac_ipmi_parse_encryption_policy("require"),
            GUAC_IPMI_ENCRYPTION_INVALID);

}

/**
 * Verifies that NULL or empty workaround values clear both masks without
 * warning.
 */
void test_parse_enums__workaround_empty(void) {

    guac_user* user = test_parse_begin();
    unsigned int sol = ~0U;
    unsigned int chassis = ~0U;

    guac_ipmi_parse_workaround_flags(user, NULL, &sol, &chassis);
    CU_ASSERT_EQUAL(sol, 0);
    CU_ASSERT_EQUAL(chassis, 0);

    sol = ~0U;
    chassis = ~0U;
    guac_ipmi_parse_workaround_flags(user, "", &sol, &chassis);
    CU_ASSERT_EQUAL(sol, 0);
    CU_ASSERT_EQUAL(chassis, 0);

    CU_ASSERT_EQUAL(test_parse_warnings, 0);
    test_parse_end(user);

}

/**
 * Verifies that individual tokens map to the matching SOL and chassis bits,
 * case-insensitively and with surrounding whitespace ignored, and that a
 * SOL-only token sets no chassis bit.
 */
void test_parse_enums__workaround_tokens(void) {

    guac_user* user = test_parse_begin();
    unsigned int sol;
    unsigned int chassis;

    guac_ipmi_parse_workaround_flags(user, "supermicro20", &sol, &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_SUPERMICRO_2_0_SESSION);
    CU_ASSERT_EQUAL(chassis,
            IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_SUPERMICRO_2_0_SESSION);

    guac_ipmi_parse_workaround_flags(user, " Intel20 ,\tAUTHCAP ", &sol,
            &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_INTEL_2_0_SESSION
            | IPMICONSOLE_WORKAROUND_AUTHENTICATION_CAPABILITIES);
    CU_ASSERT_EQUAL(chassis, IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_INTEL_2_0_SESSION
            | IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_AUTHENTICATION_CAPABILITIES);

    guac_ipmi_parse_workaround_flags(user, "solport", &sol, &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_IGNORE_SOL_PORT);
    CU_ASSERT_EQUAL(chassis, 0);

    /* Empty tokens between commas are skipped silently */
    guac_ipmi_parse_workaround_flags(user, ",,sun20,", &sol, &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_SUN_2_0_SESSION);
    CU_ASSERT_EQUAL(chassis, IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_SUN_2_0_SESSION);

    CU_ASSERT_EQUAL(test_parse_warnings, 0);
    test_parse_end(user);

}

/**
 * Verifies that vendor presets expand to their tokens, can be combined with
 * individual tokens, and that empty presets set nothing.
 */
void test_parse_enums__workaround_presets(void) {

    guac_user* user = test_parse_begin();
    unsigned int sol;
    unsigned int chassis;

    guac_ipmi_parse_workaround_flags(user, "Supermicro", &sol, &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_SUPERMICRO_2_0_SESSION
            | IPMICONSOLE_WORKAROUND_OPEN_SESSION_PRIVILEGE
            | IPMICONSOLE_WORKAROUND_NON_EMPTY_INTEGRITY_CHECK_VALUE
            | IPMICONSOLE_WORKAROUND_IGNORE_SOL_PAYLOAD_SIZE
            | IPMICONSOLE_WORKAROUND_IGNORE_SOL_PORT
            | IPMICONSOLE_WORKAROUND_SKIP_SOL_ACTIVATION_STATUS);
    CU_ASSERT_EQUAL(chassis,
            IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_SUPERMICRO_2_0_SESSION
            | IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_OPEN_SESSION_PRIVILEGE
            | IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_NON_EMPTY_INTEGRITY_CHECK_VALUE);

    guac_ipmi_parse_workaround_flags(user, "dell,nochecksumcheck", &sol,
            &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_OPEN_SESSION_PRIVILEGE
            | IPMICONSOLE_WORKAROUND_IGNORE_SOL_PAYLOAD_SIZE
            | IPMICONSOLE_WORKAROUND_NO_CHECKSUM_CHECK);
    CU_ASSERT_EQUAL(chassis,
            IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_OPEN_SESSION_PRIVILEGE
            | IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_NO_CHECKSUM_CHECK);

    guac_ipmi_parse_workaround_flags(user, "none,hpe,lenovo", &sol, &chassis);
    CU_ASSERT_EQUAL(sol, 0);
    CU_ASSERT_EQUAL(chassis, 0);

    CU_ASSERT_EQUAL(test_parse_warnings, 0);
    test_parse_end(user);

}

/**
 * Verifies that an unrecognized token is ignored with one warning while the
 * recognized tokens around it still apply.
 */
void test_parse_enums__workaround_unknown(void) {

    guac_user* user = test_parse_begin();
    unsigned int sol;
    unsigned int chassis;

    guac_ipmi_parse_workaround_flags(user, "sun20,bogus,solstatus", &sol,
            &chassis);
    CU_ASSERT_EQUAL(sol, IPMICONSOLE_WORKAROUND_SUN_2_0_SESSION
            | IPMICONSOLE_WORKAROUND_SKIP_SOL_ACTIVATION_STATUS);
    CU_ASSERT_EQUAL(chassis, IPMI_WORKAROUND_FLAGS_OUTOFBAND_2_0_SUN_2_0_SESSION);
    CU_ASSERT_EQUAL(test_parse_warnings, 1);

    test_parse_end(user);

}

/**
 * Verifies that a blank or absent K_g is valid, yields no key and logs
 * nothing.
 */
void test_parse_enums__k_g_empty(void) {

    guac_user* user = test_parse_begin();
    char* key = (char*) 1;
    int length = -1;

    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, NULL, &key, &length), 0);
    CU_ASSERT_PTR_NULL(key);
    CU_ASSERT_EQUAL(length, 0);

    key = (char*) 1;
    length = -1;
    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, "", &key, &length), 0);
    CU_ASSERT_PTR_NULL(key);
    CU_ASSERT_EQUAL(length, 0);

    CU_ASSERT_EQUAL(test_parse_warnings, 0);
    CU_ASSERT_EQUAL(test_parse_errors, 0);
    test_parse_end(user);

}

/**
 * Verifies hexadecimal K_g decoding, including embedded NUL bytes, mixed case
 * digits, an upper-case prefix and a key of exactly the maximum length.
 */
void test_parse_enums__k_g_hex(void) {

    guac_user* user = test_parse_begin();
    char* key;
    int length;

    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, "0x00aBfF10", &key, &length),
            0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(key);
    CU_ASSERT_EQUAL(length, 4);
    CU_ASSERT_EQUAL(memcmp(key, "\x00\xab\xff\x10", 4), 0);
    guac_mem_free(key);

    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, "0X01", &key, &length), 0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(key);
    CU_ASSERT_EQUAL(length, 1);
    CU_ASSERT_EQUAL(key[0], 0x01);
    guac_mem_free(key);

    /* 20 bytes, the IPMI maximum */
    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user,
            "0x0102030405060708090a0b0c0d0e0f1011121314", &key, &length), 0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(key);
    CU_ASSERT_EQUAL(length, GUAC_IPMI_K_G_MAX_LENGTH);
    CU_ASSERT_EQUAL(key[19], 0x14);
    guac_mem_free(key);

    CU_ASSERT_EQUAL(test_parse_errors, 0);
    test_parse_end(user);

}

/**
 * Asserts that the given K_g value is refused: non-zero is returned, no key
 * is produced, and exactly one more error is logged.
 *
 * @param user
 *     The user returned by test_parse_begin().
 *
 * @param raw
 *     The K_g value to parse.
 */
static void test_parse_k_g_refused(guac_user* user, const char* raw) {

    char* key = (char*) 1;
    int length = -1;
    int errors = test_parse_errors;

    CU_ASSERT_NOT_EQUAL(guac_ipmi_parse_k_g(user, raw, &key, &length), 0);
    CU_ASSERT_PTR_NULL(key);
    CU_ASSERT_EQUAL(length, 0);
    CU_ASSERT_EQUAL(test_parse_errors, errors + 1);

}

/**
 * Verifies that malformed hexadecimal K_g values (odd digit count, no digits,
 * a bad digit in either nibble) are refused with an error each.
 */
void test_parse_enums__k_g_hex_invalid(void) {

    guac_user* user = test_parse_begin();

    test_parse_k_g_refused(user, "0x123");
    test_parse_k_g_refused(user, "0x");
    test_parse_k_g_refused(user, "0x01g2");
    test_parse_k_g_refused(user, "0xz1");

    test_parse_end(user);

}

/**
 * Verifies that K_g values longer than 20 bytes, in either hexadecimal or
 * passphrase form, are refused with an error.
 */
void test_parse_enums__k_g_too_long(void) {

    guac_user* user = test_parse_begin();

    /* 21 bytes in hexadecimal form */
    test_parse_k_g_refused(user,
            "0x0102030405060708090a0b0c0d0e0f101112131415");

    /* 21 bytes in passphrase form */
    test_parse_k_g_refused(user, "abcdefghijklmnopqrstu");

    test_parse_end(user);

}

/**
 * Verifies that a passphrase K_g is used verbatim, up to and including the
 * maximum length.
 */
void test_parse_enums__k_g_passphrase(void) {

    guac_user* user = test_parse_begin();
    char* key;
    int length;

    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, "secret", &key, &length), 0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(key);
    CU_ASSERT_EQUAL(length, 6);
    CU_ASSERT_EQUAL(memcmp(key, "secret", 6), 0);
    guac_mem_free(key);

    /* 20 bytes, the IPMI maximum */
    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, "abcdefghijklmnopqrst", &key,
                &length), 0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(key);
    CU_ASSERT_EQUAL(length, GUAC_IPMI_K_G_MAX_LENGTH);
    CU_ASSERT_EQUAL(memcmp(key, "abcdefghijklmnopqrst", 20), 0);
    guac_mem_free(key);

    /* A "0" not followed by "x" is a passphrase, not hexadecimal */
    CU_ASSERT_EQUAL(guac_ipmi_parse_k_g(user, "0", &key, &length), 0);
    CU_ASSERT_PTR_NOT_NULL_FATAL(key);
    CU_ASSERT_EQUAL(length, 1);
    CU_ASSERT_EQUAL(key[0], '0');
    guac_mem_free(key);

    CU_ASSERT_EQUAL(test_parse_errors, 0);
    test_parse_end(user);

}
