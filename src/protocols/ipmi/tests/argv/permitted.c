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

#include <CUnit/CUnit.h>

#include <string.h>

/**
 * Verifies that the arguments which change the chassis are withheld from a
 * user for whom chassis control is disabled, while the terminal arguments
 * stay available to them.
 */
void test_permitted__no_power_control(void) {

    guac_ipmi_settings settings;
    memset(&settings, 0, sizeof(settings));
    settings.disable_power_control = true;

    CU_ASSERT_FALSE(guac_ipmi_argv_is_permitted(&settings, "boot-device"));
    CU_ASSERT_FALSE(guac_ipmi_argv_is_permitted(&settings,
                "boot-device-persistent"));
    CU_ASSERT_FALSE(guac_ipmi_argv_is_permitted(&settings,
                "identify-interval"));

    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings, "color-scheme"));
    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings, "font-name"));
    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings, "font-size"));

}

/**
 * Verifies that every argument is available to a user who may control the
 * chassis.
 */
void test_permitted__power_control(void) {

    guac_ipmi_settings settings;
    memset(&settings, 0, sizeof(settings));

    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings, "boot-device"));
    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings,
                "boot-device-persistent"));
    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings,
                "identify-interval"));
    CU_ASSERT_TRUE(guac_ipmi_argv_is_permitted(&settings, "font-size"));

}

