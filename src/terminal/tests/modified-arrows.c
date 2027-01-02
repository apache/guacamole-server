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
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

/**
 * Verifies that Alt contributes only its modifier bit to arrow sequences.
 * Includes keypad arrows, multiple modifiers, and an ordinary Alt shortcut.
 */
void test_terminal__modified_arrows(void) {

    guac_terminal term = {0};
    term.started = true;
    term.current_cursor = GUAC_TERMINAL_CURSOR_BLANK;
    CU_ASSERT_EQUAL_FATAL(pipe(term.stdin_pipe_fd), 0);
    CU_ASSERT_NOT_EQUAL_FATAL(fcntl(term.stdin_pipe_fd[0], F_SETFL, O_NONBLOCK), -1);
    pthread_mutex_init(&term.lock, NULL);

    /* Shift+Left followed by Alt+Shift+Right. */
    guac_terminal_send_key(&term, 0xFFE1, 1);
    guac_terminal_send_key(&term, GUAC_TERMINAL_KEY_LEFT, 1);
    guac_terminal_send_key(&term, 0xFFE9, 1);
    guac_terminal_send_key(&term, GUAC_TERMINAL_KEY_RIGHT, 1);
    guac_terminal_send_key(&term, 0xFFE1, 0);

    /* Alt+Up and Ctrl+Alt+Down on the numeric keypad. */
    guac_terminal_send_key(&term, GUAC_TERMINAL_KEY_KP_UP, 1);
    guac_terminal_send_key(&term, 0xFFE3, 1);
    guac_terminal_send_key(&term, GUAC_TERMINAL_KEY_KP_DOWN, 1);
    guac_terminal_send_key(&term, 0xFFE3, 0);

    /* Alt still prefixes printable keys with ESC. */
    guac_terminal_send_key(&term, 'x', 1);
    guac_terminal_send_key(&term, 0xFFE9, 0);
    guac_terminal_send_key(&term, GUAC_TERMINAL_KEY_LEFT, 1);

    char bytes[128] = {0};
    const char expected[] = "\x1B[1;2D\x1B[1;4C\x1B[1;3A\x1B[1;7B\x1Bx\x1B[D";
    CU_ASSERT_EQUAL(read(term.stdin_pipe_fd[0], bytes, sizeof(bytes) - 1), sizeof(expected) - 1);
    CU_ASSERT_STRING_EQUAL(bytes, expected);

    pthread_mutex_destroy(&term.lock);
    close(term.stdin_pipe_fd[0]);
    close(term.stdin_pipe_fd[1]);

}
