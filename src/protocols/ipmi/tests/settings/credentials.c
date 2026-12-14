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

#include <stdbool.h>
#include <string.h>

/**
 * Returns whether settings having the given credentials and anonymous access
 * setting are considered complete by guac_ipmi_credentials_complete().
 *
 * @param username
 *     The username, which may be NULL.
 *
 * @param password
 *     The password, which may be NULL.
 *
 * @param allow_anonymous
 *     Whether anonymous access is allowed.
 *
 * @return
 *     The result of guac_ipmi_credentials_complete() for those settings.
 */
static bool test_credentials_complete(const char* username,
        const char* password, bool allow_anonymous) {

    guac_ipmi_settings settings;
    memset(&settings, 0, sizeof(settings));
    settings.username = (char*) username;
    settings.password = (char*) password;
    settings.allow_anonymous = allow_anonymous;

    return guac_ipmi_credentials_complete(&settings);

}

/**
 * Verifies that a non-empty username and password are accepted whether or
 * not anonymous access is allowed.
 */
void test_credentials__supplied(void) {
    CU_ASSERT_TRUE(test_credentials_complete("ADMIN", "secret", false));
    CU_ASSERT_TRUE(test_credentials_complete("ADMIN", "secret", true));
}

/**
 * Verifies that a missing or empty username or password is refused unless
 * anonymous access is allowed.
 */
void test_credentials__blank_refused(void) {
    CU_ASSERT_FALSE(test_credentials_complete(NULL, NULL, false));
    CU_ASSERT_FALSE(test_credentials_complete("", "", false));
    CU_ASSERT_FALSE(test_credentials_complete(NULL, "secret", false));
    CU_ASSERT_FALSE(test_credentials_complete("", "secret", false));
    CU_ASSERT_FALSE(test_credentials_complete("ADMIN", NULL, false));
    CU_ASSERT_FALSE(test_credentials_complete("ADMIN", "", false));
}

/**
 * Verifies that blank credentials are accepted as the IPMI null user and an
 * empty password when anonymous access is allowed.
 */
void test_credentials__blank_anonymous(void) {
    CU_ASSERT_TRUE(test_credentials_complete(NULL, NULL, true));
    CU_ASSERT_TRUE(test_credentials_complete("", "", true));
    CU_ASSERT_TRUE(test_credentials_complete(NULL, "secret", true));
    CU_ASSERT_TRUE(test_credentials_complete("ADMIN", "", true));
}
