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

#define main guac_lite_program_main
#include "../src/guac-lite.c"
#undef main

#define CHECK(condition) do {                                               \
    if (!(condition)) {                                                     \
        fprintf(stderr, "quickconnect check failed at line %d: %s\n",      \
                __LINE__, #condition);                                      \
        return 1;                                                           \
    }                                                                       \
} while (0)

int main(void)
{
    App app;
    memset(&app, 0, sizeof(app));
    config_defaults(&app.cfg);
    CHECK(quick_parameter_allowed(&app, "hostname"));
    CHECK(!quick_parameter_allowed(&app, "recording-path"));
    CHECK(!quick_parameter_allowed(&app, "enable-drive"));

    /* Exercise administrator overrides independently of the defaults. */
    app.cfg.quickconnect_allowed[0] = '\0';
    copy_value(app.cfg.quickconnect_denied, sizeof(app.cfg.quickconnect_denied),
               "enable-drive,recording-path");
    pthread_mutex_init(&app.quick_lock, NULL);

    QuickConnection *q = quick_create(&app, "test-token",
        "ssh://alice:secret@example.test:2222/session?enable-sftp=true&x=hello%20world&password=query");
    CHECK(q);
    CHECK(!strcmp(q->protocol, "ssh"));
    CHECK(!strcmp(q->name, "ssh://alice@example.test:2222/"));
    CHECK(!strcmp(quick_parameter(q, "username"), "alice"));
    CHECK(!strcmp(quick_parameter(q, "password"), "secret"));
    CHECK(!strcmp(quick_parameter(q, "hostname"), "example.test"));
    CHECK(!strcmp(quick_parameter(q, "port"), "2222"));
    CHECK(!strcmp(quick_parameter(q, "enable-sftp"), "true"));
    CHECK(!strcmp(quick_parameter(q, "x"), "hello world"));
    CHECK(!quick_parameter(q, "recording-path")[0]);
    CHECK(quick_find(&app, q->identifier, "test-token") == q);

    QuickConnection *bad = quick_create(&app, "test-token", "ssh://host?missing-equals");
    CHECK(!bad);

    QuickConnection *literal = quick_create(&app, "test-token",
        "ssh://a+b:p+q@[::1]:2222/?password=ignored");
    CHECK(literal);
    CHECK(!strcmp(quick_parameter(literal, "username"), "a+b"));
    CHECK(!strcmp(quick_parameter(literal, "password"), "p+q"));
    CHECK(!strcmp(literal->name, "ssh://a+b@[::1]:2222/"));
    CHECK(!quick_create(&app, "test-token", "ssh://[::1]garbage/"));
    CHECK(!quick_create(&app, "test-token", "ssh://::1/"));
    CHECK(!quick_create(&app, "test-token", "ssh://user:bad%@[::1]/"));
    CHECK(!quick_create(&app, "test-token", "ssh://user:bad%00value@host/"));

    char *fields[GUAC_MAX_FIELDS] = {0};
    size_t count = 99, used = 99;
    static const unsigned char split_utf8[] = "4.test,1.\xc3;";
    CHECK(!guac_parse(split_utf8, sizeof(split_utf8) - 1, fields, &count, &used));
    CHECK(!count && !used);
    static const unsigned char complete_utf8[] = "4.test,1.\xc3\xa9;";
    CHECK(guac_parse(complete_utf8, sizeof(complete_utf8) - 1, fields, &count, &used));
    CHECK(count == 2 && !strcmp(fields[1], "\xc3\xa9"));
    free_fields(fields, count);

    pthread_mutex_lock(&app.quick_lock);
    while (app.quick_connections) {
        QuickConnection *next = app.quick_connections->next;
        quick_release(app.quick_connections);
        app.quick_connections = next;
    }
    pthread_mutex_unlock(&app.quick_lock);
    pthread_mutex_destroy(&app.quick_lock);
    return 0;
}
