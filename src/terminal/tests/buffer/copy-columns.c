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


#include "terminal/buffer.h"

#include <CUnit/CUnit.h>
#include <stddef.h>
#include <string.h>

/**
 * Allocates a buffer containing a single row with the given text.
 *
 * @param text
 *     The null-terminated text to store in the buffer row.
 *
 * @return
 *     A newly-allocated terminal buffer containing the given text. The caller
 *     must free this buffer with guac_terminal_buffer_free().
 */
static guac_terminal_buffer* create_buffer(const char* text) {

    guac_terminal_char character = { .value = ' ', .width = 1 };
    guac_terminal_buffer* buffer = guac_terminal_buffer_alloc(1, &character);

    for (int i = 0; text[i] != '\0'; i++) {
        character.value = text[i];
        guac_terminal_buffer_set_columns(buffer, 0, i, i, &character);
    }

    return buffer;

}

/**
 * Verifies the contents and length of the first row of the given buffer.
 *
 * @param buffer
 *     The terminal buffer whose first row should be checked.
 *
 * @param expected
 *     The null-terminated text expected in the first row of the buffer.
 */
static void assert_row(guac_terminal_buffer* buffer, const char* expected) {

    guac_terminal_char* characters;
    unsigned int length = guac_terminal_buffer_get_columns(buffer,
            &characters, NULL, 0);

    CU_ASSERT_EQUAL(length, strlen(expected));
    for (unsigned int i = 0; i < length && i < strlen(expected); i++) {
        CU_ASSERT_EQUAL(characters[i].value, expected[i]);
        CU_ASSERT_EQUAL(characters[i].width, 1);
    }

}

/**
 * Verifies that negative offsets copy characters to the left, including when
 * part of the source range must be clamped to keep destinations within bounds.
 */
void test_buffer__copy_columns_left(void) {

    guac_terminal_buffer* buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 2, 7, -2);
    assert_row(buffer, "CDEFGHGH");
    guac_terminal_buffer_free(buffer);

    buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 0, 7, -2);
    assert_row(buffer, "CDEFGHGH");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that positive offsets copy characters to the right.
 */
void test_buffer__copy_columns_right(void) {

    guac_terminal_buffer* buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 0, 5, 2);
    assert_row(buffer, "ABABCDEF");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that copies with zero offset preserve the row contents.
 */
void test_buffer__copy_columns_zero(void) {

    guac_terminal_buffer* buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 0, 7, 0);
    assert_row(buffer, "ABCDEFGH");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that a row is expanded as necessary to fit a copy to the right.
 */
void test_buffer__copy_columns_expand(void) {

    guac_terminal_buffer* buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 0, 7, 2);
    assert_row(buffer, "ABABCDEFGH");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that copies are allowed when just one source column has a valid
 * destination, for both positive and negative offsets.
 */
void test_buffer__copy_columns_one_column(void) {

    guac_terminal_buffer* buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 7, 7, -7);
    assert_row(buffer, "HBCDEFGH");
    guac_terminal_buffer_free(buffer);

    buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 0, 0, 7);
    assert_row(buffer, "ABCDEFGA");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that copies are ignored when the offset leaves no valid source
 * columns within the row.
 */
void test_buffer__copy_columns_no_destination(void) {

    guac_terminal_buffer* buffer = create_buffer("ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, 7, 7, -8);
    assert_row(buffer, "ABCDEFGH");
    guac_terminal_buffer_copy_columns(buffer, 0, -8, -1, 8);
    assert_row(buffer, "ABCDEFGH");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that DCH on a lazily-grown alternate-screen row does not attempt
 * to fit coordinates to an empty range (99 columns, deleting 60 columns).
 */
void test_buffer__copy_columns_short_row(void) {

    guac_terminal_buffer* buffer = create_buffer("");
    guac_terminal_buffer_copy_columns(buffer, 0, 60, 98, -60);
    assert_row(buffer, "                                       ");
    guac_terminal_buffer_free(buffer);

}

/**
 * Verifies that an empty row is left untouched if no columns are copied.
 */
void test_buffer__copy_columns_empty_row(void) {

    guac_terminal_buffer* buffer = create_buffer("");
    guac_terminal_buffer_copy_columns(buffer, 0, 0, -1, 0);
    assert_row(buffer, "");
    guac_terminal_buffer_free(buffer);

}
