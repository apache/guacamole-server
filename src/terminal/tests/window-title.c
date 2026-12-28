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

#include <guacamole/client.h>
#include <guacamole/socket.h>
#include <CUnit/CUnit.h>
#include <string.h>

/**
 * Appends bytes written to the test socket to the buffer used to compare
 * the resulting Guacamole name instructions. The buffer is kept
 * null-terminated across writes.
 *
 * @param socket
 *     The socket whose data member points to a 128-byte buffer containing
 *     the null-terminated output captured so far.
 *
 * @param buf
 *     The bytes to append to the captured output.
 *
 * @param count
 *     The number of bytes to append from buf.
 *
 * @return
 *     The number of bytes appended, or -1 if the buffer lacks space for
 *     the entire write and its terminating null byte.
 */
static ssize_t capture(guac_socket* socket, const void* buf, size_t count) {
    char* output = socket->data;
    size_t offset = strlen(output);
    if (offset + count >= 128)
        return -1;
    memcpy(output + offset, buf, count);
    output[offset + count] = '\0';
    return count;
}

/**
 * Verifies that a literal backslash is preserved in an OSC window title
 * and that interleaved input from another terminal does not affect a
 * pending ESC followed by a backslash. Checks that BEL, C1 ST, and the
 * two-byte string terminator each complete exactly one title, and that
 * an ESC followed by '[' switches to CSI parsing instead.
 */
void test_terminal__window_title(void) {
    guac_client client = {0};
    guac_terminal a = {0}, b = {0};
    char output[128] = {0};
    client.socket = guac_socket_alloc();
    client.socket->write_handler = capture;
    client.socket->data = output;
    a.client = b.client = &client;
    a.char_handler = b.char_handler = guac_terminal_window_title;

    const char* path = "C:\\dir";
    while (*path)
        guac_terminal_window_title(&a, *path++);
    CU_ASSERT_STRING_EQUAL(output, "");
    guac_terminal_window_title(&a, 0x1B);
    guac_terminal_window_title(&b, 'B');
    guac_terminal_window_title(&b, 0x07);
    guac_terminal_window_title(&a, '\\');
    guac_terminal_window_title(&b, 'C');
    guac_terminal_window_title(&b, 0x9C);
    CU_ASSERT_STRING_EQUAL(output, "4.name,1.B;4.name,6.C:\\dir;4.name,1.C;");
    CU_ASSERT_TRUE(a.char_handler == guac_terminal_echo);

    guac_terminal_window_title(&a, 0x1B);
    guac_terminal_window_title(&a, '[');
    CU_ASSERT_TRUE(a.char_handler == guac_terminal_csi);
    guac_socket_free(client.socket);
}
