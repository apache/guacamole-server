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

#include "worker.h"

#include <CUnit/CUnit.h>

/**
 * Verifies the power state each power action is expected to settle on.
 */
void test_settle__expected_state(void) {
    CU_ASSERT_EQUAL(guac_ipmi_settle_expected_state(GUAC_IPMI_POWER_ON),
            GUAC_IPMI_POWER_STATE_ON);
    CU_ASSERT_EQUAL(guac_ipmi_settle_expected_state(GUAC_IPMI_POWER_CYCLE),
            GUAC_IPMI_POWER_STATE_ON);
    CU_ASSERT_EQUAL(guac_ipmi_settle_expected_state(GUAC_IPMI_POWER_RESET),
            GUAC_IPMI_POWER_STATE_ON);
    CU_ASSERT_EQUAL(guac_ipmi_settle_expected_state(GUAC_IPMI_POWER_OFF),
            GUAC_IPMI_POWER_STATE_OFF);
    CU_ASSERT_EQUAL(guac_ipmi_settle_expected_state(
                GUAC_IPMI_POWER_SOFT_SHUTDOWN), GUAC_IPMI_POWER_STATE_OFF);
    CU_ASSERT_EQUAL(guac_ipmi_settle_expected_state(
                GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT),
            GUAC_IPMI_POWER_STATE_UNKNOWN);
}

/**
 * Verifies that a power cycle settles only on "on" read after "off" has been
 * seen: an "on" read before the power drops, the "off" it passes through,
 * and a failed read, are not final.
 */
void test_settle__power_cycle(void) {
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_CYCLE,
                GUAC_IPMI_POWER_STATE_ON, false));
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_CYCLE,
                GUAC_IPMI_POWER_STATE_OFF, true));
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_CYCLE,
                GUAC_IPMI_POWER_STATE_UNKNOWN, true));
    CU_ASSERT_TRUE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_CYCLE,
                GUAC_IPMI_POWER_STATE_ON, true));
}

/**
 * Verifies that power-off and soft shutdown settle only on "off", and
 * power-on and hard reset only on "on".
 */
void test_settle__reached(void) {

    CU_ASSERT_TRUE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_OFF,
                GUAC_IPMI_POWER_STATE_OFF, false));
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_OFF,
                GUAC_IPMI_POWER_STATE_ON, false));
    CU_ASSERT_TRUE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_SOFT_SHUTDOWN,
                GUAC_IPMI_POWER_STATE_OFF, false));
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_SOFT_SHUTDOWN,
                GUAC_IPMI_POWER_STATE_ON, false));

    CU_ASSERT_TRUE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_ON,
                GUAC_IPMI_POWER_STATE_ON, false));
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_ON,
                GUAC_IPMI_POWER_STATE_OFF, false));
    CU_ASSERT_TRUE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_RESET,
                GUAC_IPMI_POWER_STATE_ON, false));
    CU_ASSERT_FALSE(guac_ipmi_settle_reached(GUAC_IPMI_POWER_RESET,
                GUAC_IPMI_POWER_STATE_UNKNOWN, false));

}

/**
 * Verifies that a diagnostic interrupt, which has no expected state, is
 * settled by its single read whatever it returns.
 */
void test_settle__diagnostic_interrupt(void) {

    CU_ASSERT_TRUE(guac_ipmi_settle_reached(
                GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT,
                GUAC_IPMI_POWER_STATE_ON, false));
    CU_ASSERT_TRUE(guac_ipmi_settle_reached(
                GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT,
                GUAC_IPMI_POWER_STATE_UNKNOWN, false));

    CU_ASSERT_EQUAL(guac_ipmi_settle_first_delay(
                GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT), 2);
    CU_ASSERT_EQUAL(guac_ipmi_settle_window(
                GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT), 2);

}

/**
 * Verifies how long each power action is followed: longer for a soft
 * shutdown, which waits for the operating system.
 */
void test_settle__window(void) {
    CU_ASSERT_EQUAL(guac_ipmi_settle_window(GUAC_IPMI_POWER_ON), 30);
    CU_ASSERT_EQUAL(guac_ipmi_settle_window(GUAC_IPMI_POWER_OFF), 30);
    CU_ASSERT_EQUAL(guac_ipmi_settle_window(GUAC_IPMI_POWER_CYCLE), 30);
    CU_ASSERT_EQUAL(guac_ipmi_settle_window(GUAC_IPMI_POWER_RESET), 30);
    CU_ASSERT_EQUAL(guac_ipmi_settle_window(GUAC_IPMI_POWER_SOFT_SHUTDOWN),
            180);
}

/**
 * Verifies the read schedule after a power action: 1, 2, 4 and then every 8
 * seconds.
 */
void test_settle__backoff(void) {

    static const int expected[] = { 1, 2, 4, 8, 8, 8 };

    int delay = guac_ipmi_settle_first_delay(GUAC_IPMI_POWER_CYCLE);
    CU_ASSERT_EQUAL(delay, expected[0]);

    for (int i = 1; i < (int) (sizeof(expected) / sizeof(expected[0])); i++) {
        delay = guac_ipmi_settle_next_delay(delay);
        CU_ASSERT_EQUAL(delay, expected[i]);
    }

    /* Never above the maximum, which clients do not mistake for staleness */
    CU_ASSERT_EQUAL(guac_ipmi_settle_next_delay(5), 8);
    CU_ASSERT_TRUE(GUAC_IPMI_SETTLE_MAX_DELAY
            < 3 * GUAC_IPMI_MIN_STATUS_INTERVAL);

}
