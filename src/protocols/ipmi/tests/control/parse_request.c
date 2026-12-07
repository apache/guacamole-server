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
 * Parses the given line, asserting that it is a valid request with the given
 * id and action.
 *
 * @param line
 *     The line to parse.
 *
 * @param expected_id
 *     The id the line must carry.
 *
 * @param expected_action
 *     The action the line must request.
 */
static void test_parse_valid(const char* line, const char* expected_id,
        guac_ipmi_action expected_action) {

    char id[GUAC_IPMI_CONTROL_ID_LENGTH + 1];
    guac_ipmi_action action;

    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request(line, id, sizeof(id),
                &action), GUAC_IPMI_REQUEST_OK);
    CU_ASSERT_STRING_EQUAL(id, expected_id);
    CU_ASSERT_EQUAL(action, expected_action);

}

/**
 * Parses the given line, asserting that it is malformed and that no id is
 * returned.
 *
 * @param line
 *     The line to parse.
 */
static void test_parse_malformed(const char* line) {

    char id[GUAC_IPMI_CONTROL_ID_LENGTH + 1];
    guac_ipmi_action action;

    strcpy(id, "stale");
    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request(line, id, sizeof(id),
                &action), GUAC_IPMI_REQUEST_MALFORMED);
    CU_ASSERT_STRING_EQUAL(id, "");

}

/**
 * Verifies that every action is recognized, with ids of every allowed
 * character class and length.
 */
void test_parse_request__valid(void) {
    test_parse_valid("c0 power-on", "c0", GUAC_IPMI_ACTION_POWER_ON);
    test_parse_valid("c1 power-off", "c1", GUAC_IPMI_ACTION_POWER_OFF);
    test_parse_valid("C2 power-cycle", "C2", GUAC_IPMI_ACTION_POWER_CYCLE);
    test_parse_valid("3 hard-reset", "3", GUAC_IPMI_ACTION_HARD_RESET);
    test_parse_valid("a-b soft-shutdown", "a-b",
            GUAC_IPMI_ACTION_SOFT_SHUTDOWN);
    test_parse_valid("x diagnostic-interrupt", "x",
            GUAC_IPMI_ACTION_DIAGNOSTIC_INTERRUPT);
    test_parse_valid("id identify", "id", GUAC_IPMI_ACTION_IDENTIFY);
    test_parse_valid("-- refresh-status", "--",
            GUAC_IPMI_ACTION_REFRESH_STATUS);
    test_parse_valid("q read-sel", "q", GUAC_IPMI_ACTION_READ_SEL);
    test_parse_valid("z break", "z", GUAC_IPMI_ACTION_BREAK);
    test_parse_valid("0123456789abcdef refresh-status", "0123456789abcdef",
            GUAC_IPMI_ACTION_REFRESH_STATUS);
}

/**
 * Verifies that an unrecognized action is reported as such, with the id
 * still returned so that the error can be correlated. Matching is exact and
 * case-sensitive.
 */
void test_parse_request__unknown_action(void) {

    const char* lines[] = {
        "c1 reboot",
        "c1 Power-On",
        "c1 power-onx",
        "c1 power",
        "c1 refresh-status\r"
    };

    for (int i = 0; i < (int) (sizeof(lines) / sizeof(lines[0])); i++) {
        char id[GUAC_IPMI_CONTROL_ID_LENGTH + 1];
        guac_ipmi_action action;
        CU_ASSERT_EQUAL(guac_ipmi_control_parse_request(lines[i], id,
                    sizeof(id), &action), GUAC_IPMI_REQUEST_UNKNOWN_ACTION);
        CU_ASSERT_STRING_EQUAL(id, "c1");
    }

}

/**
 * Verifies that an argument to an action which takes none is reported, with
 * the id and action still returned.
 */
void test_parse_request__unexpected_argument(void) {

    char id[GUAC_IPMI_CONTROL_ID_LENGTH + 1];
    guac_ipmi_action action;

    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request("c7 identify 30", id,
                sizeof(id), &action), GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT);
    CU_ASSERT_STRING_EQUAL(id, "c7");
    CU_ASSERT_EQUAL(action, GUAC_IPMI_ACTION_IDENTIFY);

    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request("c8 break ", id,
                sizeof(id), &action), GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT);
    CU_ASSERT_STRING_EQUAL(id, "c8");

}

/**
 * Verifies that ids containing characters outside ALPHA / DIGIT / "-", or
 * longer than 16 characters, are refused.
 */
void test_parse_request__bad_id(void) {
    test_parse_malformed("c_1 power-on");
    test_parse_malformed("c.1 power-on");
    test_parse_malformed("c\t1 power-on");
    test_parse_malformed("\xc3\xa9 power-on");
    test_parse_malformed("0123456789abcdefg refresh-status");
}

/**
 * Verifies that lines without an id, or without an action, are refused.
 */
void test_parse_request__missing_id(void) {
    test_parse_malformed("");
    test_parse_malformed(" refresh-status");
    test_parse_malformed("refresh-status");
    test_parse_malformed("c1");
    test_parse_malformed("c1 ");
    test_parse_malformed("c1  power-on");
}

/**
 * Verifies that a line longer than GUAC_IPMI_CONTROL_LINE_LENGTH is refused,
 * even if it would otherwise be valid, while a line of exactly that length is
 * parsed.
 */
void test_parse_request__oversized(void) {

    char line[GUAC_IPMI_CONTROL_LINE_LENGTH + 2];
    char id[GUAC_IPMI_CONTROL_ID_LENGTH + 1];
    guac_ipmi_action action;

    /* "c1 identify " followed by an argument filling the line */
    strcpy(line, "c1 identify ");
    size_t prefix = strlen(line);
    memset(line + prefix, 'a', GUAC_IPMI_CONTROL_LINE_LENGTH - prefix);
    line[GUAC_IPMI_CONTROL_LINE_LENGTH] = '\0';

    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request(line, id, sizeof(id),
                &action), GUAC_IPMI_REQUEST_UNEXPECTED_ARGUMENT);

    /* One byte more */
    line[GUAC_IPMI_CONTROL_LINE_LENGTH] = 'a';
    line[GUAC_IPMI_CONTROL_LINE_LENGTH + 1] = '\0';
    test_parse_malformed(line);

}

/**
 * Verifies that an id buffer too small for the id refuses the request rather
 * than truncating the id.
 */
void test_parse_request__small_id_buffer(void) {

    char id[3];
    guac_ipmi_action action;

    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request("c1 break", id,
                sizeof(id), &action), GUAC_IPMI_REQUEST_OK);
    CU_ASSERT_STRING_EQUAL(id, "c1");

    CU_ASSERT_EQUAL(guac_ipmi_control_parse_request("c12 break", id,
                sizeof(id), &action), GUAC_IPMI_REQUEST_MALFORMED);
    CU_ASSERT_STRING_EQUAL(id, "");

}
