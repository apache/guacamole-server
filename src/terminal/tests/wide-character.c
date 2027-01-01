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

#include "terminal/terminal-priv.h"

#include <CUnit/CUnit.h>
#include <guacamole/mem.h>
#include <string.h>

/**
 * Checks that drawing a wide character cancels a pending write to its
 * second cell without discarding the next independent character.
 */
void test_terminal__wide_character(void) {

    guac_terminal_operation operations[3] = {0};
    guac_terminal_display display = {
        .width = 3,
        .height = 1,
        .operations = operations
    };

    /* Queue text and overwrite the first two cells before flushing. */
    guac_terminal_char letter = { .value = 'b', .width = 1 };
    guac_terminal_char wide = { .value = 0x2705, .width = 2 };
    guac_terminal_display_set_columns(&display, 0, 0, 2, &letter);
    guac_terminal_display_set_columns(&display, 0, 0, 1, &wide);

    CU_ASSERT_EQUAL(operations[0].type, GUAC_CHAR_SET);
    CU_ASSERT_EQUAL(operations[0].character.value, wide.value);
    CU_ASSERT_EQUAL(operations[1].type, GUAC_CHAR_NOP);
    CU_ASSERT_EQUAL(operations[2].type, GUAC_CHAR_SET);
    CU_ASSERT_EQUAL(operations[2].character.value, letter.value);

}
