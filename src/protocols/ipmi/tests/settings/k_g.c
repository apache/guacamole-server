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

#include <CUnit/CUnit.h>
#include <guacamole/client.h>
#include <guacamole/user.h>

#include <string.h>

/**
 * The maximum number of connection arguments supported by test_k_g_parse().
 */
#define TEST_K_G_MAX_ARGS 64

/**
 * Parses a full set of connection arguments in which every argument is blank
 * except "hostname" and "k-g".
 *
 * @param k_g
 *     The value to provide for "k-g".
 *
 * @return
 *     The parsed settings, which must be freed with guac_ipmi_settings_free(),
 *     or NULL if parsing refused the arguments.
 */
static guac_ipmi_settings* test_k_g_parse(const char* k_g) {

    guac_client* client = guac_client_alloc();
    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    const char* argv[TEST_K_G_MAX_ARGS];
    int argc = 0;

    for (const char** arg = GUAC_IPMI_CLIENT_ARGS; *arg != NULL; arg++) {

        CU_ASSERT_FATAL(argc < TEST_K_G_MAX_ARGS);

        if (strcmp(*arg, "hostname") == 0)
            argv[argc] = "192.0.2.1";
        else if (strcmp(*arg, "k-g") == 0)
            argv[argc] = k_g;
        else
            argv[argc] = "";

        argc++;

    }

    guac_ipmi_settings* settings = guac_ipmi_parse_args(user, argc, argv);

    guac_user_free(user);
    guac_client_free(client);
    return settings;

}

/**
 * Verifies that a valid K_g, in either form, is accepted and decoded, and
 * that a blank K_g is accepted without a key.
 */
void test_k_g__accepted(void) {

    guac_ipmi_settings* settings = test_k_g_parse("secret");
    CU_ASSERT_PTR_NOT_NULL_FATAL(settings);
    CU_ASSERT_EQUAL(settings->k_g_length, 6);
    CU_ASSERT_EQUAL(memcmp(settings->k_g, "secret", 6), 0);
    guac_ipmi_settings_free(settings);

    settings = test_k_g_parse("0x00ff");
    CU_ASSERT_PTR_NOT_NULL_FATAL(settings);
    CU_ASSERT_EQUAL(settings->k_g_length, 2);
    CU_ASSERT_EQUAL(memcmp(settings->k_g, "\x00\xff", 2), 0);
    guac_ipmi_settings_free(settings);

    settings = test_k_g_parse("");
    CU_ASSERT_PTR_NOT_NULL_FATAL(settings);
    CU_ASSERT_PTR_NULL(settings->k_g);
    CU_ASSERT_EQUAL(settings->k_g_length, 0);
    guac_ipmi_settings_free(settings);

}

/**
 * Verifies that an invalid or oversized K_g refuses the connection instead of
 * connecting without the key.
 */
void test_k_g__refused(void) {
    CU_ASSERT_PTR_NULL(test_k_g_parse("0x123"));
    CU_ASSERT_PTR_NULL(test_k_g_parse("0x01g2"));
    CU_ASSERT_PTR_NULL(test_k_g_parse(
                "0x0102030405060708090a0b0c0d0e0f101112131415"));
    CU_ASSERT_PTR_NULL(test_k_g_parse("abcdefghijklmnopqrstu"));
}
