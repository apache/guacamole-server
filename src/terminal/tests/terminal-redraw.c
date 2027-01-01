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
 * Verifies that output below the viewport leaves visible scrollback intact
 * and that narrowing the terminal clips older rows at the right edge.
 */
void test_terminal__scrollback_redraw(void) {

    guac_client* client = guac_client_alloc();
    guac_terminal_options* options = guac_terminal_options_create(640, 320, 96);
    guac_terminal* term = guac_terminal_create(client, options);
    guac_mem_free(options);
    CU_ASSERT_PTR_NOT_NULL_FATAL(term);

    /* Give each row a distinct first character and a distant final column. */
    guac_terminal_lock(term);
    int last = term->term_height - 1;
    for (int i = 0; i < 3 * term->term_height; i++) {
        guac_terminal_set(term, last, 0, 'A' + i % 26);
        guac_terminal_set(term, last, term->term_width - 1, 'Z');
        guac_terminal_scroll_up(term, 0, last, 1);
    }
    guac_terminal_unlock(term);

    /* Compare a jump into wider history with a full redraw. */
    guac_terminal_resize(term, 320, 320);
    guac_terminal_lock(term);
    guac_terminal_scroll_display_up(term, term->term_height + 1);
    guac_terminal_display_flush_operations(term->display);
    guac_common_surface* surface = term->display->display_surface;
    size_t size = (size_t) surface->stride * surface->height;
    void* pixels = guac_mem_alloc(size);
    memcpy(pixels, surface->buffer, size);
    guac_terminal_redraw_default_layer(term);
    guac_terminal_display_flush_operations(term->display);
    CU_ASSERT_EQUAL(memcmp(pixels, surface->buffer, size), 0);

    /* Both full and partial scrolling take place below the visible rows. */
    int offset = term->scroll_offset;
    guac_terminal_scroll_up(term, 0, last, 1);
    CU_ASSERT_EQUAL(term->scroll_offset, offset + 1);
    guac_terminal_scroll_up(term, 1, last - 1, 1);
    guac_terminal_display_flush_operations(term->display);
    CU_ASSERT_EQUAL(memcmp(pixels, surface->buffer, size), 0);

    /* Once the oldest row expires, advance to the next retained row. */
    term->requested_scrollback = term->scroll_offset + term->term_height;
    guac_terminal_scroll_up(term, 0, last, 1);
    CU_ASSERT_EQUAL(term->scroll_offset, offset + 1);
    guac_terminal_display_flush_operations(term->display);
    CU_ASSERT_NOT_EQUAL(memcmp(pixels, surface->buffer, size), 0);
    memcpy(pixels, surface->buffer, size);
    guac_terminal_redraw_default_layer(term);
    guac_terminal_display_flush_operations(term->display);
    CU_ASSERT_EQUAL(memcmp(pixels, surface->buffer, size), 0);

    guac_mem_free(pixels);
    guac_terminal_unlock(term);
    guac_client_stop(client);
    guac_terminal_free(term);
    guac_client_free(client);

}
