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
#include <fcntl.h>
#include <guacamole/client.h>
#include <guacamole/protocol.h>
#include <guacamole/socket.h>
#include <guacamole/stream.h>
#include <guacamole/string.h>
#include <guacamole/user.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/**
 * The mimetype announced by the exchange tests.
 */
#define TEST_EXCHANGE_MIMETYPE "application/octet-stream"

/**
 * The size of each buffer holding a stream index, a challenge id or a log
 * message as text, terminator included.
 */
#define TEST_TEXT_SIZE 64

/**
 * The size of the buffer holding one blob of body as base64, terminator
 * included.
 */
#define TEST_BLOB_BASE64_SIZE \
    (((GUAC_PROTOCOL_BLOB_MAX_LENGTH + 2) / 3) * 4 + 1)

/**
 * The number of bytes in a body that fits in one blob.
 */
#define TEST_SHORT_BODY_LENGTH 32

/**
 * The number of bytes in a body that needs four blobs, three full and one
 * partial, and more than one instruction.
 */
#define TEST_LONG_BODY_LENGTH (3 * GUAC_PROTOCOL_BLOB_MAX_LENGTH + 17)

/**
 * The stream index of the first exchange of each test. Further exchanges use
 * the indices after it.
 */
#define TEST_FIRST_INDEX 1

/**
 * The number of stream indices that the successive exchanges of a test cycle
 * over, so that each index is reused.
 */
#define TEST_CYCLED_INDICES 3

/**
 * The number of exchanges in the repeated exchange test, more than the user
 * has streams.
 */
#define TEST_REPEATED_EXCHANGES (2 * GUAC_USER_MAX_STREAMS)

/**
 * The number of whole exchanges that the concurrent exchange test runs while
 * one exchange stays open.
 */
#define TEST_CONCURRENT_EXCHANGES 8

/**
 * The seed of the body of the exchange that the concurrent exchange test
 * holds open, distinct from the seeds of its other exchanges.
 */
#define TEST_HELD_BODY_SEED 128

/**
 * The number of bytes in the body of the exchange that the concurrent exchange
 * test holds open. Half is sent before its other exchanges and half after.
 */
#define TEST_HELD_BODY_LENGTH (2 * TEST_SHORT_BODY_LENGTH)

/**
 * The number of ended exchanges whose challenge ids and bodies a test keeps
 * for checking. Every exchange is counted, kept or not.
 */
#define TEST_MAX_KEPT_EXCHANGES 16

/**
 * State captured by the test auth_response_handler so the test can
 * verify what it was invoked with.
 */
typedef struct auth_capture {

    /**
     * Number of times the capturing handler has been invoked.
     */
    int call_count;

    /**
     * Stream index of the most recent invocation's stream.
     */
    int stream_index;

    /**
     * Mimetype argument of the most recent invocation.
     */
    char mimetype[64];

    /**
     * Challenge id argument of the most recent invocation.
     */
    char challenge_id[64];

} auth_capture;

/**
 * auth_response_handler that copies its arguments into the user's data
 * pointer (assumed to be an auth_capture) so the test can assert them.
 *
 * @param user
 *     The user whose handler is being invoked. user->data is expected
 *     to point at an auth_capture.
 *
 * @param stream
 *     The stream announced by the inbound auth-response.
 *
 * @param mimetype
 *     The mimetype announced by the inbound auth-response.
 *
 * @param challenge_id
 *     The challenge id announced by the inbound auth-response.
 *
 * @return
 *     Zero, always; the capture handler never fails.
 */
static int capture_auth(guac_user* user, guac_stream* stream,
        char* mimetype, char* challenge_id) {
    auth_capture* cap = (auth_capture*) user->data;
    cap->call_count++;
    cap->stream_index = stream->index;
    snprintf(cap->mimetype, sizeof(cap->mimetype), "%s", mimetype);
    snprintf(cap->challenge_id, sizeof(cap->challenge_id), "%s",
            challenge_id);
    return 0;
}

/**
 * Allocates a guac_user attached to the given client, installs
 * capture_auth as the auth_response_handler, and points user->data at
 * the given capture struct so the handler can record its arguments.
 *
 * @param client
 *     The client the new user should be attached to.
 *
 * @param cap
 *     The capture struct that capture_auth will write into.
 *
 * @return
 *     The allocated user. Caller must free via teardown_auth_user.
 */
static guac_user* setup_auth_user(guac_client* client, auth_capture* cap) {

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;
    user->data = cap;
    user->auth_response_handler = capture_auth;

    /* Wire the user's outbound socket to /dev/null so any ack writes do
     * not crash. */
    int devnull = open("/dev/null", O_WRONLY);
    CU_ASSERT_TRUE_FATAL(devnull >= 0);
    user->socket = guac_socket_open(devnull);
    CU_ASSERT_PTR_NOT_NULL_FATAL(user->socket);

    return user;

}

/**
 * Frees a user previously allocated by setup_auth_user, closing its
 * outbound socket first.
 *
 * @param user
 *     The user to free.
 */
static void teardown_auth_user(guac_user* user) {
    guac_socket_free(user->socket);
    user->socket = NULL;
    guac_user_free(user);
}

/**
 * Verifies that an auth-response instruction dispatches to the user's
 * auth_response_handler with the correct arguments.
 */
void test_user__auth_response_dispatch(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    auth_capture cap = { 0 };
    guac_user* user = setup_auth_user(client, &cap);

    char stream_idx[]   = "11";
    char mimetype[]     = "application/x-webauthn-get+json";
    char challenge_id[] = "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb";

    char* argv[] = { stream_idx, mimetype, challenge_id };
    CU_ASSERT_EQUAL(
        guac_user_handle_instruction(user, "auth-response", 3, argv), 0);

    CU_ASSERT_EQUAL(cap.call_count, 1);
    CU_ASSERT_EQUAL(cap.stream_index, 11);
    CU_ASSERT_STRING_EQUAL(cap.mimetype,
            "application/x-webauthn-get+json");
    CU_ASSERT_STRING_EQUAL(cap.challenge_id,
            "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb");

    teardown_auth_user(user);
    guac_client_free(client);

}

/**
 * Verifies that an auth-response instruction with no registered handler
 * does not crash and does not invoke the response handler.
 */
void test_user__auth_response_no_handler(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    auth_capture cap = { 0 };
    guac_user* user = setup_auth_user(client, &cap);
    user->auth_response_handler = NULL;

    char stream_idx[]   = "3";
    char mimetype[]     = "application/x-webauthn-create+json";
    char challenge_id[] = "cccccccc-cccc-4ccc-8ccc-cccccccccccc";

    char* argv[] = { stream_idx, mimetype, challenge_id };
    CU_ASSERT_EQUAL(
        guac_user_handle_instruction(user, "auth-response", 3, argv), 0);

    CU_ASSERT_EQUAL(cap.call_count, 0);

    teardown_auth_user(user);
    guac_client_free(client);

}

/**
 * An exchange that has ended, kept so that the test can check what it
 * received.
 */
typedef struct test_kept_exchange {

    /**
     * The challenge id announced by the auth-response of the exchange.
     */
    char challenge_id[TEST_TEXT_SIZE];

    /**
     * The body reassembled from the blobs of the exchange, owned by this
     * record. NULL if no blob arrived.
     */
    unsigned char* body;

    /**
     * The number of bytes in body.
     */
    int length;

} test_kept_exchange;

/**
 * Everything the exchange handlers of a test have seen, reached through
 * user->data.
 */
typedef struct test_exchanges {

    /**
     * The number of times the auth_response_handler has been invoked.
     */
    int responses;

    /**
     * The number of times the end handler of an exchange has been invoked.
     */
    int ends;

    /**
     * The number of times the free handler of an exchange has been invoked.
     */
    int frees;

    /**
     * The number of free handler invocations that came after the end
     * handler of the same exchange.
     */
    int frees_after_end;

    /**
     * The number of times the user's own blob or end handler has been
     * invoked, which only a stream that no auth-response opened would reach.
     */
    int unopened;

    /**
     * The number of ended exchanges kept in kept_exchanges.
     */
    int kept;

    /**
     * The first TEST_MAX_KEPT_EXCHANGES exchanges to end, in the order they
     * ended.
     */
    test_kept_exchange kept_exchanges[TEST_MAX_KEPT_EXCHANGES];

} test_exchanges;

/**
 * The state of one open exchange, held in the data of its stream.
 */
typedef struct test_exchange {

    /**
     * Everything the exchange handlers of the test have seen.
     */
    test_exchanges* exchanges;

    /**
     * The challenge id announced by the auth-response of this exchange.
     */
    char challenge_id[TEST_TEXT_SIZE];

    /**
     * The body received so far. NULL until the first blob arrives, and once
     * the end handler has kept it.
     */
    unsigned char* body;

    /**
     * The number of bytes in body.
     */
    int length;

    /**
     * Non-zero once the end handler of this exchange has run.
     */
    int ended;

} test_exchange;

/**
 * What a test log handler saw of the last message logged.
 */
typedef struct test_log_capture {

    /**
     * The level of the message.
     */
    guac_client_log_level level;

    /**
     * The format string of the message, as passed to the log handler. NULL
     * if nothing has been logged.
     */
    const char* format;

    /**
     * The message as formatted.
     */
    char message[TEST_TEXT_SIZE];

} test_log_capture;

/**
 * Blob handler of an exchange, appending the decoded blob to its body.
 *
 * @param user
 *     The user that sent the blob.
 *
 * @param stream
 *     The stream of the exchange, whose data is its test_exchange.
 *
 * @param data
 *     The decoded contents of the blob.
 *
 * @param length
 *     The number of bytes in data.
 *
 * @return
 *     Zero if the blob was appended, non-zero if the body could not grow.
 */
static int test_exchange_blob(
        guac_user* user,
        guac_stream* stream,
        void* data,
        int length) {

    test_exchange* exchange = (test_exchange*) stream->data;

    unsigned char* body = realloc(exchange->body, exchange->length + length);
    if (body == NULL)
        return 1;

    memcpy(body + exchange->length, data, length);
    exchange->body = body;
    exchange->length += length;
    return 0;

}

/**
 * End handler of an exchange, counting the end and keeping the challenge id
 * and body of the exchange for the test, if there is room.
 *
 * @param user
 *     The user that ended the stream.
 *
 * @param stream
 *     The stream of the exchange, whose data is its test_exchange.
 *
 * @return
 *     Zero, always.
 */
static int test_exchange_end(guac_user* user, guac_stream* stream) {

    test_exchange* exchange = (test_exchange*) stream->data;
    test_exchanges* exchanges = exchange->exchanges;

    exchange->ended = 1;
    exchanges->ends++;

    /* Hand the body over to the test while there is room to keep it */
    if (exchanges->kept < TEST_MAX_KEPT_EXCHANGES) {
        test_kept_exchange* kept = &exchanges->kept_exchanges[exchanges->kept];
        guac_strlcpy(kept->challenge_id, exchange->challenge_id,
                sizeof(kept->challenge_id));
        kept->body = exchange->body;
        kept->length = exchange->length;
        exchange->body = NULL;
        exchanges->kept++;
    }

    return 0;

}

/**
 * Free handler of an exchange, counting the call and freeing the
 * test_exchange in the data of its stream.
 *
 * @param stream
 *     The stream of the exchange, whose data is its test_exchange.
 */
static void test_exchange_free(guac_stream* stream) {

    test_exchange* exchange = (test_exchange*) stream->data;
    test_exchanges* exchanges = exchange->exchanges;

    exchanges->frees++;
    if (exchange->ended)
        exchanges->frees_after_end++;

    free(exchange->body);
    free(exchange);

}

/**
 * auth_response_handler that begins an exchange: it gives the stream a new
 * test_exchange and the blob, end and free handlers of an exchange.
 *
 * @param user
 *     The user that sent the auth-response. user->data is expected to point
 *     at a test_exchanges.
 *
 * @param stream
 *     The stream announced by the auth-response.
 *
 * @param mimetype
 *     The mimetype announced by the auth-response.
 *
 * @param challenge_id
 *     The challenge id announced by the auth-response.
 *
 * @return
 *     Zero if the exchange began, non-zero if it could not be allocated.
 */
static int test_exchange_begin(
        guac_user* user,
        guac_stream* stream,
        char* mimetype,
        char* challenge_id) {

    test_exchanges* exchanges = (test_exchanges*) user->data;
    exchanges->responses++;

    test_exchange* exchange = calloc(1, sizeof(test_exchange));
    if (exchange == NULL)
        return 1;

    exchange->exchanges = exchanges;
    guac_strlcpy(exchange->challenge_id, challenge_id,
            sizeof(exchange->challenge_id));

    stream->data = exchange;
    stream->blob_handler = test_exchange_blob;
    stream->end_handler = test_exchange_end;
    stream->free_handler = test_exchange_free;
    return 0;

}

/**
 * The user's own blob handler, which libguac falls back to for a stream that
 * has no blob handler of its own. It only counts the call.
 *
 * @param user
 *     The user that sent the blob. user->data is expected to point at a
 *     test_exchanges.
 *
 * @param stream
 *     The stream that the blob names.
 *
 * @param data
 *     The decoded contents of the blob.
 *
 * @param length
 *     The number of bytes in data.
 *
 * @return
 *     Zero, always.
 */
static int test_unopened_blob(
        guac_user* user,
        guac_stream* stream,
        void* data,
        int length) {
    ((test_exchanges*) user->data)->unopened++;
    return 0;
}

/**
 * The user's own end handler, which libguac falls back to for a stream that
 * has no end handler of its own. It only counts the call.
 *
 * @param user
 *     The user that ended the stream. user->data is expected to point at a
 *     test_exchanges.
 *
 * @param stream
 *     The stream that the end names.
 *
 * @return
 *     Zero, always.
 */
static int test_unopened_end(guac_user* user, guac_stream* stream) {
    ((test_exchanges*) user->data)->unopened++;
    return 0;
}

/**
 * Log handler that records the last message logged in the
 * test_log_capture that client->data points at, if any.
 *
 * @param client
 *     The client logging the message.
 *
 * @param level
 *     The level of the message.
 *
 * @param format
 *     The printf-style format string of the message.
 *
 * @param args
 *     The arguments of the format string.
 */
static void test_capture_log(
        guac_client* client,
        guac_client_log_level level,
        const char* format,
        va_list args) {

    test_log_capture* capture = (test_log_capture*) client->data;
    if (capture == NULL)
        return;

    capture->level = level;
    capture->format = format;
    vsnprintf(capture->message, sizeof(capture->message), format, args);

}

/**
 * Allocates a user as setup_auth_user does, with test_exchange_begin as its
 * auth_response_handler, the counting fallback blob and end handlers, and
 * user->data pointing at the given test_exchanges.
 *
 * @param client
 *     The client the new user should be attached to.
 *
 * @param exchanges
 *     The test_exchanges that the exchange handlers will update.
 *
 * @return
 *     The allocated user. Caller must free via teardown_auth_user.
 */
static guac_user* setup_exchange_user(
        guac_client* client,
        test_exchanges* exchanges) {

    guac_user* user = setup_auth_user(client, NULL);
    user->data = exchanges;
    user->auth_response_handler = test_exchange_begin;
    user->blob_handler = test_unopened_blob;
    user->end_handler = test_unopened_end;
    return user;

}

/**
 * Frees the bodies of the exchanges kept in the given test_exchanges.
 *
 * @param exchanges
 *     The test_exchanges whose kept bodies should be freed.
 */
static void free_kept_exchanges(test_exchanges* exchanges) {
    for (int i = 0; i < exchanges->kept; i++)
        free(exchanges->kept_exchanges[i].body);
}

/**
 * Fills the given buffer with a body that differs for each seed.
 *
 * @param body
 *     The buffer to fill.
 *
 * @param length
 *     The number of bytes to fill.
 *
 * @param seed
 *     The seed of the body.
 */
static void fill_body(unsigned char* body, int length, int seed) {
    for (int i = 0; i < length; i++)
        body[i] = (unsigned char) (seed + i);
}

/**
 * Writes the given stream index as the decimal text that an instruction
 * carries.
 *
 * @param text
 *     The buffer to write to, TEST_TEXT_SIZE bytes long.
 *
 * @param index
 *     The stream index to write.
 */
static void format_index(char* text, int index) {
    int written = snprintf(text, TEST_TEXT_SIZE, "%i", index);
    CU_ASSERT_TRUE(written > 0 && written < TEST_TEXT_SIZE);
}

/**
 * Writes the challenge id of one of the numbered exchanges of a test, the
 * given name and number joined by a hyphen.
 *
 * @param challenge_id
 *     The buffer to write to, TEST_TEXT_SIZE bytes long.
 *
 * @param name
 *     The name shared by the numbered exchanges.
 *
 * @param number
 *     The number of the exchange.
 */
static void format_challenge_id(
        char* challenge_id,
        const char* name,
        int number) {
    int written = snprintf(challenge_id, TEST_TEXT_SIZE, "%s-%i", name,
            number);
    CU_ASSERT_TRUE(written > 0 && written < TEST_TEXT_SIZE);
}

/**
 * Encodes the given data as base64, as a blob instruction carries it.
 *
 * @param data
 *     The data to encode.
 *
 * @param length
 *     The number of bytes in data.
 *
 * @param base64
 *     The buffer receiving the base64 text and its terminator, at least
 *     ((length + 2) / 3) * 4 + 1 bytes long.
 */
static void encode_base64(const unsigned char* data, int length, char* base64) {

    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    for (int i = 0; i < length; i += 3) {

        /* Pack up to three bytes into 24 bits, padding with zeroes */
        int remaining = length - i;
        unsigned int bits = (unsigned int) data[i] << 16;
        if (remaining > 1)
            bits |= (unsigned int) data[i + 1] << 8;
        if (remaining > 2)
            bits |= data[i + 2];

        *(base64++) = alphabet[(bits >> 18) & 0x3F];
        *(base64++) = alphabet[(bits >> 12) & 0x3F];
        *(base64++) = remaining > 1 ? alphabet[(bits >> 6) & 0x3F] : '=';
        *(base64++) = remaining > 2 ? alphabet[bits & 0x3F] : '=';

    }

    *base64 = '\0';

}

/**
 * Hands the user an auth-response announcing the given stream and challenge
 * id, as if received from the connection.
 *
 * @param user
 *     The user receiving the instruction.
 *
 * @param index
 *     The index of the stream that the auth-response announces.
 *
 * @param challenge_id
 *     The challenge id that the auth-response answers.
 *
 * @return
 *     The value returned by guac_user_handle_instruction().
 */
static int send_auth_response(
        guac_user* user,
        int index,
        const char* challenge_id) {

    char index_text[TEST_TEXT_SIZE];
    char mimetype[] = TEST_EXCHANGE_MIMETYPE;
    char id[TEST_TEXT_SIZE];

    format_index(index_text, index);
    guac_strlcpy(id, challenge_id, sizeof(id));

    char* argv[] = { index_text, mimetype, id };
    return guac_user_handle_instruction(user, "auth-response", 3, argv);

}

/**
 * Hands the user the given body as blobs on the given stream, split as
 * guac_protocol_send_blobs() splits it, as if received from the connection.
 * Each blob must be handled with a return value of zero.
 *
 * @param user
 *     The user receiving the blobs.
 *
 * @param index
 *     The index of the stream that the blobs name.
 *
 * @param body
 *     The body to send.
 *
 * @param length
 *     The number of bytes in body.
 */
static void send_body(
        guac_user* user,
        int index,
        const unsigned char* body,
        int length) {

    char index_text[TEST_TEXT_SIZE];
    char base64[TEST_BLOB_BASE64_SIZE];

    format_index(index_text, index);

    while (length > 0) {

        int blob_length = length;
        if (blob_length > GUAC_PROTOCOL_BLOB_MAX_LENGTH)
            blob_length = GUAC_PROTOCOL_BLOB_MAX_LENGTH;

        encode_base64(body, blob_length, base64);

        char* argv[] = { index_text, base64 };
        CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "blob", 2, argv),
                0);

        body += blob_length;
        length -= blob_length;

    }

}

/**
 * Hands the user an end for the given stream, as if received from the
 * connection.
 *
 * @param user
 *     The user receiving the instruction.
 *
 * @param index
 *     The index of the stream to end.
 *
 * @return
 *     The value returned by guac_user_handle_instruction().
 */
static int send_end(guac_user* user, int index) {

    char index_text[TEST_TEXT_SIZE];
    format_index(index_text, index);

    char* argv[] = { index_text };
    return guac_user_handle_instruction(user, "end", 1, argv);

}

/**
 * Hands the user a whole exchange: the auth-response, the body as blobs,
 * then the end. Each instruction must be handled with a return value of
 * zero.
 *
 * @param user
 *     The user receiving the exchange.
 *
 * @param index
 *     The index of the stream carrying the exchange.
 *
 * @param challenge_id
 *     The challenge id that the exchange answers.
 *
 * @param body
 *     The body of the exchange.
 *
 * @param length
 *     The number of bytes in body.
 */
static void run_exchange(
        guac_user* user,
        int index,
        const char* challenge_id,
        const unsigned char* body,
        int length) {
    CU_ASSERT_EQUAL(send_auth_response(user, index, challenge_id), 0);
    send_body(user, index, body, length);
    CU_ASSERT_EQUAL(send_end(user, index), 0);
}

/**
 * Verifies that the exchange kept at the given position ended with the given
 * challenge id and body.
 *
 * @param exchanges
 *     The test_exchanges holding the kept exchange.
 *
 * @param position
 *     The position of the exchange among those kept, in the order they
 *     ended.
 *
 * @param challenge_id
 *     The challenge id the exchange should have.
 *
 * @param body
 *     The body the exchange should have.
 *
 * @param length
 *     The number of bytes in body.
 */
static void assert_kept_exchange(
        test_exchanges* exchanges,
        int position,
        const char* challenge_id,
        const unsigned char* body,
        int length) {

    CU_ASSERT_TRUE(position < exchanges->kept);
    if (position >= exchanges->kept)
        return;

    test_kept_exchange* kept = &exchanges->kept_exchanges[position];
    CU_ASSERT_STRING_EQUAL(kept->challenge_id, challenge_id);
    CU_ASSERT_EQUAL(kept->length, length);
    if (kept->body != NULL && kept->length == length)
        CU_ASSERT_EQUAL(memcmp(kept->body, body, length), 0);

}

/**
 * Verifies that a body larger than one blob and one instruction, received as
 * an auth-response, its blobs and an end, reaches the stream's handlers
 * whole, and that the end handler and then the free handler each run once.
 */
void test_user__auth_response_multi_blob_body(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    test_exchanges exchanges = { 0 };
    guac_user* user = setup_exchange_user(client, &exchanges);

    unsigned char body[TEST_LONG_BODY_LENGTH];
    fill_body(body, TEST_LONG_BODY_LENGTH, 0);

    run_exchange(user, TEST_FIRST_INDEX, "multi-blob", body,
            TEST_LONG_BODY_LENGTH);

    CU_ASSERT_EQUAL(exchanges.responses, 1);
    CU_ASSERT_EQUAL(exchanges.ends, 1);
    CU_ASSERT_EQUAL(exchanges.frees, 1);
    CU_ASSERT_EQUAL(exchanges.frees_after_end, 1);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);
    assert_kept_exchange(&exchanges, 0, "multi-blob", body,
            TEST_LONG_BODY_LENGTH);

    teardown_auth_user(user);
    free_kept_exchanges(&exchanges);
    guac_client_free(client);

}

/**
 * Verifies that many more exchanges than the user has streams, one after
 * another on a few reused stream indices, each run their handlers exactly
 * once and receive their own bodies.
 */
void test_user__auth_response_repeated_exchanges(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    test_exchanges exchanges = { 0 };
    guac_user* user = setup_exchange_user(client, &exchanges);

    unsigned char body[TEST_SHORT_BODY_LENGTH];
    char challenge_id[TEST_TEXT_SIZE];

    for (int i = 0; i < TEST_REPEATED_EXCHANGES; i++) {
        fill_body(body, TEST_SHORT_BODY_LENGTH, i);
        format_challenge_id(challenge_id, "repeated", i);
        run_exchange(user, TEST_FIRST_INDEX + i % TEST_CYCLED_INDICES,
                challenge_id, body, TEST_SHORT_BODY_LENGTH);
    }

    CU_ASSERT_EQUAL(exchanges.responses, TEST_REPEATED_EXCHANGES);
    CU_ASSERT_EQUAL(exchanges.ends, TEST_REPEATED_EXCHANGES);
    CU_ASSERT_EQUAL(exchanges.frees, TEST_REPEATED_EXCHANGES);
    CU_ASSERT_EQUAL(exchanges.frees_after_end, TEST_REPEATED_EXCHANGES);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);

    /* The first exchanges kept already reuse every index */
    CU_ASSERT_EQUAL(exchanges.kept, TEST_MAX_KEPT_EXCHANGES);
    for (int i = 0; i < exchanges.kept; i++) {
        fill_body(body, TEST_SHORT_BODY_LENGTH, i);
        format_challenge_id(challenge_id, "repeated", i);
        assert_kept_exchange(&exchanges, i, challenge_id, body,
                TEST_SHORT_BODY_LENGTH);
    }

    teardown_auth_user(user);
    free_kept_exchanges(&exchanges);
    guac_client_free(client);

}

/**
 * Verifies that an exchange left open while whole exchanges run on other
 * streams keeps its own body, and that every exchange ends with the body
 * sent for its challenge id.
 */
void test_user__auth_response_concurrent_exchanges(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    test_exchanges exchanges = { 0 };
    guac_user* user = setup_exchange_user(client, &exchanges);

    unsigned char held_body[TEST_HELD_BODY_LENGTH];
    unsigned char body[TEST_SHORT_BODY_LENGTH];
    char challenge_id[TEST_TEXT_SIZE];

    /* Open an exchange and send the first half of its body */
    fill_body(held_body, TEST_HELD_BODY_LENGTH, TEST_HELD_BODY_SEED);
    CU_ASSERT_EQUAL(send_auth_response(user, TEST_FIRST_INDEX, "held"), 0);
    send_body(user, TEST_FIRST_INDEX, held_body, TEST_HELD_BODY_LENGTH / 2);

    /* Run whole exchanges on other streams while it stays open */
    for (int i = 0; i < TEST_CONCURRENT_EXCHANGES; i++) {
        fill_body(body, TEST_SHORT_BODY_LENGTH, i);
        format_challenge_id(challenge_id, "concurrent", i);
        run_exchange(user, TEST_FIRST_INDEX + 1 + i % TEST_CYCLED_INDICES,
                challenge_id, body, TEST_SHORT_BODY_LENGTH);
    }

    CU_ASSERT_EQUAL(exchanges.ends, TEST_CONCURRENT_EXCHANGES);

    /* Then finish the exchange that was held open */
    send_body(user, TEST_FIRST_INDEX, held_body + TEST_HELD_BODY_LENGTH / 2,
            TEST_HELD_BODY_LENGTH / 2);
    CU_ASSERT_EQUAL(send_end(user, TEST_FIRST_INDEX), 0);

    CU_ASSERT_EQUAL(exchanges.responses, TEST_CONCURRENT_EXCHANGES + 1);
    CU_ASSERT_EQUAL(exchanges.ends, TEST_CONCURRENT_EXCHANGES + 1);
    CU_ASSERT_EQUAL(exchanges.frees, TEST_CONCURRENT_EXCHANGES + 1);
    CU_ASSERT_EQUAL(exchanges.frees_after_end, TEST_CONCURRENT_EXCHANGES + 1);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);

    CU_ASSERT_EQUAL(exchanges.kept, TEST_CONCURRENT_EXCHANGES + 1);
    for (int i = 0; i < TEST_CONCURRENT_EXCHANGES; i++) {
        fill_body(body, TEST_SHORT_BODY_LENGTH, i);
        format_challenge_id(challenge_id, "concurrent", i);
        assert_kept_exchange(&exchanges, i, challenge_id, body,
                TEST_SHORT_BODY_LENGTH);
    }
    assert_kept_exchange(&exchanges, TEST_CONCURRENT_EXCHANGES, "held",
            held_body, TEST_HELD_BODY_LENGTH);

    teardown_auth_user(user);
    free_kept_exchanges(&exchanges);
    guac_client_free(client);

}

/**
 * Verifies that an exchange abandoned partway, by a new auth-response at the
 * same stream index, is ended and then freed with the part of its body that
 * arrived, and that an exchange still open when the user is freed is freed
 * without being ended.
 */
void test_user__auth_response_abandoned(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    test_exchanges exchanges = { 0 };
    guac_user* user = setup_exchange_user(client, &exchanges);

    unsigned char body[TEST_LONG_BODY_LENGTH];
    fill_body(body, TEST_LONG_BODY_LENGTH, 0);

    /* Abandon an exchange after its first blob */
    CU_ASSERT_EQUAL(send_auth_response(user, TEST_FIRST_INDEX, "abandoned"), 0);
    send_body(user, TEST_FIRST_INDEX, body, GUAC_PROTOCOL_BLOB_MAX_LENGTH);
    CU_ASSERT_EQUAL(send_auth_response(user, TEST_FIRST_INDEX, "reopened"), 0);

    CU_ASSERT_EQUAL(exchanges.ends, 1);
    CU_ASSERT_EQUAL(exchanges.frees, 1);
    CU_ASSERT_EQUAL(exchanges.frees_after_end, 1);
    assert_kept_exchange(&exchanges, 0, "abandoned", body,
            GUAC_PROTOCOL_BLOB_MAX_LENGTH);

    /* The exchange that replaced it runs to its end */
    send_body(user, TEST_FIRST_INDEX, body, TEST_LONG_BODY_LENGTH);
    CU_ASSERT_EQUAL(send_end(user, TEST_FIRST_INDEX), 0);

    CU_ASSERT_EQUAL(exchanges.frees, 2);
    assert_kept_exchange(&exchanges, 1, "reopened", body,
            TEST_LONG_BODY_LENGTH);

    /* Leave a third exchange open when the user is freed */
    CU_ASSERT_EQUAL(send_auth_response(user, TEST_FIRST_INDEX + 1, "open"), 0);
    send_body(user, TEST_FIRST_INDEX + 1, body, TEST_SHORT_BODY_LENGTH);
    teardown_auth_user(user);

    CU_ASSERT_EQUAL(exchanges.responses, 3);
    CU_ASSERT_EQUAL(exchanges.ends, 2);
    CU_ASSERT_EQUAL(exchanges.frees, 3);
    CU_ASSERT_EQUAL(exchanges.frees_after_end, 2);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);

    free_kept_exchanges(&exchanges);
    guac_client_free(client);

}

/**
 * Verifies that malformed auth-response, blob and end instructions are each
 * handled with a return value of zero and reach no handler: too few
 * arguments, stream indices out of range, a blob and an end for a stream
 * that was never opened, and a second end for a stream already ended.
 */
void test_user__auth_response_malformed(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    test_exchanges exchanges = { 0 };
    guac_user* user = setup_exchange_user(client, &exchanges);

    char index_text[TEST_TEXT_SIZE];
    char mimetype[] = TEST_EXCHANGE_MIMETYPE;
    char challenge_id[] = "malformed";
    char* argv[] = { index_text, mimetype, challenge_id };
    format_index(index_text, TEST_FIRST_INDEX);

    unsigned char body[TEST_SHORT_BODY_LENGTH];
    fill_body(body, TEST_SHORT_BODY_LENGTH, 0);

    /* Too few arguments */
    for (int argc = 0; argc < 3; argc++)
        CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "auth-response",
                    argc, argv), 0);

    /* Stream indices out of range */
    CU_ASSERT_EQUAL(send_auth_response(user, -1, "malformed"), 0);
    CU_ASSERT_EQUAL(send_auth_response(user, GUAC_USER_MAX_STREAMS,
                "malformed"), 0);

    /* A blob and an end for a stream that was never opened */
    send_body(user, TEST_FIRST_INDEX, body, TEST_SHORT_BODY_LENGTH);
    CU_ASSERT_EQUAL(send_end(user, TEST_FIRST_INDEX), 0);

    CU_ASSERT_EQUAL(exchanges.responses, 0);
    CU_ASSERT_EQUAL(exchanges.ends, 0);
    CU_ASSERT_EQUAL(exchanges.frees, 0);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);

    /* A second end for a stream already ended */
    run_exchange(user, TEST_FIRST_INDEX, "whole", body, TEST_SHORT_BODY_LENGTH);
    CU_ASSERT_EQUAL(send_end(user, TEST_FIRST_INDEX), 0);

    CU_ASSERT_EQUAL(exchanges.responses, 1);
    CU_ASSERT_EQUAL(exchanges.ends, 1);
    CU_ASSERT_EQUAL(exchanges.frees, 1);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);

    teardown_auth_user(user);
    free_kept_exchanges(&exchanges);
    guac_client_free(client);

}

/**
 * Verifies that an auth-challenge sent by a user, which only the server
 * sends, is handled as any opcode without a handler is: it is logged at
 * debug level with the same message, the call returns zero, and no handler
 * of the user runs.
 */
void test_user__auth_challenge_from_user(void) {

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);
    client->log_handler = test_capture_log;

    test_exchanges exchanges = { 0 };
    guac_user* user = setup_exchange_user(client, &exchanges);

    char index_text[TEST_TEXT_SIZE];
    char mimetype[] = TEST_EXCHANGE_MIMETYPE;
    char challenge_id[] = "from-user";
    char* argv[] = { index_text, mimetype, challenge_id };
    format_index(index_text, TEST_FIRST_INDEX);

    /* An opcode that no handler is mapped to */
    test_log_capture unknown = { 0 };
    client->data = &unknown;
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "test-unknown-opcode",
                3, argv), 0);

    /* An auth-challenge from the user */
    test_log_capture challenge = { 0 };
    client->data = &challenge;
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "auth-challenge",
                3, argv), 0);
    client->data = NULL;

    CU_ASSERT_PTR_NOT_NULL(unknown.format);
    CU_ASSERT_PTR_NOT_NULL(challenge.format);
    if (unknown.format != NULL && challenge.format != NULL) {
        CU_ASSERT_EQUAL(challenge.level, GUAC_LOG_DEBUG);
        CU_ASSERT_EQUAL(challenge.level, unknown.level);
        CU_ASSERT_STRING_EQUAL(challenge.format, unknown.format);
        CU_ASSERT_PTR_NOT_NULL(strstr(challenge.message, "auth-challenge"));
    }

    CU_ASSERT_EQUAL(exchanges.responses, 0);
    CU_ASSERT_EQUAL(exchanges.unopened, 0);

    teardown_auth_user(user);
    guac_client_free(client);

}
