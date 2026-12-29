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

#include "control.h"

#include <CUnit/CUnit.h>

#include <string.h>

/**
 * Verifies the "version" line.
 */
void test_format_status__version(void) {
    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    CU_ASSERT_EQUAL(guac_ipmi_status_format_version(line, sizeof(line)), 10);
    CU_ASSERT_STRING_EQUAL(line, "version 1\n");
}

/**
 * Verifies every "access" line.
 */
void test_format_status__access(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_access(line, sizeof(line),
            GUAC_IPMI_ACCESS_CONTROL);
    CU_ASSERT_STRING_EQUAL(line, "access control\n");

    guac_ipmi_status_format_access(line, sizeof(line),
            GUAC_IPMI_ACCESS_READ_ONLY);
    CU_ASSERT_STRING_EQUAL(line, "access read-only\n");

    guac_ipmi_status_format_access(line, sizeof(line),
            GUAC_IPMI_ACCESS_NO_POWER);
    CU_ASSERT_STRING_EQUAL(line, "access no-power\n");

}

/**
 * Verifies every "power" line.
 */
void test_format_status__power(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_power(line, sizeof(line), GUAC_IPMI_POWER_STATE_ON);
    CU_ASSERT_STRING_EQUAL(line, "power on\n");

    guac_ipmi_status_format_power(line, sizeof(line),
            GUAC_IPMI_POWER_STATE_OFF);
    CU_ASSERT_STRING_EQUAL(line, "power off\n");

    guac_ipmi_status_format_power(line, sizeof(line),
            GUAC_IPMI_POWER_STATE_UNKNOWN);
    CU_ASSERT_STRING_EQUAL(line, "power unknown\n");

}

/**
 * Verifies every "sol" line.
 */
void test_format_status__sol(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_sol(line, sizeof(line), GUAC_IPMI_SOL_CONNECTED);
    CU_ASSERT_STRING_EQUAL(line, "sol connected\n");

    guac_ipmi_status_format_sol(line, sizeof(line), GUAC_IPMI_SOL_CONNECTING);
    CU_ASSERT_STRING_EQUAL(line, "sol connecting\n");

    guac_ipmi_status_format_sol(line, sizeof(line),
            GUAC_IPMI_SOL_DISCONNECTED);
    CU_ASSERT_STRING_EQUAL(line, "sol disconnected\n");

}

/**
 * Verifies the "identify" line.
 */
void test_format_status__identify(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_identify(line, sizeof(line), 15);
    CU_ASSERT_STRING_EQUAL(line, "identify 15\n");

    guac_ipmi_status_format_identify(line, sizeof(line), 0);
    CU_ASSERT_STRING_EQUAL(line, "identify 0\n");

}

/**
 * Verifies the "power pending" line of every power action, and that an action
 * without a name is announced as an unknown power state.
 */
void test_format_status__power_pending(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_ON);
    CU_ASSERT_STRING_EQUAL(line, "power pending power-on\n");

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_OFF);
    CU_ASSERT_STRING_EQUAL(line, "power pending power-off\n");

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_CYCLE);
    CU_ASSERT_STRING_EQUAL(line, "power pending power-cycle\n");

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_RESET);
    CU_ASSERT_STRING_EQUAL(line, "power pending hard-reset\n");

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_SOFT_SHUTDOWN);
    CU_ASSERT_STRING_EQUAL(line, "power pending soft-shutdown\n");

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_DIAGNOSTIC_INTERRUPT);
    CU_ASSERT_STRING_EQUAL(line, "power pending diagnostic-interrupt\n");

    guac_ipmi_status_format_power_pending(line, sizeof(line),
            GUAC_IPMI_POWER_NONE);
    CU_ASSERT_STRING_EQUAL(line, "power unknown\n");

}

/**
 * Verifies the "checked" and "status-interval" lines.
 */
void test_format_status__checked(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_checked(line, sizeof(line), 0);
    CU_ASSERT_STRING_EQUAL(line, "checked 0\n");

    guac_ipmi_status_format_checked(line, sizeof(line), 42);
    CU_ASSERT_STRING_EQUAL(line, "checked 42\n");

    guac_ipmi_status_format_status_interval(line, sizeof(line), 30);
    CU_ASSERT_STRING_EQUAL(line, "status-interval 30\n");

    guac_ipmi_status_format_status_interval(line, sizeof(line), 0);
    CU_ASSERT_STRING_EQUAL(line, "status-interval 0\n");

}

/**
 * Verifies "result" lines of every status, with and without an id and text.
 */
void test_format_status__result(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    CU_ASSERT_EQUAL(guac_ipmi_status_format_result(line, sizeof(line), "c1",
                GUAC_IPMI_RESULT_OK, "Power is on."), 26);
    CU_ASSERT_STRING_EQUAL(line, "result c1 ok Power is on.\n");

    guac_ipmi_status_format_result(line, sizeof(line), "c2",
            GUAC_IPMI_RESULT_BUSY, "Another operation is already in progress.");
    CU_ASSERT_STRING_EQUAL(line,
            "result c2 busy Another operation is already in progress.\n");

    guac_ipmi_status_format_result(line, sizeof(line), NULL,
            GUAC_IPMI_RESULT_DENIED, "No.");
    CU_ASSERT_STRING_EQUAL(line, "result - denied No.\n");

    guac_ipmi_status_format_result(line, sizeof(line), "",
            GUAC_IPMI_RESULT_ERROR, NULL);
    CU_ASSERT_STRING_EQUAL(line, "result - error\n");

}

/**
 * Verifies that control characters in the text cannot break the line.
 */
void test_format_status__result_sanitized(void) {

    char line[GUAC_IPMI_STATUS_LINE_LENGTH];

    guac_ipmi_status_format_result(line, sizeof(line), "c3",
            GUAC_IPMI_RESULT_ERROR, "two\nlines\r\tand\x7f" "del");
    CU_ASSERT_STRING_EQUAL(line, "result c3 error two lines  and del\n");

}

/**
 * Verifies that a line too long for its buffer is truncated, still ends with
 * a newline, and never overruns the buffer.
 */
void test_format_status__truncation(void) {

    char text[GUAC_IPMI_STATUS_LINE_LENGTH * 2];
    memset(text, 'x', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';

    /* Full-size buffer: text cut to fit, newline kept */
    char line[GUAC_IPMI_STATUS_LINE_LENGTH];
    int length = guac_ipmi_status_format_result(line, sizeof(line), "c4",
            GUAC_IPMI_RESULT_ERROR, text);
    CU_ASSERT_EQUAL(length, GUAC_IPMI_STATUS_LINE_LENGTH - 1);
    CU_ASSERT_EQUAL((int) strlen(line), length);
    CU_ASSERT_EQUAL(line[length - 1], '\n');
    CU_ASSERT_EQUAL(strncmp(line, "result c4 error xxx", 19), 0);

    /* Tiny buffers, with a guard byte after each */
    char small[8];
    memset(small, '#', sizeof(small));
    length = guac_ipmi_status_format_power(small, 7, GUAC_IPMI_POWER_STATE_ON);
    CU_ASSERT_EQUAL(length, 6);
    CU_ASSERT_STRING_EQUAL(small, "power\n");
    CU_ASSERT_EQUAL(small[7], '#');

    length = guac_ipmi_status_format_version(small, 2);
    CU_ASSERT_EQUAL(length, 1);
    CU_ASSERT_STRING_EQUAL(small, "\n");

    length = guac_ipmi_status_format_version(small, 1);
    CU_ASSERT_EQUAL(length, 0);
    CU_ASSERT_STRING_EQUAL(small, "");

}
