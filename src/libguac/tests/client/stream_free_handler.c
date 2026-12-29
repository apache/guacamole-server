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
#include <guacamole/mem.h>
#include <guacamole/socket.h>
#include <guacamole/stream.h>
#include <guacamole/user.h>
#include <guacamole/user-constants.h>

#include <stdlib.h>
#include <unistd.h>

/**
 * Count of free_handler invocations across the active test. The
 * free_handler increments this on every call.
 */
static int free_handler_calls = 0;

/**
 * The data pointer most recently passed to the free_handler.
 */
static void* last_free_handler_data = NULL;

/**
 * free_handler for the stream's data pointer. Records the invocation in
 * free_handler_calls and last_free_handler_data so the test can assert it.
 *
 * @param stream
 *     The stream being freed.
 */
static void counting_free_handler(guac_stream* stream) {
    free_handler_calls++;
    last_free_handler_data = stream->data;
}

/**
 * Count of end_handler invocations across the active test.
 */
static int end_handler_calls = 0;

/**
 * The value of end_handler_calls when freeing_free_handler last ran, so a
 * test can assert that the end handler ran before the free_handler.
 */
static int end_handler_calls_at_free = 0;

/**
 * The data pointer most recently allocated by freeing_pipe_handler.
 */
static void* last_pipe_data = NULL;

/**
 * Resets every counter and recorded pointer used by the input stream tests.
 */
static void reset_handler_records(void) {
    free_handler_calls = 0;
    last_free_handler_data = NULL;
    end_handler_calls = 0;
    end_handler_calls_at_free = 0;
    last_pipe_data = NULL;
}

/**
 * end_handler that counts its invocations in end_handler_calls.
 *
 * @param user
 *     The user that owns the stream.
 *
 * @param stream
 *     The stream being ended.
 *
 * @return
 *     Zero, always.
 */
static int counting_end_handler(guac_user* user, guac_stream* stream) {
    end_handler_calls++;
    return 0;
}

/**
 * free_handler that records its invocation as counting_free_handler does,
 * notes how many times the end handler had run by then, and frees the
 * stream's data.
 *
 * @param stream
 *     The stream whose data is being freed.
 */
static void freeing_free_handler(guac_stream* stream) {
    end_handler_calls_at_free = end_handler_calls;
    counting_free_handler(stream);
    guac_mem_free(stream->data);
}

/**
 * pipe_handler that gives each new input stream heap-allocated data, an
 * end_handler and a free_handler that frees that data, recording the data
 * pointer in last_pipe_data.
 *
 * @param user
 *     The user that opened the stream.
 *
 * @param stream
 *     The input stream opened by the pipe instruction.
 *
 * @param mimetype
 *     The mimetype of the data the stream will carry.
 *
 * @param name
 *     The name of the pipe.
 *
 * @return
 *     Zero, always.
 */
static int freeing_pipe_handler(
        guac_user* user,
        guac_stream* stream,
        char* mimetype,
        char* name) {
    stream->data = guac_mem_alloc(sizeof(int));
    stream->end_handler = counting_end_handler;
    stream->free_handler = freeing_free_handler;
    last_pipe_data = stream->data;
    return 0;
}

/**
 * Verifies that a stream's free_handler fires when the stream is freed
 * via guac_user_free_stream while the user is still alive.
 */
void test_client__stream_free_handler_on_free_stream(void) {

    free_handler_calls = 0;
    last_free_handler_data = NULL;

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    guac_stream* stream = guac_user_alloc_stream(user);
    CU_ASSERT_PTR_NOT_NULL_FATAL(stream);

    int dummy = 42;
    stream->data = &dummy;
    stream->free_handler = counting_free_handler;

    guac_user_free_stream(user, stream);

    CU_ASSERT_EQUAL(free_handler_calls, 1);
    CU_ASSERT_PTR_EQUAL(last_free_handler_data, &dummy);

    guac_user_free(user);
    guac_client_free(client);

}

/**
 * Verifies that a free_handler on a stream still open at disconnect
 * fires during guac_user_free, so a stream whose end never arrived does
 * not leak its data pointer.
 */
void test_client__stream_free_handler_on_user_free(void) {

    free_handler_calls = 0;
    last_free_handler_data = NULL;

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    guac_stream* stream = guac_user_alloc_stream(user);
    CU_ASSERT_PTR_NOT_NULL_FATAL(stream);

    int dummy = 7;
    stream->data = &dummy;
    stream->free_handler = counting_free_handler;

    /* No guac_user_free_stream. Simulate disconnect with the stream
     * still open. */
    guac_user_free(user);

    CU_ASSERT_EQUAL(free_handler_calls, 1);
    CU_ASSERT_PTR_EQUAL(last_free_handler_data, &dummy);

    guac_client_free(client);

}

/**
 * Verifies that a stream allocated with no free_handler set (the
 * default) does not invoke any callback when freed. Confirms that the
 * free_handler field is opt-in and existing handlers are unaffected.
 */
void test_client__stream_free_handler_unset_is_noop(void) {

    free_handler_calls = 0;

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    guac_stream* stream = guac_user_alloc_stream(user);
    CU_ASSERT_PTR_NOT_NULL_FATAL(stream);

    int dummy = 99;
    stream->data = &dummy;
    /* No free_handler installed */

    guac_user_free_stream(user, stream);
    guac_user_free(user);
    guac_client_free(client);

    CU_ASSERT_EQUAL(free_handler_calls, 0);

}

/**
 * Regression test: verifies that opening an input stream via the regular
 * pipe handler path leaves the free_handler at NULL even when a stale
 * pointer was present on the slot before init. If __init_input_stream
 * forgot to reset free_handler, guac_user_free would walk the open slot
 * and call the stale function pointer.
 */
void test_client__stream_free_handler_reset_on_input_init(void) {

    free_handler_calls = 0;

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;

    /* Send-side socket so the unsupported-pipe ack does not crash. */
    int devnull = open("/dev/null", O_WRONLY);
    CU_ASSERT_TRUE_FATAL(devnull >= 0);
    user->socket = guac_socket_open(devnull);
    CU_ASSERT_PTR_NOT_NULL_FATAL(user->socket);

    /* Simulate a stale free_handler pointer left over from prior use of
     * the slot's storage. __init_input_stream must reset this when the
     * slot is reused. */
    user->__input_streams[0].free_handler = counting_free_handler;

    /* Send a pipe instruction. With no pipe_handler installed, the
     * dispatcher will ack unsupported and return. The slot is now
     * "open" (index != CLOSED) but should have its free_handler
     * cleared. */
    char idx[]  = "0";
    char mt[]   = "text/plain";
    char name[] = "some-pipe";
    char* pipe_argv[] = { idx, mt, name };
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "pipe", 3, pipe_argv), 0);

    /* Disconnect with the stream still open. guac_user_free should
     * walk the slot and find free_handler == NULL, calling nothing. */
    guac_socket_free(user->socket);
    user->socket = NULL;
    guac_user_free(user);
    guac_client_free(client);

    CU_ASSERT_EQUAL(free_handler_calls, 0);

}

/**
 * Verifies that an "end" instruction runs the input stream's free_handler
 * once, after its end_handler, and that guac_user_free does not run it again
 * for the closed stream.
 */
void test_client__stream_free_handler_on_input_end(void) {

    reset_handler_records();

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;
    user->pipe_handler = freeing_pipe_handler;

    char idx[]  = "0";
    char mt[]   = "text/plain";
    char name[] = "some-pipe";
    char* pipe_argv[] = { idx, mt, name };
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "pipe", 3, pipe_argv), 0);

    void* data = last_pipe_data;
    CU_ASSERT_PTR_NOT_NULL_FATAL(data);
    CU_ASSERT_EQUAL(free_handler_calls, 0);

    char* end_argv[] = { idx };
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "end", 1, end_argv), 0);

    CU_ASSERT_EQUAL(end_handler_calls, 1);
    CU_ASSERT_EQUAL(free_handler_calls, 1);
    CU_ASSERT_EQUAL(end_handler_calls_at_free, 1);
    CU_ASSERT_PTR_EQUAL(last_free_handler_data, data);

    guac_user_free(user);
    guac_client_free(client);

    CU_ASSERT_EQUAL(free_handler_calls, 1);

}

/**
 * Verifies that opening a new input stream at the index of one that never
 * received "end" runs the old stream's free_handler once, after its
 * end_handler, and leaves the new stream's free_handler for guac_user_free.
 */
void test_client__stream_free_handler_on_input_reopen(void) {

    reset_handler_records();

    guac_client* client = guac_client_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(client);

    guac_user* user = guac_user_alloc();
    CU_ASSERT_PTR_NOT_NULL_FATAL(user);
    user->client = client;
    user->pipe_handler = freeing_pipe_handler;

    char idx[]  = "0";
    char mt[]   = "text/plain";
    char name[] = "some-pipe";
    char* pipe_argv[] = { idx, mt, name };
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "pipe", 3, pipe_argv), 0);

    void* first_data = last_pipe_data;
    CU_ASSERT_PTR_NOT_NULL_FATAL(first_data);

    /* Reopen the same index with no end for the first stream */
    CU_ASSERT_EQUAL(guac_user_handle_instruction(user, "pipe", 3, pipe_argv), 0);

    void* second_data = last_pipe_data;
    CU_ASSERT_PTR_NOT_NULL_FATAL(second_data);

    CU_ASSERT_EQUAL(end_handler_calls, 1);
    CU_ASSERT_EQUAL(free_handler_calls, 1);
    CU_ASSERT_EQUAL(end_handler_calls_at_free, 1);
    CU_ASSERT_PTR_EQUAL(last_free_handler_data, first_data);

    guac_user_free(user);
    guac_client_free(client);

    CU_ASSERT_EQUAL(free_handler_calls, 2);
    CU_ASSERT_PTR_EQUAL(last_free_handler_data, second_data);

}
