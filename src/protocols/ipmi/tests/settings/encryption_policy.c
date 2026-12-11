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

#include <stdio.h>
#include <string.h>

/**
 * The highest IPMI 2.0 cipher suite ID exercised by these tests.
 */
#define TEST_POLICY_MAX_SUITE 19

/**
 * The maximum number of connection arguments supported by
 * test_policy_parse().
 */
#define TEST_POLICY_MAX_ARGS 64

/**
 * Returns whether the given cipher suite encrypts the payload, according to
 * the IPMI 2.0 specification (table 22-20). This is written out independently
 * of guac_ipmi_cipher_provides_confidentiality() so that the tests check the
 * implementation against the specification rather than against itself.
 *
 * @param suite
 *     The cipher suite ID.
 *
 * @return
 *     Non-zero if the suite uses a confidentiality algorithm other than
 *     "none", zero otherwise.
 */
static int test_policy_suite_encrypts(int suite) {

    static const int encrypting[] = { 3, 4, 5, 8, 9, 10, 12, 13, 14, 17, 18, 19 };

    for (int i = 0; i < (int) (sizeof(encrypting) / sizeof(encrypting[0])); i++) {
        if (encrypting[i] == suite)
            return 1;
    }

    return 0;

}

/**
 * Parses a full set of connection arguments in which every argument is blank
 * except "hostname", "cipher-suite" and "encryption-policy".
 *
 * @param user
 *     The user on whose behalf the arguments are parsed.
 *
 * @param suite
 *     The cipher suite ID to provide.
 *
 * @param policy
 *     The value to provide for "encryption-policy".
 *
 * @return
 *     The parsed settings, which must be freed with guac_ipmi_settings_free(),
 *     or NULL if parsing refused the arguments.
 */
static guac_ipmi_settings* test_policy_parse(guac_user* user, int suite,
        const char* policy) {

    const char* argv[TEST_POLICY_MAX_ARGS];
    char suite_str[16];
    int argc = 0;

    snprintf(suite_str, sizeof(suite_str), "%i", suite);

    for (const char** arg = GUAC_IPMI_CLIENT_ARGS; *arg != NULL; arg++) {

        CU_ASSERT_FATAL(argc < TEST_POLICY_MAX_ARGS);

        if (strcmp(*arg, "hostname") == 0)
            argv[argc] = "192.0.2.1";
        else if (strcmp(*arg, "cipher-suite") == 0)
            argv[argc] = suite_str;
        else if (strcmp(*arg, "encryption-policy") == 0)
            argv[argc] = policy;
        else
            argv[argc] = "";

        argc++;

    }

    return guac_ipmi_parse_args(user, argc, argv);

}

/**
 * Checks parsing of every cipher suite from 0 to TEST_POLICY_MAX_SUITE under
 * the given encryption policy.
 *
 * @param policy
 *     The value to provide for "encryption-policy".
 *
 * @param refuse_plaintext
 *     Non-zero if suites without confidentiality must be refused, zero if all
 *     suites must be accepted.
 *
 * @param expected_policy
 *     The encryption policy the accepted settings must carry.
 */
static void test_policy_check_all(const char* policy, int refuse_plaintext,
        guac_ipmi_encryption_policy expected_policy) {

    guac_client* client = guac_client_alloc();
    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    for (int suite = 0; suite <= TEST_POLICY_MAX_SUITE; suite++) {

        guac_ipmi_settings* settings = test_policy_parse(user, suite, policy);

        if (refuse_plaintext && !test_policy_suite_encrypts(suite)) {
            CU_ASSERT_PTR_NULL(settings);
        }

        else {
            CU_ASSERT_PTR_NOT_NULL(settings);
            if (settings != NULL) {
                CU_ASSERT_EQUAL(settings->cipher_suite, suite);
                CU_ASSERT_EQUAL(settings->encryption_policy, expected_policy);
            }
        }

        if (settings != NULL)
            guac_ipmi_settings_free(settings);

    }

    guac_user_free(user);
    guac_client_free(client);

}

/**
 * Verifies that guac_ipmi_cipher_provides_confidentiality() agrees with the
 * IPMI 2.0 specification for every suite from 0 to TEST_POLICY_MAX_SUITE, and
 * reports no confidentiality for IDs outside that range.
 */
void test_encryption_policy__confidentiality_table(void) {

    for (int suite = 0; suite <= TEST_POLICY_MAX_SUITE; suite++)
        CU_ASSERT_EQUAL(!!guac_ipmi_cipher_provides_confidentiality(suite),
                test_policy_suite_encrypts(suite));

    CU_ASSERT_FALSE(guac_ipmi_cipher_provides_confidentiality(-1));
    CU_ASSERT_FALSE(guac_ipmi_cipher_provides_confidentiality(20));

}

/**
 * Verifies that the "required" policy refuses every suite without
 * confidentiality and accepts every suite with it.
 */
void test_encryption_policy__required(void) {
    test_policy_check_all("required", 1, GUAC_IPMI_ENCRYPTION_REQUIRED);
}

/**
 * Verifies that the "preferred" policy accepts every suite.
 */
void test_encryption_policy__preferred(void) {
    test_policy_check_all("preferred", 0, GUAC_IPMI_ENCRYPTION_PREFERRED);
}

/**
 * Verifies that the "none" policy accepts every suite.
 */
void test_encryption_policy__none(void) {
    test_policy_check_all("none", 0, GUAC_IPMI_ENCRYPTION_NONE);
}

/**
 * Verifies that a blank policy defaults to "required" and is enforced as
 * such.
 */
void test_encryption_policy__default_is_required(void) {
    test_policy_check_all("", 1, GUAC_IPMI_ENCRYPTION_REQUIRED);
}

/**
 * Verifies that an unrecognized policy falls back to "required" and is
 * enforced as such.
 */
void test_encryption_policy__invalid_is_required(void) {
    test_policy_check_all("sometimes", 1, GUAC_IPMI_ENCRYPTION_REQUIRED);
}
