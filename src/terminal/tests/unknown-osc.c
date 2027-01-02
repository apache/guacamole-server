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
#include "terminal/terminal-handlers.h"

#include <CUnit/CUnit.h>

/**
 * Verifies that literal backslashes in unsupported OSC strings do not
 * expose the remaining payload and that split terminators are tracked
 * independently for each terminal.
 */
void test_terminal__unknown_osc(void) {

    guac_terminal a = {0};
    guac_terminal b = {0};

    /* Enter an unsupported OSC through the normal operation parser. */
    guac_terminal_osc(&a, '9');
    guac_terminal_osc(&a, ';');
    CU_ASSERT_TRUE_FATAL(a.char_handler == guac_terminal_unknown_osc);

    /* A bare backslash in a path must not resume normal output. */
    a.char_handler(&a, '\\');
    CU_ASSERT_TRUE_FATAL(a.char_handler == guac_terminal_unknown_osc);

    /* Split ESC and backslash across reads and interleave another terminal. */
    a.char_handler(&a, 0x1B);
    guac_terminal_unknown_osc(&b, '\\');
    CU_ASSERT_TRUE_FATAL(b.char_handler == guac_terminal_unknown_osc);
    a.char_handler(&a, '\\');
    CU_ASSERT_TRUE(a.char_handler == guac_terminal_echo);

    /* An unrelated escape within the payload must not end the string. */
    b.char_handler(&b, 0x1B);
    b.char_handler(&b, 'x');
    CU_ASSERT_TRUE_FATAL(b.char_handler == guac_terminal_unknown_osc);
    b.char_handler(&b, 0x07);
    CU_ASSERT_TRUE(b.char_handler == guac_terminal_echo);

    /* Accept an eight-bit string terminator, including after ESC. */
    guac_terminal_unknown_osc(&a, 0x1B);
    a.char_handler(&a, 0x9C);
    CU_ASSERT_TRUE(a.char_handler == guac_terminal_echo);

}
