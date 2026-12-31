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
 * Verifies that mouse reports use one-based cell coordinates, that Shift
 * during a drag cannot strand a pressed button, and that disabling tracking
 * restores local handling. Checks both legacy and SGR encodings.
 */
void test_terminal__mouse(void) {

    /* Create a terminal and capture reports sent to its input pipe. */
    guac_client* client = guac_client_alloc();
    guac_user* user = guac_user_alloc();
    user->client = client;
    user->socket = guac_socket_alloc();
    guac_terminal_options* options = guac_terminal_options_create(640, 480, 96);
    guac_terminal* term = guac_terminal_create(client, options);
    CU_ASSERT_PTR_NOT_NULL_FATAL(term);
    guac_terminal_start(term);

    int fd = term->stdin_pipe_fd[0];
    CU_ASSERT_NOT_EQUAL_FATAL(fcntl(fd, F_SETFL, O_NONBLOCK), -1);
    int x = term->display->margin + 1;
    int y = x;
    int next = x + term->display->char_width;
    int left = GUAC_CLIENT_MOUSE_LEFT;

    /* Drag across cells with SGR tracking, then release while Shift is held. */
    char tracking[] = "\x1B[?1002;1006h";
    guac_terminal_write(term, tracking, strlen(tracking));
    guac_terminal_send_mouse(term, user, next, y, 0);
    guac_terminal_send_mouse(term, user, x, y, left);
    guac_terminal_send_mouse(term, user, next, y, left);
    term->mod_shift = true;
    guac_terminal_send_mouse(term, user, next, y, 0);
    /* Shift keeps scrolling local, while an unmodified wheel is reported. */
    guac_terminal_send_mouse(term, user, x, y, GUAC_CLIENT_MOUSE_SCROLL_UP);
    guac_terminal_send_mouse(term, user, x, y, 0);
    term->mod_shift = false;
    guac_terminal_send_mouse(term, user, x, y, GUAC_CLIENT_MOUSE_SCROLL_DOWN);
    guac_terminal_send_mouse(term, user, x, y, 0);

    /* Legacy normal tracking reports presses and releases, but not motion. */
    char legacy[] = "\x1B[?1002;1006l\x1B[?1000h";
    guac_terminal_write(term, legacy, strlen(legacy));
    guac_terminal_send_mouse(term, user, x, y, left);
    guac_terminal_send_mouse(term, user, next, y, left);
    guac_terminal_send_mouse(term, user, x, y, 0);

    /* Any-event tracking reports movement without a pressed button. */
    char motion[] = "\x1B[?1000l\x1B[?1003;1006h";
    guac_terminal_write(term, motion, strlen(motion));
    guac_terminal_send_mouse(term, user, next, y, 0);
    /* Disabling tracking returns mouse events to local handling. */
    char stop[] = "\x1B[?1003l";
    guac_terminal_write(term, stop, strlen(stop));
    guac_terminal_send_mouse(term, user, x, y, 0);

    /* Check the complete sequence of coordinates, modifiers, and events. */
    char expected[] = "\x1B[<0;1;1M\x1B[<32;2;1M\x1B[<4;2;1m"
                      "\x1B[<65;1;1M\x1B[M !!\x1B[M#!!\x1B[<35;2;1M";
    char actual[128] = {0};
    CU_ASSERT_EQUAL(read(fd, actual, sizeof(actual) - 1), strlen(expected));
    CU_ASSERT_STRING_EQUAL(actual, expected);

    guac_client_stop(client);
    guac_terminal_free(term);
    guac_socket_free(user->socket);
    guac_user_free(user);
    guac_client_free(client);

}
