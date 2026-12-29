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

#include <CUnit/CUnit.h>
#include <guacamole/parser.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/stream.h>

#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/**
 * The index of the stream that carries the body of the multi-blob test.
 */
#define TEST_BODY_STREAM_INDEX 7

/**
 * The mimetype announced by the multi-blob test.
 */
#define TEST_BODY_MIMETYPE "application/octet-stream"

/**
 * The challenge id announced by the multi-blob test. It holds characters of
 * two and three bytes in UTF-8, each of which the length prefix of the
 * instruction counts as one character.
 */
#define TEST_MULTIBYTE_CHALLENGE_ID "challenge-\xC3\xA9-\xE2\x82\xAC"

/**
 * The number of full blobs in the body of the multi-blob test.
 */
#define TEST_FULL_BLOB_COUNT 3

/**
 * The number of bytes in the partial blob that ends the body of the
 * multi-blob test.
 */
#define TEST_PARTIAL_BLOB_LENGTH 17

/**
 * The number of blobs that carry the body of the multi-blob test: every full
 * blob, then the partial one.
 */
#define TEST_BLOB_COUNT (TEST_FULL_BLOB_COUNT + 1)

/**
 * The number of bytes in the body of the multi-blob test, more than one blob
 * and more than one instruction can carry.
 */
#define TEST_BODY_LENGTH \
    (TEST_FULL_BLOB_COUNT * GUAC_PROTOCOL_BLOB_MAX_LENGTH \
     + TEST_PARTIAL_BLOB_LENGTH)

/**
 * How long the multi-blob test waits for each instruction, in microseconds.
 */
#define TEST_READ_TIMEOUT 5000000

/**
 * Reads everything available from the given file descriptor into a
 * heap-allocated buffer. The buffer grows geometrically as needed.
 * Closes the file descriptor before returning.
 *
 * @param fd
 *     The file descriptor to read from.
 *
 * @param out_len
 *     Out parameter that receives the number of bytes read.
 *
 * @return
 *     A heap-allocated buffer containing the bytes read. The caller
 *     takes ownership and must free the buffer.
 */
static char* read_all(int fd, int* out_len) {

    int capacity = 4096;
    char* buffer = malloc(capacity);
    int offset = 0;
    int numread;

    while ((numread = read(fd, buffer + offset, capacity - offset)) > 0) {
        offset += numread;
        if (offset == capacity) {
            capacity *= 2;
            buffer = realloc(buffer, capacity);
        }
    }

    close(fd);
    *out_len = offset;
    return buffer;

}

/**
 * Runs the given sender inside a forked child process, writing to
 * write_fd, then reads everything from read_fd in the parent and asserts
 * equality against the expected bytes.
 *
 * @param sender
 *     The function the child process invokes to write its bytes to
 *     write_fd.
 *
 * @param write_fd
 *     The file descriptor the sender should write to. Closed in the
 *     parent before reading.
 *
 * @param read_fd
 *     The file descriptor the parent reads from. Closed in the child
 *     before sending.
 *
 * @param expected
 *     The byte sequence expected to be received on read_fd.
 *
 * @param expected_len
 *     The length of the expected byte sequence.
 */
static void run_sender_check(void (*sender)(int), int write_fd, int read_fd,
        const char* expected, int expected_len) {

    int childpid;
    CU_ASSERT_NOT_EQUAL_FATAL((childpid = fork()), -1);

    if (childpid == 0) {
        close(read_fd);
        sender(write_fd);
        _exit(0);
    }

    close(write_fd);

    int len;
    char* buffer = read_all(read_fd, &len);

    int status;
    waitpid(childpid, &status, 0);

    CU_ASSERT_EQUAL(len, expected_len);
    if (len == expected_len)
        CU_ASSERT_EQUAL(memcmp(buffer, expected, expected_len), 0);

    free(buffer);

}

/**
 * Sender for the auth-challenge test. Emits a single
 * guac_protocol_send_auth_challenge with a synthetic UUID-shaped
 * challenge id and a WebAuthn create mimetype, then flushes the socket
 * so the parent process can read the bytes.
 *
 * @param fd
 *     The file descriptor to write the wire bytes to.
 */
static void write_auth_challenge(int fd) {

    guac_socket* socket = guac_socket_open(fd);
    if (socket == NULL)
        return;

    guac_stream stream = { .index = 7 };
    guac_protocol_send_auth_challenge(socket, &stream,
            "application/x-webauthn-create+json",
            "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa");
    guac_socket_flush(socket);

    guac_socket_free(socket);

}

/**
 * Verifies that guac_protocol_send_auth_challenge emits the expected wire
 * form announcing a stream carrying the challenge body.
 */
void test_protocol__send_auth_challenge(void) {

    int fd[2];
    CU_ASSERT_EQUAL_FATAL(pipe(fd), 0);

    const char expected[] =
        "14.auth-challenge,1.7,34.application/x-webauthn-create+json,"
        "36.aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa;";

    run_sender_check(write_auth_challenge, fd[1], fd[0],
            expected, sizeof(expected) - 1);

}

/**
 * Sends a whole exchange the way a consumer of auth-challenge does: the
 * auth-challenge, the body as blobs from guac_protocol_send_blobs(), then the
 * end of the stream.
 *
 * @param fd
 *     The file descriptor to write the wire bytes to.
 *
 * @param body
 *     The body to send, TEST_BODY_LENGTH bytes long.
 */
static void write_multi_blob_challenge(int fd, const unsigned char* body) {

    guac_socket* socket = guac_socket_open(fd);
    if (socket == NULL)
        return;

    guac_stream stream = { .index = TEST_BODY_STREAM_INDEX };
    guac_protocol_send_auth_challenge(socket, &stream, TEST_BODY_MIMETYPE,
            TEST_MULTIBYTE_CHALLENGE_ID);
    guac_protocol_send_blobs(socket, &stream, body, TEST_BODY_LENGTH);
    guac_protocol_send_end(socket, &stream);
    guac_socket_flush(socket);

    guac_socket_free(socket);

}

/**
 * Verifies that a body larger than one blob and one instruction reaches the
 * peer whole: the auth-challenge, one blob per GUAC_PROTOCOL_BLOB_MAX_LENGTH
 * bytes of body and the end arrive in that order on the announced stream,
 * the blobs decode to the bytes sent, and the multibyte challenge id arrives
 * intact.
 */
void test_protocol__send_auth_challenge_multi_blob_body(void) {

    CU_ASSERT_TRUE_FATAL(TEST_BODY_LENGTH > GUAC_INSTRUCTION_MAX_LENGTH);

    unsigned char* body = malloc(TEST_BODY_LENGTH);
    unsigned char* received = malloc(TEST_BODY_LENGTH);
    CU_ASSERT_PTR_NOT_NULL_FATAL(body);
    CU_ASSERT_PTR_NOT_NULL_FATAL(received);

    for (int i = 0; i < TEST_BODY_LENGTH; i++)
        body[i] = (unsigned char) i;

    int fd[2];
    CU_ASSERT_EQUAL_FATAL(pipe(fd), 0);

    int childpid;
    CU_ASSERT_NOT_EQUAL_FATAL((childpid = fork()), -1);

    if (childpid == 0) {
        close(fd[0]);
        write_multi_blob_challenge(fd[1], body);
        _exit(0);
    }

    close(fd[1]);

    guac_socket* socket = guac_socket_open(fd[0]);
    guac_parser* parser = guac_parser_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(socket);
    CU_ASSERT_PTR_NOT_NULL_FATAL(parser);

    int instructions = 0;
    int received_length = 0;
    while (guac_parser_read(parser, socket, TEST_READ_TIMEOUT) == 0) {

        /* The auth-challenge comes first, then the blobs, then the end */
        const char* expected_opcode = "blob";
        if (instructions == 0)
            expected_opcode = "auth-challenge";
        else if (instructions == TEST_BLOB_COUNT + 1)
            expected_opcode = "end";

        CU_ASSERT_STRING_EQUAL(parser->opcode, expected_opcode);
        instructions++;

        /* Each of them names the stream first */
        CU_ASSERT_TRUE(parser->argc >= 1);
        if (parser->argc < 1)
            continue;

        CU_ASSERT_EQUAL(atoi(parser->argv[0]), TEST_BODY_STREAM_INDEX);

        if (strcmp(parser->opcode, "auth-challenge") == 0) {
            CU_ASSERT_EQUAL(parser->argc, 3);
            if (parser->argc == 3) {
                CU_ASSERT_STRING_EQUAL(parser->argv[1], TEST_BODY_MIMETYPE);
                CU_ASSERT_STRING_EQUAL(parser->argv[2],
                        TEST_MULTIBYTE_CHALLENGE_ID);
            }
        }

        /* Reassemble the body from the decoded blobs */
        else if (strcmp(parser->opcode, "blob") == 0 && parser->argc == 2) {
            int length = guac_protocol_decode_base64(parser->argv[1]);
            if (received_length + length <= TEST_BODY_LENGTH)
                memcpy(received + received_length, parser->argv[1], length);
            received_length += length;
        }

    }

    int status;
    waitpid(childpid, &status, 0);
    CU_ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

    guac_parser_free(parser);
    guac_socket_free(socket);

    CU_ASSERT_EQUAL(instructions, TEST_BLOB_COUNT + 2);
    CU_ASSERT_EQUAL(received_length, TEST_BODY_LENGTH);
    if (received_length == TEST_BODY_LENGTH)
        CU_ASSERT_EQUAL(memcmp(received, body, TEST_BODY_LENGTH), 0);

    free(received);
    free(body);

}
