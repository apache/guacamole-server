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
 * The maximum number of connection arguments supported by
 * test_status_interval_parse().
 */
#define TEST_STATUS_INTERVAL_MAX_ARGS 64

/**
 * Parses a full set of connection arguments in which every argument is blank
 * except "hostname" and "status-interval", and returns the resulting status
 * interval.
 *
 * @param value
 *     The value to provide for "status-interval".
 *
 * @return
 *     The status interval of the parsed settings, or -1 if parsing refused
 *     the arguments.
 */
static int test_status_interval_parse(const char* value) {

    const char* argv[TEST_STATUS_INTERVAL_MAX_ARGS];
    int argc = 0;

    for (const char** arg = GUAC_IPMI_CLIENT_ARGS; *arg != NULL; arg++) {

        CU_ASSERT_FATAL(argc < TEST_STATUS_INTERVAL_MAX_ARGS);

        if (strcmp(*arg, "hostname") == 0)
            argv[argc] = "192.0.2.1";
        else if (strcmp(*arg, "status-interval") == 0)
            argv[argc] = value;
        else
            argv[argc] = "";

        argc++;

    }

    guac_client* client = guac_client_alloc();
    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    int interval = -1;
    guac_ipmi_settings* settings = guac_ipmi_parse_args(user, argc, argv);
    if (settings != NULL) {
        interval = settings->status_interval;
        guac_ipmi_settings_free(settings);
    }

    guac_user_free(user);
    guac_client_free(client);

    return interval;

}

/**
 * Verifies that a blank status interval selects the default.
 */
void test_status_interval__default(void) {
    CU_ASSERT_EQUAL(test_status_interval_parse(""),
            GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
}

/**
 * Verifies that zero (disabled) and every value at the bounds of the accepted
 * range are kept as given.
 */
void test_status_interval__accepted(void) {
    CU_ASSERT_EQUAL(test_status_interval_parse("0"), 0);
    CU_ASSERT_EQUAL(test_status_interval_parse("5"),
            GUAC_IPMI_MIN_STATUS_INTERVAL);
    CU_ASSERT_EQUAL(test_status_interval_parse("60"), 60);
    CU_ASSERT_EQUAL(test_status_interval_parse("3600"),
            GUAC_IPMI_MAX_STATUS_INTERVAL);
}

/**
 * Verifies that values outside the accepted range, and values that are not
 * numbers, are replaced by the default rather than refusing the connection.
 */
void test_status_interval__rejected(void) {
    CU_ASSERT_EQUAL(test_status_interval_parse("-1"),
            GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
    CU_ASSERT_EQUAL(test_status_interval_parse("1"),
            GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
    CU_ASSERT_EQUAL(test_status_interval_parse("4"),
            GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
    CU_ASSERT_EQUAL(test_status_interval_parse("3601"),
            GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
    CU_ASSERT_EQUAL(test_status_interval_parse("soon"),
            GUAC_IPMI_DEFAULT_STATUS_INTERVAL);
}
