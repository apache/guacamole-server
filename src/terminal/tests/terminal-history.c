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
#include <guacamole/stream.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

/**
 * Verifies that only a sole owner can navigate the shared viewport. Invalid
 * row identifiers and requests made with copying disabled must leave it in
 * place. The target lies behind the live display after a ring buffer wrap.
 */
void test_terminal__history(void) {

    guac_client* client = guac_client_alloc();
    guac_user* user = guac_user_alloc();
    user->client = client;
    FILE* output = tmpfile();
    CU_ASSERT_PTR_NOT_NULL_FATAL(output);
    user->socket = guac_socket_open(dup(fileno(output)));
    guac_terminal_options* options = guac_terminal_options_create(640, 480, 96);
    options->max_scrollback = 100;
    guac_terminal* term = guac_terminal_create(client, options);
    guac_mem_free(options);
    CU_ASSERT_PTR_NOT_NULL_FATAL(term);
    guac_terminal_start(term);

    /* Write enough lines to rotate through the entire scrollback. */
    for (int i = 0; i < 200; i++)
        guac_terminal_write(term, "test\r\n", 6);

    /* Reading the visible screen must leave the viewport unchanged. */
    guac_stream request = {.index = 4};
    CU_ASSERT_EQUAL(guac_terminal_history(term, user, &request,
            "terminal-screen"), 0);
    CU_ASSERT_EQUAL(term->scroll_offset, 0);

    /* Verify that a text stream was returned to the requesting user. */
    char response[256] = {0};
    CU_ASSERT_FATAL(pread(fileno(output), response,
            sizeof(response) - 1, 0) > 0);
    CU_ASSERT_PTR_NOT_NULL(strstr(response, "15.terminal-screen;"));
    CU_ASSERT_PTR_NOT_NULL(strstr(response, "4.blob,"));

    /* A non-owner may read text but cannot move the viewport. */
    char name[64];
    snprintf(name, sizeof(name), "terminal-find:%u", term->history_origin - 30);
    CU_ASSERT_EQUAL(guac_terminal_history(term, user, &request, name), 0);
    CU_ASSERT_EQUAL(term->scroll_offset, 0);

    /* A sole owner can center a retained row. */
    user->owner = 1;
    CU_ASSERT_EQUAL(guac_terminal_history(term, user, &request, name), 0);
    int offset = 30 + term->term_height / 2;
    CU_ASSERT_EQUAL(term->scroll_offset, offset);

    /* Disabled copying also blocks row navigation. */
    snprintf(name, sizeof(name), "terminal-find:%u", term->history_origin);
    term->disable_copy = true;
    CU_ASSERT_EQUAL(guac_terminal_history(term, user, &request, name), 0);
    CU_ASSERT_EQUAL(term->scroll_offset, offset);

    /* Reject a row outside the unsigned 32-bit range. */
    term->disable_copy = false;
    CU_ASSERT_EQUAL(guac_terminal_history(term, user, &request,
            "terminal-find:4294967296"), 0);
    CU_ASSERT_EQUAL(term->scroll_offset, offset);
    CU_ASSERT_EQUAL(guac_terminal_history(term, user, &request, name), 0);
    CU_ASSERT_EQUAL(term->scroll_offset, term->term_height / 2);

    guac_client_stop(client);
    guac_terminal_free(term);
    guac_socket_free(user->socket);
    fclose(output);
    guac_user_free(user);
    guac_client_free(client);

}
