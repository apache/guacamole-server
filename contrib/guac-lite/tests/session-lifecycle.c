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

/* Deterministically exercise the output-wait/detach interleaving. */
#define _GNU_SOURCE
#include <pthread.h>
#include <semaphore.h>

static sem_t reader_waiting;
static int observed_cond_wait(pthread_cond_t *, pthread_mutex_t *);
#define pthread_cond_wait observed_cond_wait
#define main guac_lite_program_main
#include "../src/guac-lite.c"
#undef main
#undef pthread_cond_wait

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "session check failed at line %d: %s\n", \
            __LINE__, #condition); abort(); } } while (0)

static int observed_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex)
{
    sem_post(&reader_waiting);
    return pthread_cond_wait(cond, mutex);
}

static Tunnel *new_tunnel(App *app)
{
    Tunnel *t = calloc(1, sizeof(*t));
    CHECK(t);
    t->app = app;
    t->fd = -1;
    t->handshake_done = 1;
    t->output_boundary = 1;
    t->user_id = 1;
    strcpy(t->uuid, "test-tunnel");
    strcpy(t->datasource, "quickconnect");
    strcpy(t->width, "1024");
    strcpy(t->height, "768");
    strcpy(t->dpi, "96");
    pthread_mutex_init(&t->lock, NULL);
    pthread_cond_init(&t->input_cond, NULL);
    pthread_cond_init(&t->output_cond, NULL);
    tunnel_add(app, t);
    return t;
}

static void *queue_instruction_tail(void *opaque)
{
    CHECK(!tunnel_queue(opaque, (const unsigned char *)"12;", 3));
    return NULL;
}

static void check_detach_during_output_wait(App *app)
{
    Tunnel *t = new_tunnel(app);
    tunnel_output_consume(t, (const unsigned char *)"4.sync,2.", 9);
    t->queue = malloc(GUAC_OUTPUT_HIGH_WATERMARK);
    CHECK(t->queue);
    t->queue_cap = t->queue_len = GUAC_OUTPUT_HIGH_WATERMARK;
    pthread_t reader;
    CHECK(!pthread_create(&reader, NULL, queue_instruction_tail, t));
    CHECK(!sem_wait(&reader_waiting));
    tunnel_detach(t);
    CHECK(!pthread_join(reader, NULL));
    static const unsigned char next[] = "4.sync,2.13;";
    CHECK(!tunnel_queue(t, next, sizeof(next) - 1));
    CHECK(t->replay_buffering);
    CHECK(t->queue_len == sizeof(next) - 1);
    CHECK(!memcmp(t->queue, next, sizeof(next) - 1));
    t->worker_finished = 1;
    tunnel_close(t);
    tunnel_reap(app);
    CHECK(!app->tunnels);
}

static void check_handoff_between_fragments(App *app)
{
    Tunnel *t = new_tunnel(app);
    tunnel_output_consume(t, (const unsigned char *)"4.sync,2.", 9);
    t->skip_partial_output = 1;
    CHECK(!tunnel_queue(t, (const unsigned char *)"1", 1));
    CHECK(!t->queue_len);
    static const unsigned char rest[] = "2;4.sync,2.13;";
    CHECK(!tunnel_queue(t, rest, sizeof(rest) - 1));
    CHECK(!t->skip_partial_output && t->output_boundary);
    CHECK(t->queue_len == sizeof(rest) - 3);
    CHECK(!memcmp(t->queue, rest + 2, t->queue_len));
    tunnel_detach(t);
    t->worker_finished = 1;
    tunnel_close(t);
    tunnel_reap(app);
    CHECK(!app->tunnels);
}

static void check_failed_reattach_unlocks_registry(App *app)
{
    Tunnel *t = new_tunnel(app);
    t->detached = t->replay_buffering = 1;
    /* Force append_bytes() to reject the reattach instructions. */
    t->input_len = GUAC_MAX_QUEUE;
    Token token = {.user_id = 1};
    CHECK(!tunnel_reattach(app, t->uuid, &token, NULL, 0));
    CHECK(!pthread_mutex_trylock(&app->tunnel_lock));
    pthread_mutex_unlock(&app->tunnel_lock);
    CHECK(t->websocket_closed && t->websocket_callback_finished);
    t->worker_finished = 1;
    tunnel_reap(app);
    CHECK(!app->tunnels);
}

/**
 * Exercise wraparound, growth while wrapped, overflow and a full drain.
 */
static void check_output_queue(void)
{
    Tunnel t = {0};
    unsigned char data[80000], out[80000];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (unsigned char) (i % 251);
    CHECK(!output_append(&t, data, 60000));
    output_read(&t, out, 12000);
    CHECK(!output_append(&t, data + 60000, 12000));
    CHECK(t.queue_head == 12000 && t.queue_cap == 65536);
    CHECK(output_append(&t, data, GUAC_MAX_QUEUE) == -1);
    CHECK(!output_append(&t, data + 72000, 8000));
    output_read(&t, out + 12000, 68000);
    CHECK(!memcmp(data, out, sizeof(data)));
    CHECK(!t.queue_len && !t.queue_head);
    free(t.queue);
}

int main(void)
{
    check_output_queue();
    alarm(15);
    App app = {0};
    pthread_mutex_init(&app.tunnel_lock, NULL);
    sem_init(&reader_waiting, 0, 0);
    struct lws_context_creation_info info = {0};
    info.port = CONTEXT_PORT_NO_LISTEN;
    app.context = lws_create_context(&info);
    CHECK(app.context);
    check_detach_during_output_wait(&app);
    check_handoff_between_fragments(&app);
    check_failed_reattach_unlocks_registry(&app);
    lws_context_destroy(app.context);
    sem_destroy(&reader_waiting);
    pthread_mutex_destroy(&app.tunnel_lock);
    puts("session queue and reattach checks passed");
    return 0;
}
