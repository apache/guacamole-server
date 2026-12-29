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

#define _GNU_SOURCE

/*
 * guac-lite: a small native Guacamole web tier.
 *
 * This speaks the existing Guacamole protocol and Guacamole database schema. It
 * replaces the Java / servlet / Tomcat layer; guacd and its native protocol
 * plugins remain the protocol engine underneath.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <json-c/json.h>
#include <libwebsockets.h>
#include "db.h"
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define GUAC_MAX_TOKEN 128
#define GUAC_MAX_USER 256
#define GUAC_MAX_DATASOURCE 128
#define GUAC_MAX_PROTOCOL 64
#define GUAC_MAX_FIELD 16384
#define GUAC_MAX_FIELDS 256
#define GUAC_MAX_HTTP_BODY (1024U * 1024U)
#define GUAC_MAX_QUEUE (16U * 1024U * 1024U)
#define GUAC_OUTPUT_HIGH_WATERMARK (1024U * 1024U)
#define GUAC_WS_CHUNK 16384
#define GUAC_HEARTBEAT_SECONDS 5

typedef struct App App;
typedef struct Token Token;
typedef struct Tunnel Tunnel;
typedef struct QuickParam QuickParam;
typedef struct QuickConnection QuickConnection;

enum guac_output_state {
    GUAC_OUTPUT_LENGTH,
    GUAC_OUTPUT_VALUE,
    GUAC_OUTPUT_SEPARATOR
};

typedef struct {
    char properties[PATH_MAX];
    char web_root[PATH_MAX];
    char protocols_dir[PATH_MAX];
    char bind_host[NI_MAXHOST];
    char tls_cert[PATH_MAX], tls_key[PATH_MAX];
    int bind_port;
    char datasource[GUAC_MAX_DATASOURCE];
    char database_backend[32];
    char sqlite_path[PATH_MAX];
    char guacd_host[NI_MAXHOST];
    char guacd_port[32];
    char quickconnect_allowed[GUAC_MAX_FIELD];
    char quickconnect_denied[GUAC_MAX_FIELD];
    int session_timeout_minutes;
    int persistence_disabled, same_login_only, thumbnails_disabled;
    int detached_timeout, session_limit, invalid_policy;
} Config;

struct Token {
    char value[GUAC_MAX_TOKEN];
    char username[GUAC_MAX_USER];
    char datasource[GUAC_MAX_DATASOURCE];
    int user_id;
    time_t expires;
    Token *next;
};

struct QuickParam {
    char name[128];
    char value[GUAC_MAX_FIELD];
    QuickParam *next;
};

struct QuickConnection {
    char identifier[64];
    char owner_token[GUAC_MAX_TOKEN];
    char protocol[GUAC_MAX_PROTOCOL];
    char name[GUAC_MAX_FIELD];
    QuickParam *params;
    QuickConnection *next;
};

struct Tunnel {
    App *app;
    struct lws *wsi;
    int fd;
    pthread_t worker;
    int worker_started;
    int worker_finished;
    pthread_t reader;
    int reader_started;
    int reader_finished;
    pthread_mutex_t lock;
    pthread_cond_t input_cond;
    pthread_cond_t output_cond;
    int stop;
    int websocket_closed;
    int websocket_callback_finished;
    int websocket_callback_active;
    int destroying;
    int handshake_done;
    int handshake_failed;
    int upstream_closed;
    int detached;
    int reserved;
    struct timespec expires_at;
    int terminate_requested;
    int replay_buffering;
    int skip_partial_output;
    int history_finished;
    unsigned char *queue;
    /** Offset of the first unread byte in the circular output queue. */
    size_t queue_head;
    size_t queue_len;
    size_t queue_cap;
    unsigned char pong[256];
    size_t pong_len;
    enum guac_output_state output_state;
    size_t output_element_length;
    size_t output_value_remaining;
    size_t output_utf8_remaining;
    int output_boundary;
    int output_invalid;
    unsigned char reattach_uuid[256];
    size_t reattach_uuid_len;
    unsigned char *input_queue;
    size_t input_len;
    size_t input_cap;
    char uuid[64];
    char owner_token[GUAC_MAX_TOKEN];
    char username[GUAC_MAX_USER];
    char datasource[GUAC_MAX_DATASOURCE];
    char connection_id[64];
    char history_id[32];
    int user_id;
    time_t start_date;
    char protocol[GUAC_MAX_PROTOCOL];
    char width[32];
    char height[32];
    char dpi[32];
    Tunnel *next;
};

struct App {
    Config cfg;
    Db *db;
    pthread_mutex_t db_lock;
    pthread_mutex_t token_lock;
    Token *tokens;
    pthread_mutex_t tunnel_lock;
    Tunnel *tunnels;
    pthread_mutex_t quick_lock;
    QuickConnection *quick_connections;
    struct lws_context *context;
    volatile sig_atomic_t stop;
};

static App *signal_app;
/* A mutating API request owns db_lock until its transaction is complete. */
static _Thread_local App *transaction_app;
static _Thread_local int transaction_failed;
static void tunnel_close(Tunnel *t);
static void tunnel_maybe_destroy(Tunnel *t);
static void tunnel_request_stop(Tunnel *t, int handshake_failed);
static int tunnel_input_queue(Tunnel *t, const unsigned char *data, size_t len);
static void tunnel_finish_history(Tunnel *t);
static void tunnel_reap(App *app);
static void add_attributes(App *app, struct json_object *object, int kind,
                           const char *identifier);
static int user_id_for_name(App *app, const char *username);

struct http_pss {
    char path[PATH_MAX];
    char method[8];
    int post;
    size_t body_len;
    char *body;
    unsigned char *response;
    size_t response_len;
    size_t response_offset;
    const char *response_type;
    int response_status;
    int response_headers_sent;
    int serving_file;
};

struct ws_pss {
    char *uri_args[GUAC_MAX_FIELDS];
    size_t uri_arg_count;
    Tunnel *tunnel;
    unsigned char *receive_buffer;
    size_t receive_len;
    size_t receive_cap;
};

struct tunnel_worker_args {
    Tunnel *tunnel;
    struct ws_pss pss;
};

static void log_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
                       end[-1] == '\r' || end[-1] == '\n')) *--end = '\0';
    return s;
}

static void copy_value(char *dst, size_t size, const char *src)
{
    if (size) snprintf(dst, size, "%s", src ? src : "");
}

static void config_defaults(Config *c)
{
    memset(c, 0, sizeof(*c));

    /* Retention, cross-login attachment and previews require explicit opt-in. */
    c->persistence_disabled = 1;
    c->same_login_only = 1;
    c->thumbnails_disabled = 1;

    /* Restrict ad-hoc connections to endpoint and login information.
     * Additional protocol parameters require administrator opt-in. */
    copy_value(c->quickconnect_allowed, sizeof(c->quickconnect_allowed),
            "hostname,port,username,password");
    copy_value(c->properties, sizeof(c->properties), "/etc/guacamole/guacamole.properties");
    copy_value(c->web_root, sizeof(c->web_root), "/usr/local/share/guac-lite/web");
    copy_value(c->protocols_dir, sizeof(c->protocols_dir), "/usr/local/share/guac-lite/protocols");
    copy_value(c->bind_host, sizeof(c->bind_host), "127.0.0.1");
    c->bind_port = 8082;
    copy_value(c->datasource, sizeof(c->datasource), "sqlite");
    copy_value(c->database_backend, sizeof(c->database_backend), "sqlite");
    copy_value(c->sqlite_path, sizeof(c->sqlite_path), "/var/lib/guac-lite/guac-lite.db");
    copy_value(c->guacd_host, sizeof(c->guacd_host), "localhost");
    copy_value(c->guacd_port, sizeof(c->guacd_port), "4822");
    c->session_timeout_minutes = 10080;
}

static int policy_number(Config *c, const char *key, const char *value, int boolean)
{
    if (boolean && !strcmp(value, "true")) return 1;
    if (boolean && !strcmp(value, "false")) return 0;
    char *end;
    errno = 0;
    long n = strtol(value, &end, 10);
    if (!errno && *value && !*end && n >= 0 && n <= (boolean ? 1 : INT_MAX))
        return (int)n;
    log_msg("Invalid session setting %s", key);
    c->invalid_policy = 1;
    return 0;
}

static void config_key(Config *c, const char *key, const char *value)
{
    if (!strcmp(key, "web-root")) copy_value(c->web_root, sizeof(c->web_root), value);
    else if (!strcmp(key, "protocols-dir")) copy_value(c->protocols_dir, sizeof(c->protocols_dir), value);
    else if (!strcmp(key, "tls-certificate")) copy_value(c->tls_cert, sizeof(c->tls_cert), value);
    else if (!strcmp(key, "tls-private-key")) copy_value(c->tls_key, sizeof(c->tls_key), value);
    else if (!strcmp(key, "bind-host")) copy_value(c->bind_host, sizeof(c->bind_host), value);
    else if (!strcmp(key, "bind-port")) c->bind_port = atoi(value);
    else if (!strcmp(key, "guacd-hostname")) copy_value(c->guacd_host, sizeof(c->guacd_host), value);
    else if (!strcmp(key, "guacd-port")) copy_value(c->guacd_port, sizeof(c->guacd_port), value);
    else if (!strcmp(key, "database-backend")) copy_value(c->database_backend, sizeof(c->database_backend), value);
    else if (!strcmp(key, "sqlite-path")) copy_value(c->sqlite_path, sizeof(c->sqlite_path), value);
    else if (!strcmp(key, "quickconnect-allowed-parameters")) copy_value(c->quickconnect_allowed, sizeof(c->quickconnect_allowed), value);
    else if (!strcmp(key, "quickconnect-denied-parameters")) copy_value(c->quickconnect_denied, sizeof(c->quickconnect_denied), value);
    else if (!strcmp(key, "session-persistence")) c->persistence_disabled = !policy_number(c, key, value, 1);
    else if (!strcmp(key, "session-cross-browser")) c->same_login_only = !policy_number(c, key, value, 1);
    else if (!strcmp(key, "session-thumbnails")) c->thumbnails_disabled = !policy_number(c, key, value, 1);
    else if (!strcmp(key, "detached-session-timeout-seconds")) c->detached_timeout = policy_number(c, key, value, 0);
    else if (!strcmp(key, "max-sessions-per-user")) c->session_limit = policy_number(c, key, value, 0);
    else if (!strcmp(key, "api-session-timeout")) c->session_timeout_minutes = atoi(value);
}

static int config_load(Config *c)
{
    FILE *f = fopen(c->properties, "r");
    if (!f) { log_msg("cannot open properties file %s: %s", c->properties, strerror(errno)); return -1; }
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        char *p = trim(line);
        if (!*p || *p == '#') continue;
        char *sep = strchr(p, ':');
        char *eq = strchr(p, '=');
        if (!sep || (eq && eq < sep)) sep = eq;
        if (!sep) continue;
        *sep++ = '\0';
        config_key(c, trim(p), trim(sep));
    }
    fclose(f);
    if (c->invalid_policy) return -1;
    if (!!c->tls_cert[0] != !!c->tls_key[0]) {
        log_msg("Configure both tls-certificate and tls-private-key");
        return -1;
    }
    if (strcmp(c->database_backend, "sqlite")) {
        log_msg("unsupported database-backend (this build requires sqlite): %s",
                c->database_backend); return -1;
    }
    if (!c->sqlite_path[0]) {
        log_msg("sqlite-path is missing in %s", c->properties); return -1;
    }
    return 0;
}

static int db_connect(App *app)
{
    DbConfig config = {
        .backend = app->cfg.database_backend,
        .sqlite_path = app->cfg.sqlite_path
    };
    char error[512] = "unknown database error";
    app->db = db_open(&config, error, sizeof(error));
    if (!app->db) {
        log_msg("%s connection failed: %s", app->cfg.database_backend, error);
        return -1;
    }
    copy_value(app->cfg.datasource, sizeof(app->cfg.datasource),
               db_backend_name(app->db));
    return 0;
}

static DbResult *db_query(App *app, const char *sql, int nparams,
                          const char *const *params)
{
    char error[512] = "unknown database error";
    if (transaction_app != app) pthread_mutex_lock(&app->db_lock);
    DbResult *r = db_execute(app->db, sql, nparams, params, error, sizeof(error));
    if (transaction_app != app) pthread_mutex_unlock(&app->db_lock);
    if (!r) {
        if (transaction_app == app) transaction_failed = 1;
        log_msg("database query failed: %s", error);
        return NULL;
    }
    return r;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int jdbc_password_ok(App *app, const char *username, const char *password,
                            int *user_id)
{
    const char *params[] = {username};
    DbResult *r = db_query(app,
        "SELECT user_id, lower(hex(password_hash)), lower(hex(password_salt)), disabled "
        "FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id "
        "WHERE e.name=$1 AND e.type='USER'", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return 0; }
    *user_id = atoi(db_value(r, 0, 0));
    int disabled = !strcmp(db_value(r, 0, 3), "1");
    const char *stored = db_value(r, 0, 1);
    const char *salt_hex = db_value(r, 0, 2);
    size_t pass_len = strlen(password), salt_len = strlen(salt_hex);
    char *salt_upper = malloc(salt_len + 1);
    unsigned char digest[EVP_MAX_MD_SIZE]; unsigned int digest_len = 0;
    int ok = 0;
    if (salt_upper && pass_len + salt_len < GUAC_MAX_FIELD) {
        for (size_t i = 0; i < salt_len; i++)
            salt_upper[i] = (char)(salt_hex[i] >= 'a' && salt_hex[i] <= 'f' ? salt_hex[i] - 32 : salt_hex[i]);
        salt_upper[salt_len] = '\0';
        EVP_MD_CTX *ctx = EVP_MD_CTX_new();
        if (ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
            EVP_DigestUpdate(ctx, password, pass_len) == 1 &&
            EVP_DigestUpdate(ctx, salt_upper, salt_len) == 1 &&
            EVP_DigestFinal_ex(ctx, digest, &digest_len) == 1) {
            char calculated[EVP_MAX_MD_SIZE * 2 + 1];
            for (unsigned int i = 0; i < digest_len; i++) snprintf(calculated + i * 2, 3, "%02x", digest[i]);
            calculated[digest_len * 2] = '\0';
            ok = strlen(stored) == digest_len * 2 && CRYPTO_memcmp(calculated, stored, digest_len * 2) == 0;
        }
        EVP_MD_CTX_free(ctx);
    }
    free(salt_upper); db_result_free(r);
    return ok && !disabled;
}

static int password_hash_hex(const char *password, const char *salt_hex,
                             char *hash_hex, size_t hash_cap)
{
    size_t pass_len = strlen(password), salt_len = strlen(salt_hex);
    if (salt_len + 1 > GUAC_MAX_FIELD || pass_len + salt_len >= GUAC_MAX_FIELD || hash_cap < EVP_MAX_MD_SIZE * 2 + 1) return -1;
    char *salt_upper = malloc(salt_len + 1); if (!salt_upper) return -1;
    for (size_t i = 0; i < salt_len; i++) salt_upper[i] = (char)(salt_hex[i] >= 'a' && salt_hex[i] <= 'f' ? salt_hex[i] - 32 : salt_hex[i]);
    salt_upper[salt_len] = '\0';
    unsigned char digest[EVP_MAX_MD_SIZE]; unsigned int digest_len = 0; int ok = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
        EVP_DigestUpdate(ctx, password, pass_len) == 1 &&
        EVP_DigestUpdate(ctx, salt_upper, salt_len) == 1 &&
        EVP_DigestFinal_ex(ctx, digest, &digest_len) == 1) {
        for (unsigned int i = 0; i < digest_len; i++) snprintf(hash_hex + i * 2, 3, "%02x", digest[i]);
        hash_hex[digest_len * 2] = '\0'; ok = 1;
    }
    EVP_MD_CTX_free(ctx); free(salt_upper); return ok ? 0 : -1;
}

static int random_hex(char *out, size_t out_size, size_t bytes)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char data[64];
    if (!out || !out_size || bytes > sizeof(data) ||
        bytes > (out_size - 1) / 2 || RAND_bytes(data, (int)bytes) != 1)
        return -1;
    for (size_t i = 0; i < bytes; i++) {
        out[i * 2] = hex[data[i] >> 4];
        out[i * 2 + 1] = hex[data[i] & 0x0f];
    }
    out[bytes * 2] = '\0';
    return 0;
}

static Token *token_find_locked(App *app, const char *value)
{
    time_t now = time(NULL);
    for (Token *t = app->tokens; t; t = t->next)
        if (!strcmp(t->value, value) && (!t->expires || t->expires >= now)) return t;
    return NULL;
}

static Token *token_lookup(App *app, const char *value)
{
    if (!value || !*value) return NULL;
    pthread_mutex_lock(&app->token_lock);
    Token *found = token_find_locked(app, value);
    pthread_mutex_unlock(&app->token_lock);
    return found;
}

/* Copy token data while holding the token registry lock. WebSocket handshakes
 * run in worker threads and must not retain a pointer that logout can free. */
static int token_snapshot(App *app, const char *value, Token *snapshot)
{
    if (!value || !*value || !snapshot) return 0;
    pthread_mutex_lock(&app->token_lock);
    Token *found = token_find_locked(app, value);
    if (found) {
        *snapshot = *found;
        snapshot->next = NULL;
    }
    pthread_mutex_unlock(&app->token_lock);
    return found != NULL;
}

static int url_decode(const char *src, size_t len, char *dst, size_t cap);
static int uri_decode(const char *src, size_t len, char *dst, size_t cap);

static int quick_list_contains(const char *list, const char *name)
{
    if (!list[0]) return 0;
    char copy[GUAC_MAX_FIELD]; copy_value(copy, sizeof(copy), list);
    char *save = NULL;
    for (char *item = strtok_r(copy, ",", &save); item; item = strtok_r(NULL, ",", &save))
        if (!strcmp(trim(item), name)) return 1;
    return 0;
}

static QuickConnection *quick_find(App *app, const char *identifier, const char *token)
{
    QuickConnection *found = NULL;
    pthread_mutex_lock(&app->quick_lock);
    for (QuickConnection *q = app->quick_connections; q; q = q->next) {
        if (!strcmp(q->identifier, identifier) && !strcmp(q->owner_token, token)) {
            found = q;
            break;
        }
    }
    pthread_mutex_unlock(&app->quick_lock);
    return found;
}

static const char *quick_parameter(QuickConnection *q, const char *name)
{
    for (QuickParam *p = q ? q->params : NULL; p; p = p->next)
        if (!strcmp(p->name, name)) return p->value;
    return "";
}

static int quick_parameter_allowed(App *app, const char *name)
{
    if (app->cfg.quickconnect_allowed[0] && !quick_list_contains(app->cfg.quickconnect_allowed, name)) return 0;
    return !quick_list_contains(app->cfg.quickconnect_denied, name);
}

static int quick_add_parameter(App *app, QuickConnection *q, const char *name, const char *value)
{
    if (!name[0] || !quick_parameter_allowed(app, name) || strlen(name) >= 128) return 0;
    QuickParam *p = calloc(1, sizeof(*p));
    if (!p) return -1;
    copy_value(p->name, sizeof(p->name), name);
    copy_value(p->value, sizeof(p->value), value);
    p->next = q->params; q->params = p;
    return 0;
}

static void quick_release(QuickConnection *q)
{
    while (q && q->params) { QuickParam *p = q->params; q->params = p->next; free(p); }
    free(q);
}

static QuickConnection *quick_create(App *app, const char *owner_token, const char *uri)
{
    const char *scheme_end = strstr(uri, "://");
    if (!scheme_end || scheme_end == uri || (size_t)(scheme_end - uri) >= GUAC_MAX_PROTOCOL) return NULL;
    QuickConnection *q = calloc(1, sizeof(*q));
    if (!q) return NULL;
    memcpy(q->protocol, uri, (size_t)(scheme_end - uri)); q->protocol[scheme_end - uri] = '\0';
    const char *authority = scheme_end + 3, *query_start = strchr(authority, '?'), *end = strpbrk(authority, "/?");
    size_t authority_len = end ? (size_t)(end - authority) : strlen(authority);
    char *auth = strndup(authority, authority_len);
    if (!auth) { quick_release(q); return NULL; }
    char info_user[GUAC_MAX_FIELD] = "", info_pass[GUAC_MAX_FIELD] = "";
    int has_info_user = 0, has_info_pass = 0;
    char *at = strrchr(auth, '@'); char *hostport = at ? at + 1 : auth;
    if (at) {
        *at = '\0'; char *colon = strchr(auth, ':');
        if (colon) { *colon++ = '\0'; if (uri_decode(auth, strlen(auth), info_user, sizeof(info_user)) < 0 || uri_decode(colon, strlen(colon), info_pass, sizeof(info_pass)) < 0) { free(auth); quick_release(q); return NULL; } }
        else if (uri_decode(auth, strlen(auth), info_user, sizeof(info_user)) < 0) { free(auth); quick_release(q); return NULL; }
        has_info_user = 1; has_info_pass = colon != NULL;
    }
    char *port = NULL;
    if (*hostport == '[') {
        char *close = strchr(hostport, ']');
        if (!close || (close[1] && close[1] != ':')) { free(auth); quick_release(q); return NULL; }
        if (close[1] == ':') port = close + 2;
        *close = '\0';
        hostport++;
    } else {
        char *colon = strrchr(hostport, ':');
        if (colon && strchr(hostport, ':') != colon) { free(auth); quick_release(q); return NULL; }
        if (colon) { *colon = '\0'; port = colon + 1; }
    }
    if (!*hostport) { free(auth); quick_release(q); return NULL; }
    char host[GUAC_MAX_FIELD]; if (uri_decode(hostport, strlen(hostport), host, sizeof(host)) < 0) { free(auth); quick_release(q); return NULL; }
    if (quick_add_parameter(app, q, "hostname", host) < 0) { free(auth); quick_release(q); return NULL; }
    if (!quick_parameter(q, "hostname")[0]) { free(auth); quick_release(q); return NULL; }
    if (port && *port && quick_add_parameter(app, q, "port", port) < 0) { free(auth); quick_release(q); return NULL; }
    if (query_start) {
        char *query = strdup(query_start + 1), *save = NULL;
        if (!query) { free(auth); quick_release(q); return NULL; }
        for (char *part = strtok_r(query, "&", &save); part; part = strtok_r(NULL, "&", &save)) {
            char *eq = strchr(part, '='); if (!eq) { free(query); free(auth); quick_release(q); return NULL; } *eq++ = '\0'; char key[128], value[GUAC_MAX_FIELD];
            if (url_decode(part, strlen(part), key, sizeof(key)) < 0 || url_decode(eq, strlen(eq), value, sizeof(value)) < 0) { free(query); free(auth); quick_release(q); return NULL; }
            if (quick_add_parameter(app, q, key, value) < 0) { free(query); free(auth); quick_release(q); return NULL; }
        }
        free(query);
    }
    if (has_info_user && quick_add_parameter(app, q, "username", info_user) < 0) { free(auth); quick_release(q); return NULL; }
    if (has_info_pass && quick_add_parameter(app, q, "password", info_pass) < 0) { free(auth); quick_release(q); return NULL; }
    if (random_hex(q->identifier, sizeof(q->identifier), 16)) {
        free(auth);
        quick_release(q);
        return NULL;
    }
    copy_value(q->owner_token, sizeof(q->owner_token), owner_token);
    const char *effective_host = quick_parameter(q, "hostname");
    int ipv6 = strchr(effective_host, ':') != NULL;
    snprintf(q->name, sizeof(q->name), "%s://%s%s%s%s%s%s%s/", q->protocol,
             quick_parameter(q, "username")[0] ? quick_parameter(q, "username") : "",
             quick_parameter(q, "username")[0] ? "@" : "", ipv6 ? "[" : "",
             effective_host, ipv6 ? "]" : "",
             quick_parameter(q, "port")[0] ? ":" : "", quick_parameter(q, "port"));
    pthread_mutex_lock(&app->quick_lock); q->next = app->quick_connections; app->quick_connections = q; pthread_mutex_unlock(&app->quick_lock);
    free(auth); return q;
}

static Token *token_create(App *app, const char *username, int user_id)
{
    Token *t = calloc(1, sizeof(*t)); if (!t) return NULL;
    if (random_hex(t->value, sizeof(t->value), 32)) {
        free(t);
        return NULL;
    }
    copy_value(t->username, sizeof(t->username), username);
    copy_value(t->datasource, sizeof(t->datasource), app->cfg.datasource);
    t->user_id = user_id;
    t->expires = app->cfg.session_timeout_minutes > 0
               ? time(NULL) + (time_t)app->cfg.session_timeout_minutes * 60
               : 0;
    pthread_mutex_lock(&app->token_lock); t->next = app->tokens; app->tokens = t; pthread_mutex_unlock(&app->token_lock);
    return t;
}

static void token_remove(App *app, const char *value)
{
    pthread_mutex_lock(&app->token_lock);
    Token **pp = &app->tokens;
    while (*pp) {
        if (!strcmp((*pp)->value, value)) { Token *dead = *pp; *pp = dead->next; free(dead); break; }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&app->token_lock);
}

static int decode_url_component(const char *src, size_t len, char *dst,
                                 size_t cap, int form_encoded)
{
    if (!cap) return -1;
    size_t out = 0;
    for (size_t i = 0; i < len; i++) {
        if (out + 1 >= cap) return -1;
        if (src[i] == '+' && form_encoded) dst[out++] = ' ';
        else if (src[i] == '%') {
            if (i + 2 >= len) return -1;
            int hi = hex_value(src[i + 1]), lo = hex_value(src[i + 2]);
            if (hi < 0 || lo < 0 || (!hi && !lo)) return -1;
            dst[out++] = (char)((hi << 4) | lo); i += 2;
        } else dst[out++] = src[i];
    }
    dst[out] = '\0'; return (int)out;
}

static int url_decode(const char *src, size_t len, char *dst, size_t cap)
{ return decode_url_component(src, len, dst, cap, 1); }

static int uri_decode(const char *src, size_t len, char *dst, size_t cap)
{ return decode_url_component(src, len, dst, cap, 0); }

static int form_value(const char *body, const char *name, char *out, size_t cap)
{
    size_t name_len = strlen(name); const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&'); size_t len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        if (eq && (size_t)(eq - p) == name_len && !strncmp(p, name, name_len))
            return url_decode(eq + 1, len - (size_t)(eq - p) - 1, out, cap) >= 0;
        p = amp ? amp + 1 : NULL;
    }
    if (cap)
        *out = '\0';
    return 0;
}

static size_t utf8_codepoints(const unsigned char *s, size_t len)
{
    size_t n = 0;
    for (size_t i = 0; i < len;) {
        unsigned char c = s[i++];
        if ((c & 0x80) == 0) { n++; continue; }
        size_t extra = (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 0;
        if (extra && i + extra <= len) i += extra;
        n++;
    }
    return n;
}

static int guac_field_end(const unsigned char *buf, size_t len, size_t pos,
                          size_t *value_start, size_t *value_end)
{
    if (pos >= len || buf[pos] < '0' || buf[pos] > '9') return 0;
    size_t number = 0;
    while (pos < len && buf[pos] >= '0' && buf[pos] <= '9') {
        size_t digit = (size_t)(buf[pos++] - '0');
        if (number > (GUAC_MAX_QUEUE - digit) / 10) return 0;
        number = number * 10 + digit;
    }
    if (pos >= len || buf[pos] != '.')
        return 0;
    pos++;
    *value_start = pos; size_t cp = 0;
    while (pos < len && cp < number) {
        unsigned char c = buf[pos++];
        size_t extra = (c & 0x80) == 0 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 0;
        if ((c >= 0x80 && (!extra || c < 0xc2 || c > 0xf4)) || extra > len - pos) return 0;
        for (size_t i = 0; i < extra; i++)
            if ((buf[pos + i] & 0xc0) != 0x80) return 0;
        pos += extra;
        cp++;
    }
    if (cp != number)
        return 0;
    *value_end = pos;
    return 1;
}

static int guac_instruction_end(const unsigned char *buf, size_t len, size_t *end)
{
    size_t pos = 0;
    for (;;) {
        size_t a, b; if (!guac_field_end(buf, len, pos, &a, &b)) return 0; pos = b;
        if (pos >= len) return 0;
        if (buf[pos] == ';') { *end = pos + 1; return 1; }
        if (buf[pos++] != ',') return 0;
    }
}

static int guac_parse(const unsigned char *buf, size_t len, char **fields,
                      size_t *count, size_t *used)
{
    size_t pos = 0, n = 0;
    *count = *used = 0;
    while (n < GUAC_MAX_FIELDS) {
        size_t a, b;
        if (!guac_field_end(buf, len, pos, &a, &b)) goto fail;
        fields[n] = malloc(b - a + 1); if (!fields[n]) goto fail;
        memcpy(fields[n], buf + a, b - a); fields[n++][b - a] = '\0'; pos = b;
        if (pos >= len) goto fail;
        if (buf[pos] == ';') { *count = n; *used = pos + 1; return 1; }
        if (buf[pos++] != ',') goto fail;
    }
fail:
    for (size_t i = 0; i < n; i++)
        free(fields[i]);
    return 0;
}

static void free_fields(char **fields, size_t count)
{ for (size_t i = 0; i < count; i++) free(fields[i]); }

static int guac_encode(unsigned char *out, size_t cap, const char *opcode,
                       size_t argc, const char *const *args)
{
    const char *values[GUAC_MAX_FIELDS]; if (argc + 1 > GUAC_MAX_FIELDS) return -1;
    values[0] = opcode; for (size_t i = 0; i < argc; i++) values[i + 1] = args[i] ? args[i] : "";
    size_t used = 0;
    for (size_t i = 0; i < argc + 1; i++) {
        size_t bytes = strlen(values[i]), cps = utf8_codepoints((const unsigned char *)values[i], bytes);
        int n = snprintf((char *)out + used, cap > used ? cap - used : 0, "%zu.%s%c", cps, values[i], i + 1 == argc + 1 ? ';' : ',');
        if (n < 0 || (size_t)n >= cap - used)
            return -1;
        used += (size_t)n;
    }
    return (int)used;
}

static int send_full(int fd, const unsigned char *buf, size_t len)
{
    while (len) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_instruction_fd(int fd, const char *opcode, size_t argc, const char *const *args)
{
    unsigned char buf[64 * 1024]; int len = guac_encode(buf, sizeof(buf), opcode, argc, args);
    return len < 0 ? -1 : send_full(fd, buf, (size_t)len);
}

static int read_instruction_fd(int fd, unsigned char **out, size_t *out_len)
{
    size_t cap = 8192, len = 0; unsigned char *buf = malloc(cap); if (!buf) return -1;
    while (len < GUAC_MAX_QUEUE) {
        size_t end; if (guac_instruction_end(buf, len, &end)) { *out = buf; *out_len = len; return 0; }
        if (len == cap) {
            cap *= 2; if (cap > GUAC_MAX_QUEUE) cap = GUAC_MAX_QUEUE;
            unsigned char *grown = realloc(buf, cap); if (!grown) { free(buf); return -1; } buf = grown;
        }
        ssize_t n = recv(fd, buf + len, cap - len, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            free(buf);
            return -1;
        }
        len += (size_t)n;
    }
    free(buf); return -1;
}

static int connect_tcp(const char *host, const char *port)
{
    struct addrinfo hints, *res = NULL, *it; memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM; hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &res)) return -1;
    int fd = -1;
    for (it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol); if (fd < 0) continue;
        if (!connect(fd, it->ai_addr, it->ai_addrlen))
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res); return fd;
}

static char *json_string(struct json_object *obj)
{
    const char *s = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    char *copy = strdup(s ? s : "null"); json_object_put(obj); return copy;
}

static void json_str(struct json_object *obj, const char *key, const char *value)
{ if (value) json_object_object_add(obj, key, json_object_new_string(value)); }

static char *error_json(const char *message)
{
    struct json_object *o = json_object_new_object(); json_str(o, "message", message);
    json_str(o, "type", "GUACAMOLE_SERVER_ERROR"); json_object_object_add(o, "status", json_object_new_int(500));
    return json_string(o);
}

static char *auth_error_json(const char *message, const char *type, int credentials)
{
    struct json_object *o = json_object_new_object(), *translated = json_object_new_object();
    json_str(o, "message", message); json_str(translated, "key", "APP.TEXT_UNTRANSLATED");
    struct json_object *variables = json_object_new_object(); json_str(variables, "MESSAGE", message);
    json_object_object_add(translated, "variables", variables); json_object_object_add(o, "translatableMessage", translated);
    json_object_object_add(o, "statusCode", json_object_new_null());
    if (credentials) {
        struct json_object *expected = json_object_new_array(), *username = json_object_new_object(), *password = json_object_new_object();
        json_str(username, "name", "username"); json_str(username, "type", "USERNAME");
        json_str(password, "name", "password"); json_str(password, "type", "PASSWORD");
        json_object_array_add(expected, username); json_object_array_add(expected, password); json_object_object_add(o, "expected", expected);
    } else json_object_object_add(o, "expected", json_object_new_null());
    json_object_object_add(o, "patches", json_object_new_null()); json_str(o, "type", type); return json_string(o);
}

static struct json_object *parse_json_body(const char *body)
{
    if (!body || !*body) return NULL;
    struct json_object *object = json_tokener_parse(body);
    if (!object || json_object_get_type(object) != json_type_object) {
        if (object) json_object_put(object);
        return NULL;
    }
    return object;
}

static const char *json_text_field(struct json_object *object, const char *name)
{
    struct json_object *value = NULL;
    if (!object || !json_object_object_get_ex(object, name, &value) ||
        json_object_get_type(value) != json_type_string) return NULL;
    return json_object_get_string(value);
}

static int json_bool_field(struct json_object *object, const char *name, int fallback)
{
    struct json_object *value = NULL;
    if (!object || !json_object_object_get_ex(object, name, &value)) return fallback;
    return json_object_get_boolean(value) ? 1 : 0;
}

static int user_system_admin(App *app, int user_id)
{
    char id[32]; snprintf(id, sizeof(id), "%d", user_id); const char *params[] = {id};
    DbResult *r = db_query(app, "SELECT 1 FROM guacamole_system_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 AND p.permission='ADMINISTER' LIMIT 1", 1, params);
    int yes = r && db_rows(r) > 0; if (r) db_result_free(r); return yes;
}

static int user_system_permission(App *app, int user_id, const char *permission)
{
    if (user_system_admin(app, user_id)) return 1;
    char id[32]; snprintf(id, sizeof(id), "%d", user_id); const char *params[] = {id, permission};
    DbResult *r = db_query(app,
        "SELECT 1 FROM guacamole_system_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id "
        "WHERE u.user_id=$1 AND p.permission=$2 LIMIT 1", 2, params);
    int yes = r && db_rows(r) > 0; if (r) db_result_free(r); return yes;
}

static int valid_string_map(struct json_object *object)
{
    if (!object) return 1;
    if (json_object_get_type(object) != json_type_object) return 0;
    json_object_object_foreach(object, name, value) {
        (void)name;
        if (value && json_object_get_type(value) != json_type_string) return 0;
    }
    return 1;
}

static int replace_attributes(App *app, int kind, const char *identifier,
                              struct json_object *attributes)
{
    if (!valid_string_map(attributes)) return -1;
    const char *delete_sql = NULL, *insert_sql = NULL;
    switch (kind) {
    case 1:
        delete_sql = "DELETE FROM guacamole_connection_attribute WHERE connection_id=$1";
        insert_sql = "INSERT INTO guacamole_connection_attribute (connection_id,attribute_name,attribute_value) VALUES ($1,$2,$3)";
        break;
    case 2:
        delete_sql = "DELETE FROM guacamole_connection_group_attribute WHERE connection_group_id=$1";
        insert_sql = "INSERT INTO guacamole_connection_group_attribute (connection_group_id,attribute_name,attribute_value) VALUES ($1,$2,$3)";
        break;
    case 3:
        delete_sql = "DELETE FROM guacamole_user_attribute WHERE user_id=$1";
        insert_sql = "INSERT INTO guacamole_user_attribute (user_id,attribute_name,attribute_value) VALUES ($1,$2,$3)";
        break;
    case 4:
        delete_sql = "DELETE FROM guacamole_sharing_profile_attribute WHERE sharing_profile_id=$1";
        insert_sql = "INSERT INTO guacamole_sharing_profile_attribute (sharing_profile_id,attribute_name,attribute_value) VALUES ($1,$2,$3)";
        break;
    case 5:
        delete_sql = "DELETE FROM guacamole_user_group_attribute WHERE user_group_id=$1";
        insert_sql = "INSERT INTO guacamole_user_group_attribute (user_group_id,attribute_name,attribute_value) VALUES ($1,$2,$3)";
        break;
    default: return -1;
    }
    const char *delete_params[] = {identifier}; DbResult *r = db_query(app, delete_sql, 1, delete_params);
    if (!r)
        return -1;
    db_result_free(r);
    if (!attributes || json_object_get_type(attributes) != json_type_object) return 0;
    json_object_object_foreach(attributes, name, value) {
        if (json_object_get_type(value) != json_type_string) continue;
        const char *params[] = {identifier, name, json_object_get_string(value)};
        r = db_query(app, insert_sql, 3, params);
        if (!r)
            return -1;
        db_result_free(r);
    }
    return 0;
}

static int replace_parameters(App *app, const char *identifier,
                              struct json_object *parameters)
{
    if (!valid_string_map(parameters)) return -1;
    const char *delete_params[] = {identifier}; DbResult *r = db_query(app,
        "DELETE FROM guacamole_connection_parameter WHERE connection_id=$1", 1, delete_params);
    if (!r)
        return -1;
    db_result_free(r);
    if (!parameters || json_object_get_type(parameters) != json_type_object) return 0;
    json_object_object_foreach(parameters, name, value) {
        if (json_object_get_type(value) != json_type_string) continue;
        const char *params[] = {identifier, name, json_object_get_string(value)};
        r = db_query(app,
            "INSERT INTO guacamole_connection_parameter (connection_id,parameter_name,parameter_value) VALUES ($1,$2,$3)",
            3, params);
        if (!r)
            return -1;
        db_result_free(r);
    }
    return 0;
}

static void permission_map_add(struct json_object *root, const char *key,
                               const char *identifier, const char *permission)
{
    struct json_object *map = NULL;
    if (!json_object_object_get_ex(root, key, &map)) { map = json_object_new_object(); json_object_object_add(root, key, map); }
    struct json_object *set = NULL;
    if (!json_object_object_get_ex(map, identifier, &set)) { set = json_object_new_array(); json_object_object_add(map, identifier, set); }
    json_object_array_add(set, json_object_new_string(permission));
}

static char *permissions_json(App *app, int user_id)
{
    struct json_object *root = json_object_new_object();
    const char *maps[] = {"connectionPermissions", "connectionGroupPermissions", "sharingProfilePermissions",
                          "activeConnectionPermissions", "userPermissions", "userGroupPermissions"};
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) json_object_object_add(root, maps[i], json_object_new_object());
    json_object_object_add(root, "systemPermissions", json_object_new_array());
    char id[32]; snprintf(id, sizeof(id), "%d", user_id); const char *params[] = {id}; DbResult *r;
    r = db_query(app, "SELECT p.connection_id, p.permission FROM guacamole_connection_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 ORDER BY p.connection_id, p.permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "connectionPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT p.connection_group_id, p.permission FROM guacamole_connection_group_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 ORDER BY p.connection_group_id, p.permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "connectionGroupPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT p.sharing_profile_id, p.permission FROM guacamole_sharing_profile_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 ORDER BY p.sharing_profile_id, p.permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "sharingProfilePermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT e.name, p.permission FROM guacamole_user_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id JOIN guacamole_user affected ON affected.user_id=p.affected_user_id JOIN guacamole_entity e ON e.entity_id=affected.entity_id WHERE u.user_id=$1 ORDER BY e.name, p.permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "userPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT e.name, p.permission FROM guacamole_user_group_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id JOIN guacamole_user_group affected ON affected.user_group_id=p.affected_user_group_id JOIN guacamole_entity e ON e.entity_id=affected.entity_id WHERE u.user_id=$1 ORDER BY e.name, p.permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "userGroupPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT p.permission FROM guacamole_system_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 ORDER BY p.permission", 1, params);
    if (r) {
        struct json_object *a = NULL; json_object_object_get_ex(root, "systemPermissions", &a);
        for (int i = 0; i < db_rows(r); i++)
            json_object_array_add(a,
                    json_object_new_string(db_value(r, i, 0)));
        db_result_free(r);
    }
    return json_string(root);
}

static int entity_identifier_id(App *app, const char *identifier, int group, char *out, size_t out_size)
{
    const char *params[] = {identifier};
    DbResult *r = db_query(app, group ?
        "SELECT g.user_group_id FROM guacamole_user_group g JOIN guacamole_entity e ON e.entity_id=g.entity_id WHERE e.name=$1 AND e.type='USER_GROUP'" :
        "SELECT u.user_id FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id WHERE e.name=$1 AND e.type='USER'", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return -1; }
    copy_value(out, out_size, db_value(r, 0, 0)); db_result_free(r); return 0;
}

static int user_entity_for_id(App *app, int user_id, char *out, size_t out_size)
{
    char id[32]; snprintf(id, sizeof(id), "%d", user_id); const char *params[] = {id};
    DbResult *r = db_query(app, "SELECT entity_id FROM guacamole_user WHERE user_id=$1", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return -1; }
    copy_value(out, out_size, db_value(r, 0, 0)); db_result_free(r); return 0;
}

static int entity_for_identifier(App *app, const char *identifier, int group,
                                 char *out, size_t out_size)
{
    const char *params[] = {identifier};
    DbResult *r = db_query(app, group ?
        "SELECT g.entity_id FROM guacamole_user_group g JOIN guacamole_entity e ON e.entity_id=g.entity_id WHERE e.name=$1 AND e.type='USER_GROUP'" :
        "SELECT u.entity_id FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id WHERE e.name=$1 AND e.type='USER'", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return -1; }
    copy_value(out, out_size, db_value(r, 0, 0)); db_result_free(r); return 0;
}

static char *group_permissions_json(App *app, const char *entity_id)
{
    struct json_object *root = json_object_new_object();
    const char *maps[] = {"connectionPermissions", "connectionGroupPermissions", "sharingProfilePermissions", "activeConnectionPermissions", "userPermissions", "userGroupPermissions"};
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) json_object_object_add(root, maps[i], json_object_new_object());
    json_object_object_add(root, "systemPermissions", json_object_new_array()); const char *params[] = {entity_id}; DbResult *r;
    r = db_query(app, "SELECT connection_id,permission FROM guacamole_connection_permission WHERE entity_id=$1 ORDER BY connection_id,permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "connectionPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT connection_group_id,permission FROM guacamole_connection_group_permission WHERE entity_id=$1 ORDER BY connection_group_id,permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "connectionGroupPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT sharing_profile_id,permission FROM guacamole_sharing_profile_permission WHERE entity_id=$1 ORDER BY sharing_profile_id,permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "sharingProfilePermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT e.name,permission FROM guacamole_user_permission p JOIN guacamole_user affected ON affected.user_id=p.affected_user_id JOIN guacamole_entity e ON e.entity_id=affected.entity_id WHERE p.entity_id=$1 ORDER BY e.name,permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "userPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    r = db_query(app, "SELECT e.name,permission FROM guacamole_user_group_permission p JOIN guacamole_user_group affected ON affected.user_group_id=p.affected_user_group_id JOIN guacamole_entity e ON e.entity_id=affected.entity_id WHERE p.entity_id=$1 ORDER BY e.name,permission", 1, params);
    if (r) { for (int i = 0; i < db_rows(r); i++) permission_map_add(root, "userGroupPermissions", db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    return json_string(root);
}

static char *permissions_patch(App *app, int acting_user_id, const char *target_entity_id,
                               const char *body, int *status)
{
    if (!user_system_admin(app, acting_user_id)) { *status = 403; return error_json("Permission denied."); }
    struct json_object *patches = body && *body ? json_tokener_parse(body) : NULL;
    if (!patches || json_object_get_type(patches) != json_type_array) {
        if (patches)
            json_object_put(patches);
        *status = 400;
        return error_json("A JSON permission patch is required.");
    }
    size_t count = json_object_array_length(patches);
    for (size_t i = 0; i < count; i++) {
        struct json_object *entry = json_object_array_get_idx(patches, i), *op_obj = NULL, *path_obj = NULL, *value_obj = NULL;
        if (!entry || json_object_get_type(entry) != json_type_object || !json_object_object_get_ex(entry, "op", &op_obj) || !json_object_object_get_ex(entry, "path", &path_obj) || !json_object_object_get_ex(entry, "value", &value_obj)) continue;
        const char *op = json_object_get_string(op_obj), *path = json_object_get_string(path_obj), *value = json_object_get_string(value_obj);
        if (!op || !path || !value || (strcmp(op, "add") && strcmp(op, "remove")) || path[0] != '/') {
            json_object_put(patches); *status = 400; return error_json("Invalid permission patch.");
        }
        char path_copy[PATH_MAX]; copy_value(path_copy, sizeof(path_copy), path); char *slash = strchr(path_copy + 1, '/');
        char *category = path_copy + 1, *object_id = NULL; if (slash) { *slash = '\0'; object_id = slash + 1; }
        const char *insert_sql = NULL, *delete_sql = NULL; char affected_id[64]; const char *params[4]; int nparams = 0;
        if (!strcmp(category, "systemPermissions") && !object_id) {
            insert_sql = "INSERT INTO guacamole_system_permission (entity_id,permission) VALUES ($1,$2) ON CONFLICT DO NOTHING";
            delete_sql = "DELETE FROM guacamole_system_permission WHERE entity_id=$1 AND permission=$2";
            params[0] = target_entity_id; params[1] = value; nparams = 2;
        } else if (object_id && !strcmp(category, "connectionPermissions")) {
            insert_sql = "INSERT INTO guacamole_connection_permission (entity_id,connection_id,permission) VALUES ($1,$2,$3) ON CONFLICT DO NOTHING";
            delete_sql = "DELETE FROM guacamole_connection_permission WHERE entity_id=$1 AND connection_id=$2 AND permission=$3";
            params[0] = target_entity_id; params[1] = object_id; params[2] = value; nparams = 3;
        } else if (object_id && !strcmp(category, "connectionGroupPermissions")) {
            insert_sql = "INSERT INTO guacamole_connection_group_permission (entity_id,connection_group_id,permission) VALUES ($1,$2,$3) ON CONFLICT DO NOTHING";
            delete_sql = "DELETE FROM guacamole_connection_group_permission WHERE entity_id=$1 AND connection_group_id=$2 AND permission=$3";
            params[0] = target_entity_id; params[1] = object_id; params[2] = value; nparams = 3;
        } else if (object_id && !strcmp(category, "sharingProfilePermissions")) {
            insert_sql = "INSERT INTO guacamole_sharing_profile_permission (entity_id,sharing_profile_id,permission) VALUES ($1,$2,$3) ON CONFLICT DO NOTHING";
            delete_sql = "DELETE FROM guacamole_sharing_profile_permission WHERE entity_id=$1 AND sharing_profile_id=$2 AND permission=$3";
            params[0] = target_entity_id; params[1] = object_id; params[2] = value; nparams = 3;
        } else if (object_id && !strcmp(category, "userPermissions")) {
            if (entity_identifier_id(app, object_id, 0, affected_id, sizeof(affected_id))) continue;
            insert_sql = "INSERT INTO guacamole_user_permission (entity_id,affected_user_id,permission) VALUES ($1,$2,$3) ON CONFLICT DO NOTHING";
            delete_sql = "DELETE FROM guacamole_user_permission WHERE entity_id=$1 AND affected_user_id=$2 AND permission=$3";
            params[0] = target_entity_id; params[1] = affected_id; params[2] = value; nparams = 3;
        } else if (object_id && !strcmp(category, "userGroupPermissions")) {
            if (entity_identifier_id(app, object_id, 1, affected_id, sizeof(affected_id))) continue;
            insert_sql = "INSERT INTO guacamole_user_group_permission (entity_id,affected_user_group_id,permission) VALUES ($1,$2,$3) ON CONFLICT DO NOTHING";
            delete_sql = "DELETE FROM guacamole_user_group_permission WHERE entity_id=$1 AND affected_user_group_id=$2 AND permission=$3";
            params[0] = target_entity_id; params[1] = affected_id; params[2] = value; nparams = 3;
        }
        if (!insert_sql) continue;
        DbResult *r = db_query(app, !strcmp(op, "add") ? insert_sql : delete_sql, nparams, params);
        if (!r) { json_object_put(patches); *status = 400; return error_json("Unable to update permissions."); } db_result_free(r);
    }
    json_object_put(patches); return strdup("{}");
}

static int __attribute__((unused)) user_group_id_for_name(
        App *app, const char *identifier)
{
    char id[64];
    if (entity_identifier_id(app, identifier, 1, id, sizeof(id))) return 0;
    return atoi(id);
}

static int can_read_user_group(App *app, int user_id, const char *identifier)
{
    if (user_system_admin(app, user_id)) return 1;
    char uid[32];
    snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {uid, identifier};
    DbResult *r = db_query(app,
        "SELECT 1 FROM guacamole_user_group_permission p "
        "JOIN guacamole_user u ON u.entity_id=p.entity_id "
        "JOIN guacamole_user_group g ON g.user_group_id=p.affected_user_group_id "
        "JOIN guacamole_entity e ON e.entity_id=g.entity_id "
        "WHERE u.user_id=$1 AND e.name=$2 AND p.permission IN "
        "('READ','UPDATE','DELETE','ADMINISTER') LIMIT 1", 2, params);
    int yes = r && db_rows(r) > 0;
    if (r) db_result_free(r);
    return yes;
}

static int can_modify_user_group(App *app, int user_id, const char *identifier,
                                 const char *permission)
{
    if (user_system_admin(app, user_id)) return 1;
    char uid[32];
    snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {uid, identifier, permission};
    DbResult *r = db_query(app,
        "SELECT 1 FROM guacamole_user_group_permission p "
        "JOIN guacamole_user u ON u.entity_id=p.entity_id "
        "JOIN guacamole_user_group g ON g.user_group_id=p.affected_user_group_id "
        "JOIN guacamole_entity e ON e.entity_id=g.entity_id "
        "WHERE u.user_id=$1 AND e.name=$2 AND p.permission=$3 LIMIT 1", 3, params);
    int yes = r && db_rows(r) > 0;
    if (r) db_result_free(r);
    return yes;
}

static struct json_object *user_group_object(App *app, const char *identifier,
                                              const char *group_id, int disabled)
{
    struct json_object *o = json_object_new_object();
    json_str(o, "identifier", identifier);
    json_object_object_add(o, "disabled", json_object_new_boolean(disabled));
    add_attributes(app, o, 5, group_id);
    return o;
}

static char *user_groups_json(App *app, int user_id)
{
    char admin[2], uid[32];
    snprintf(admin, sizeof(admin), "%d", user_system_admin(app, user_id));
    snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {admin, uid};
    DbResult *r = db_query(app,
        "SELECT e.name,g.user_group_id,g.disabled FROM guacamole_user_group g "
        "JOIN guacamole_entity e ON e.entity_id=g.entity_id "
        "WHERE $1='1' OR EXISTS (SELECT 1 FROM guacamole_user_group_permission p "
        "WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND p.affected_user_group_id=g.user_group_id AND p.permission IN "
        "('READ','UPDATE','DELETE','ADMINISTER')) ORDER BY e.name", 2, params);
    struct json_object *root = json_object_new_object();
    if (!r) return json_string(root);
    for (int i = 0; i < db_rows(r); i++) {
        struct json_object *o = user_group_object(app, db_value(r, i, 0),
                                                  db_value(r, i, 1),
                                                  !strcmp(db_value(r, i, 2), "1"));
        json_object_object_add(root, db_value(r, i, 0), o);
    }
    db_result_free(r);
    return json_string(root);
}

static char *user_group_json(App *app, int user_id, const char *identifier)
{
    if (!can_read_user_group(app, user_id, identifier)) return NULL;
    const char *params[] = {identifier};
    DbResult *r = db_query(app,
        "SELECT g.user_group_id,g.disabled FROM guacamole_user_group g "
        "JOIN guacamole_entity e ON e.entity_id=g.entity_id "
        "WHERE e.name=$1 AND e.type='USER_GROUP'", 1, params);
    if (!r || db_rows(r) != 1) {
        if (r) db_result_free(r);
        return NULL;
    }
    struct json_object *o = user_group_object(app, identifier, db_value(r, 0, 0),
                                              !strcmp(db_value(r, 0, 1), "1"));
    db_result_free(r);
    return json_string(o);
}

static char *user_group_mutate(App *app, int acting_user_id, const char *method,
                               const char *identifier, const char *body, int *status)
{
    struct json_object *object = NULL;
    if (strcmp(method, "DELETE")) object = parse_json_body(body);
    if (strcmp(method, "DELETE") && !object) {
        *status = 400;
        return error_json("A JSON user-group object is required.");
    }
    if (!strcmp(method, "POST")) {
        if (!user_system_permission(app, acting_user_id, "CREATE_USER_GROUP")) {
            json_object_put(object); *status = 403; return error_json("Permission denied.");
        }
        const char *name = json_text_field(object, "identifier");
        if (!name || !*name) name = json_text_field(object, "name");
        if (!name || !*name) {
            json_object_put(object); *status = 400; return error_json("User-group identifier is required.");
        }
        char disabled[2];
        snprintf(disabled, sizeof(disabled), "%d", json_bool_field(object, "disabled", 0));
        const char *entity_params[] = {name};
        DbResult *r = db_query(app,
            "INSERT INTO guacamole_entity (name,type) VALUES ($1,'USER_GROUP') RETURNING entity_id",
            1, entity_params);
        if (!r || db_rows(r) != 1) {
            if (r)
                db_result_free(r);
            json_object_put(object);
            *status = 400;
            return error_json("Unable to create user group.");
        }
        char entity_id[32]; copy_value(entity_id, sizeof(entity_id), db_value(r, 0, 0)); db_result_free(r);
        const char *group_params[] = {entity_id, disabled};
        r = db_query(app,
            "INSERT INTO guacamole_user_group (entity_id,disabled) VALUES ($1,$2) RETURNING user_group_id",
            2, group_params);
        if (!r || db_rows(r) != 1) {
            if (r)
                db_result_free(r);
            json_object_put(object);
            *status = 400;
            return error_json("Unable to create user group.");
        }
        char group_id[32]; copy_value(group_id, sizeof(group_id), db_value(r, 0, 0)); db_result_free(r);
        struct json_object *attributes = NULL;
        json_object_object_get_ex(object, "attributes", &attributes);
        if (replace_attributes(app, 5, group_id, attributes)) {
            json_object_put(object); *status = 500; return error_json("Unable to save user-group attributes.");
        }
        struct json_object *result = json_object_new_object(); json_str(result, "identifier", name);
        json_object_put(object);
        return json_string(result);
    }
    if (!identifier || !*identifier) {
        if (object)
            json_object_put(object);
        *status = 400;
        return error_json("A user-group identifier is required.");
    }
    if (!strcmp(method, "DELETE")) {
        if (!can_modify_user_group(app, acting_user_id, identifier, "DELETE")) {
            *status = 403; return error_json("Permission denied.");
        }
        const char *params[] = {identifier};
        DbResult *r = db_query(app,
            "DELETE FROM guacamole_entity WHERE guacamole_entity.entity_id=(SELECT g.entity_id FROM guacamole_user_group g "
            "JOIN guacamole_entity e ON e.entity_id=g.entity_id WHERE e.name=$1 AND e.type='USER_GROUP')",
            1, params);
        int deleted = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0;
        if (r) db_result_free(r);
        if (!deleted) { *status = 404; return error_json("User group not found."); }
        return strdup("{}");
    }
    if (strcmp(method, "PUT") || !can_modify_user_group(app, acting_user_id, identifier, "UPDATE")) {
        json_object_put(object); *status = strcmp(method, "PUT") ? 405 : 403;
        return error_json(strcmp(method, "PUT") ? "Method not allowed." : "Permission denied.");
    }
    const char *lookup_params[] = {identifier};
    DbResult *lookup = db_query(app,
        "SELECT g.user_group_id,g.entity_id FROM guacamole_user_group g "
        "JOIN guacamole_entity e ON e.entity_id=g.entity_id WHERE e.name=$1 AND e.type='USER_GROUP'",
        1, lookup_params);
    if (!lookup || db_rows(lookup) != 1) {
        if (lookup)
            db_result_free(lookup);
        json_object_put(object);
        *status = 404;
        return error_json("User group not found.");
    }
    char group_id[32], entity_id[32];
    copy_value(group_id, sizeof(group_id), db_value(lookup, 0, 0));
    copy_value(entity_id, sizeof(entity_id), db_value(lookup, 0, 1));
    db_result_free(lookup);
    const char *new_name = json_text_field(object, "identifier");
    if (!new_name || !*new_name) new_name = identifier;
    char disabled[2]; snprintf(disabled, sizeof(disabled), "%d", json_bool_field(object, "disabled", 0));
    const char *params[] = {new_name, entity_id};
    DbResult *r = db_query(app,
        "UPDATE guacamole_entity SET name=$1 WHERE entity_id=$2", 2, params);
    if (!r) { json_object_put(object); *status = 400; return error_json("Unable to update user group."); }
    db_result_free(r);
    r = db_query(app, "UPDATE guacamole_user_group SET disabled=$1 WHERE user_group_id=$2",
                 2, (const char *[]) {disabled, group_id});
    if (!r) { json_object_put(object); *status = 500; return error_json("Unable to update user group."); }
    db_result_free(r);
    struct json_object *attributes = NULL;
    if (json_object_object_get_ex(object, "attributes", &attributes) &&
        replace_attributes(app, 5, group_id, attributes)) {
        json_object_put(object); *status = 500; return error_json("Unable to save user-group attributes.");
    }
    json_object_put(object);
    return strdup("{}");
}

static int membership_target_entity(App *app, const char *identifier, int group,
                                     char *entity_id, size_t entity_size)
{
    return entity_for_identifier(app, identifier, group, entity_id, entity_size);
}

static char *parent_user_groups_json(App *app, const char *identifier, int group)
{
    char entity_id[32];
    if (membership_target_entity(app, identifier, group, entity_id, sizeof(entity_id))) return NULL;
    const char *params[] = {entity_id};
    DbResult *r = db_query(app,
        "SELECT e.name FROM guacamole_user_group_member m "
        "JOIN guacamole_user_group g ON g.user_group_id=m.user_group_id "
        "JOIN guacamole_entity e ON e.entity_id=g.entity_id "
        "WHERE m.member_entity_id=$1 ORDER BY e.name", 1, params);
    struct json_object *a = json_object_new_array();
    if (r) { for (int i = 0; i < db_rows(r); i++) json_object_array_add(a, json_object_new_string(db_value(r, i, 0))); db_result_free(r); }
    return json_string(a);
}

static char *group_members_json(App *app, const char *identifier, int want_groups)
{
    char group_id[32];
    if (entity_identifier_id(app, identifier, 1, group_id, sizeof(group_id))) return NULL;
    const char *params[] = {group_id, want_groups ? "USER_GROUP" : "USER"};
    DbResult *r = db_query(app,
        "SELECT e.name FROM guacamole_user_group_member m "
        "JOIN guacamole_entity e ON e.entity_id=m.member_entity_id "
        "WHERE m.user_group_id=$1 AND e.type=$2 ORDER BY e.name", 2, params);
    struct json_object *a = json_object_new_array();
    if (r) { for (int i = 0; i < db_rows(r); i++) json_object_array_add(a, json_object_new_string(db_value(r, i, 0))); db_result_free(r); }
    return json_string(a);
}

static char *membership_patch(App *app, int acting_user_id, const char *container,
                               int container_is_group, const char *relation,
                               const char *body, int *status)
{
    if (!user_system_admin(app, acting_user_id)) {
        if (container_is_group) {
            if (!can_modify_user_group(app, acting_user_id, container, "UPDATE")) {
                *status = 403; return error_json("Permission denied.");
            }
        } else if (user_id_for_name(app, container) != acting_user_id) {
            *status = 403; return error_json("Permission denied.");
        }
    }
    struct json_object *patches = body && *body ? json_tokener_parse(body) : NULL;
    if (!patches || json_object_get_type(patches) != json_type_array) {
        if (patches)
            json_object_put(patches);
        *status = 400;
        return error_json("A JSON membership patch is required.");
    }
    char container_entity[32], container_group[32];
    if (container_is_group) {
        if (entity_identifier_id(app, container, 1, container_group, sizeof(container_group))) {
            json_object_put(patches); *status = 404; return error_json("User group not found.");
        }
        if (entity_for_identifier(app, container, 1, container_entity, sizeof(container_entity))) {
            json_object_put(patches); *status = 404; return error_json("User group not found.");
        }
    } else if (entity_for_identifier(app, container, 0, container_entity, sizeof(container_entity))) {
        json_object_put(patches); *status = 404; return error_json("User not found.");
    }
    size_t count = json_object_array_length(patches);
    for (size_t i = 0; i < count; i++) {
        struct json_object *entry = json_object_array_get_idx(patches, i);
        if (!entry || json_object_get_type(entry) != json_type_object) continue;
        struct json_object *op_obj = NULL, *value_obj = NULL;
        if (!json_object_object_get_ex(entry, "op", &op_obj) || !json_object_object_get_ex(entry, "value", &value_obj)) continue;
        const char *op = json_object_get_string(op_obj), *value = json_object_get_string(value_obj);
        if (!op || !value || (strcmp(op, "add") && strcmp(op, "remove"))) continue;
        const char *params[3]; int nparams = 0; char member_entity[32], group_id[32];
        if (!strcmp(relation, "parents")) {
            if (entity_identifier_id(app, value, 1, group_id, sizeof(group_id))) continue;
            if (!strcmp(op, "add")) {
                params[0] = group_id; params[1] = container_entity;
                nparams = 2;
                DbResult *r = db_query(app,
                    "INSERT INTO guacamole_user_group_member (user_group_id,member_entity_id) VALUES ($1,$2) ON CONFLICT DO NOTHING",
                    nparams, params);
                if (r) db_result_free(r);
            } else {
                params[0] = group_id; params[1] = container_entity;
                DbResult *r = db_query(app,
                    "DELETE FROM guacamole_user_group_member WHERE user_group_id=$1 AND member_entity_id=$2",
                    2, params);
                if (r) db_result_free(r);
            }
        } else {
            if (entity_for_identifier(app, value, !strcmp(relation, "groups"), member_entity, sizeof(member_entity))) continue;
            params[0] = container_group; params[1] = member_entity; nparams = 2;
            DbResult *r = db_query(app, !strcmp(op, "add") ?
                "INSERT INTO guacamole_user_group_member (user_group_id,member_entity_id) VALUES ($1,$2) ON CONFLICT DO NOTHING" :
                "DELETE FROM guacamole_user_group_member WHERE user_group_id=$1 AND member_entity_id=$2", nparams, params);
            if (r) db_result_free(r);
        }
    }
    json_object_put(patches);
    return strdup("{}");
}

static int can_read_connection(App *app, int user_id, const char *connection_id)
{
    if (user_system_admin(app, user_id)) return 1;
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {uid, connection_id};
    DbResult *r = db_query(app, "SELECT 1 FROM guacamole_connection_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 AND p.connection_id=$2 AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER') LIMIT 1", 2, params);
    int yes = r && db_rows(r) > 0; if (r) db_result_free(r); return yes;
}

static struct json_object *connection_object(const char *id, const char *name,
                                             const char *protocol, const char *parent)
{
    struct json_object *o = json_object_new_object(); json_str(o, "name", name); json_str(o, "identifier", id);
    if (parent && *parent)
        json_str(o, "parentIdentifier", parent);
    json_str(o, "protocol", protocol);
    json_object_object_add(o, "activeConnections", json_object_new_int(0)); return o;
}

static char *connection_json(App *app, int user_id, const char *connection_id)
{
    if (!can_read_connection(app, user_id, connection_id)) return NULL;
    const char *params[] = {connection_id};
    DbResult *r = db_query(app, "SELECT connection_name, protocol, COALESCE(parent_id,'ROOT') FROM guacamole_connection WHERE connection_id=$1", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return NULL; }
    struct json_object *o = connection_object(connection_id, db_value(r, 0, 0), db_value(r, 0, 1), db_value(r, 0, 2));
    add_attributes(app, o, 1, connection_id);
    db_result_free(r); return json_string(o);
}

static char *connection_parameters_json(App *app, int user_id, const char *connection_id)
{
    if (!can_read_connection(app, user_id, connection_id)) return NULL;
    const char *params[] = {connection_id};
    DbResult *r = db_query(app, "SELECT parameter_name, parameter_value FROM guacamole_connection_parameter WHERE connection_id=$1 ORDER BY parameter_name", 1, params);
    if (!r) return NULL;
    struct json_object *o = json_object_new_object(); for (int i = 0; i < db_rows(r); i++) json_str(o, db_value(r, i, 0), db_value(r, i, 1));
    db_result_free(r); return json_string(o);
}

static int can_modify_connection(App *app, int user_id, const char *connection_id,
                                 const char *permission)
{
    if (user_system_admin(app, user_id)) return 1;
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {uid, connection_id, permission};
    DbResult *r = db_query(app,
        "SELECT 1 FROM guacamole_connection_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id "
        "WHERE u.user_id=$1 AND p.connection_id=$2 AND p.permission=$3 LIMIT 1", 3, params);
    int yes = r && db_rows(r) > 0; if (r) db_result_free(r); return yes;
}

static char *connection_mutate(App *app, int user_id, const char *method,
                               const char *identifier, const char *body, int *status)
{
    struct json_object *object = NULL;
    if (strcmp(method, "DELETE")) object = parse_json_body(body);
    if (strcmp(method, "DELETE") && !object) { *status = 400; return error_json("A JSON connection object is required."); }
    if (!strcmp(method, "POST")) {
        if (!user_system_permission(app, user_id, "CREATE_CONNECTION")) {
            json_object_put(object); *status = 403; return error_json("Permission denied.");
        }
        const char *name = json_text_field(object, "name");
        const char *protocol = json_text_field(object, "protocol");
        const char *parent = json_text_field(object, "parentIdentifier"); if (!parent) parent = "ROOT";
        if (!name || !*name || !protocol || !*protocol) {
            json_object_put(object); *status = 400; return error_json("Connection name and protocol are required.");
        }
        const char *params[] = {name, parent, protocol};
        DbResult *r = db_query(app,
            "INSERT INTO guacamole_connection (connection_name,parent_id,protocol) "
            "VALUES ($1,NULLIF($2,'ROOT'),$3) RETURNING connection_id", 3, params);
        if (!r || db_rows(r) != 1) {
            if (r)
                db_result_free(r);
            json_object_put(object);
            *status = 400;
            return error_json("Unable to create connection.");
        }
        char new_id[64]; copy_value(new_id, sizeof(new_id), db_value(r, 0, 0)); db_result_free(r);
        struct json_object *parameters = NULL, *attributes = NULL;
        json_object_object_get_ex(object, "parameters", &parameters);
        json_object_object_get_ex(object, "attributes", &attributes);
        if (replace_parameters(app, new_id, parameters) || replace_attributes(app, 1, new_id, attributes)) {
            json_object_put(object); *status = 500; return error_json("Unable to save connection details.");
        }
        json_object_put(object); struct json_object *result = json_object_new_object(); json_str(result, "identifier", new_id);
        return json_string(result);
    }
    if (!identifier || !*identifier) { json_object_put(object); *status = 400; return error_json("A connection identifier is required."); }
    if (!strcmp(method, "DELETE")) {
        if (!can_modify_connection(app, user_id, identifier, "DELETE")) {
            json_object_put(object); *status = 403; return error_json("Permission denied.");
        }
        const char *params[] = {identifier}; DbResult *r = db_query(app, "DELETE FROM guacamole_connection WHERE connection_id=$1", 1, params);
        int deleted = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r); json_object_put(object);
        if (!deleted) { *status = 404; return error_json("Connection not found."); }
        return strdup("{}");
    }
    if (strcmp(method, "PUT")) { json_object_put(object); *status = 405; return error_json("Method not allowed."); }
    if (!can_modify_connection(app, user_id, identifier, "UPDATE")) {
        json_object_put(object); *status = 403; return error_json("Permission denied.");
    }
    const char *name = json_text_field(object, "name");
    const char *protocol = json_text_field(object, "protocol");
    const char *parent = json_text_field(object, "parentIdentifier"); if (!parent) parent = "ROOT";
    if (!name || !*name || !protocol || !*protocol) {
        json_object_put(object); *status = 400; return error_json("Connection name and protocol are required.");
    }
    const char *params[] = {name, parent, protocol, identifier};
    DbResult *r = db_query(app,
        "UPDATE guacamole_connection SET connection_name=$1,parent_id=NULLIF($2,'ROOT'),protocol=$3 WHERE connection_id=$4",
        4, params);
    int updated = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r);
    if (!updated) { json_object_put(object); *status = 404; return error_json("Connection not found."); }
    struct json_object *parameters = NULL, *attributes = NULL;
    if (json_object_object_get_ex(object, "parameters", &parameters) && replace_parameters(app, identifier, parameters)) {
        json_object_put(object); *status = 500; return error_json("Unable to save connection parameters.");
    }
    if (json_object_object_get_ex(object, "attributes", &attributes) && replace_attributes(app, 1, identifier, attributes)) {
        json_object_put(object); *status = 500; return error_json("Unable to save connection attributes.");
    }
    json_object_put(object); return strdup("{}");
}

static int user_id_for_name(App *app, const char *username)
{
    const char *params[] = {username};
    DbResult *r = db_query(app,
        "SELECT u.user_id FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id "
        "WHERE e.name=$1 AND e.type='USER'", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return 0; }
    int user_id = atoi(db_value(r, 0, 0)); db_result_free(r); return user_id;
}

static char *users_json(App *app, int user_id)
{
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {uid};
    DbResult *r = db_query(app,
        "SELECT e.name, u.disabled FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id "
        "WHERE e.type='USER' AND ($1 IN (SELECT u2.user_id FROM guacamole_system_permission p2 JOIN guacamole_user u2 ON u2.entity_id=p2.entity_id WHERE p2.permission='ADMINISTER') "
        "OR u.user_id=$1) ORDER BY e.name", 1, params);
    if (!r) return NULL;
    struct json_object *root = json_object_new_object();
    for (int i = 0; i < db_rows(r); i++) {
        struct json_object *o = json_object_new_object();
        json_str(o, "username", db_value(r, i, 0));
        json_object_object_add(o, "disabled", json_object_new_boolean(!strcmp(db_value(r, i, 1), "1")));
        json_object_object_add(o, "attributes", json_object_new_object());
        json_object_object_add(root, db_value(r, i, 0), o);
    }
    db_result_free(r); return json_string(root);
}

static char *connections_json(App *app, int user_id)
{
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {user_system_admin(app, user_id) ? "1" : "0", uid};
    DbResult *r = db_query(app,
        "SELECT c.connection_id, c.connection_name, c.protocol, COALESCE(c.parent_id,'ROOT') "
        "FROM guacamole_connection c WHERE $1='1' OR EXISTS (SELECT 1 FROM guacamole_connection_permission p "
        "WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) AND p.connection_id=c.connection_id AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER')) "
        "ORDER BY c.connection_name", 2, params);
    if (!r) return NULL;
    struct json_object *root = json_object_new_object();
    for (int i = 0; i < db_rows(r); i++) {
        struct json_object *o = connection_object(db_value(r, i, 0), db_value(r, i, 1), db_value(r, i, 2), db_value(r, i, 3));
        json_object_object_add(root, db_value(r, i, 0), o);
    }
    db_result_free(r); return json_string(root);
}

static __attribute__((unused)) char *connection_tree_json(App *app, int user_id)
{
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {user_system_admin(app, user_id) ? "1" : "0", uid};
    const char *sql = "SELECT c.connection_id, c.connection_name, c.protocol, COALESCE(c.parent_id,'ROOT') FROM guacamole_connection c WHERE $1='1' OR EXISTS (SELECT 1 FROM guacamole_connection_permission p WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) AND p.connection_id=c.connection_id AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER')) ORDER BY c.connection_name";
    DbResult *r = db_query(app, sql, 2, params);
    struct json_object *root = json_object_new_object(); json_str(root, "name", "ROOT"); json_str(root, "identifier", "ROOT"); json_str(root, "type", "ORGANIZATIONAL");
    json_object_object_add(root, "activeConnections", json_object_new_int(0)); struct json_object *children = json_object_new_array();
    if (r) { for (int i = 0; i < db_rows(r); i++) json_object_array_add(children, connection_object(db_value(r, i, 0), db_value(r, i, 1), db_value(r, i, 2), db_value(r, i, 3))); db_result_free(r); }
    json_object_object_add(root, "childConnections", children); json_object_object_add(root, "childConnectionGroups", json_object_new_array()); return json_string(root);
}

static char *quick_tree_json(App *app, const char *owner_token)
{
    struct json_object *root = json_object_new_object();
    json_str(root, "name", "ROOT"); json_str(root, "identifier", "ROOT");
    json_str(root, "type", "ORGANIZATIONAL");
    json_object_object_add(root, "activeConnections", json_object_new_int(0));
    struct json_object *children = json_object_new_array();
    pthread_mutex_lock(&app->quick_lock);
    for (QuickConnection *q = app->quick_connections; q; q = q->next)
        if (!strcmp(q->owner_token, owner_token))
            json_object_array_add(children, connection_object(q->identifier, q->name, q->protocol, "ROOT"));
    pthread_mutex_unlock(&app->quick_lock);
    json_object_object_add(root, "childConnections", children);
    json_object_object_add(root, "childConnectionGroups", json_object_new_array());
    return json_string(root);
}

static char *quick_connection_json(App *app, const char *owner_token, const char *identifier)
{
    QuickConnection *q = quick_find(app, identifier, owner_token);
    if (!q) return NULL;
    return json_string(connection_object(q->identifier, q->name, q->protocol, "ROOT"));
}

static char *quick_parameters_json(App *app, const char *owner_token, const char *identifier)
{
    QuickConnection *q = quick_find(app, identifier, owner_token);
    if (!q) return NULL;
    struct json_object *o = json_object_new_object();
    pthread_mutex_lock(&app->quick_lock);
    for (QuickParam *p = q->params; p; p = p->next) {
        struct json_object *existing;
        if (!json_object_object_get_ex(o, p->name, &existing))
            json_str(o, p->name, p->value);
    }
    pthread_mutex_unlock(&app->quick_lock);
    return json_string(o);
}

static char *protocols_json(App *app)
{
    const char *names[] = {"rdp", "ssh", "telnet", "vnc"}; struct json_object *root = json_object_new_object();
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[PATH_MAX];
        int path_len = snprintf(path, sizeof(path), "%s/%s.json",
                                app->cfg.protocols_dir, names[i]);
        if (path_len < 0 || (size_t)path_len >= sizeof(path)) continue;
        FILE *f = fopen(path, "rb"); if (!f) continue;
        if (fseek(f, 0, SEEK_END)) { fclose(f); continue; }
        long n = ftell(f);
        if (n < 0 || (uintmax_t)n > SIZE_MAX - 1 || fseek(f, 0, SEEK_SET)) {
            fclose(f);
            continue;
        }
        char *data = malloc((size_t)n + 1);
        if (!data || fread(data, 1, (size_t)n, f) != (size_t)n) { free(data); fclose(f); continue; } data[n] = '\0'; fclose(f);
        struct json_object *protocol = json_tokener_parse(data); free(data); if (protocol) json_object_object_add(root, names[i], protocol);
    }
    return json_string(root);
}

static char *user_json(App *app, const char *username)
{
    const char *params[] = {username}; DbResult *r = db_query(app, "SELECT u.user_id, u.disabled FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id WHERE e.name=$1 AND e.type='USER'", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return NULL; }
    int user_id = atoi(db_value(r, 0, 0)); int disabled = !strcmp(db_value(r, 0, 1), "1"); db_result_free(r);
    char id[32]; snprintf(id, sizeof(id), "%d", user_id); const char *p2[] = {id};
    DbResult *a = db_query(app, "SELECT attribute_name, attribute_value FROM guacamole_user_attribute WHERE user_id=$1 ORDER BY attribute_name", 1, p2);
    struct json_object *o = json_object_new_object(); json_str(o, "username", username); json_object_object_add(o, "disabled", json_object_new_boolean(disabled)); struct json_object *attrs = json_object_new_object();
    if (a) { for (int i = 0; i < db_rows(a); i++) json_str(attrs, db_value(a, i, 0), db_value(a, i, 1)); db_result_free(a); }
    json_object_object_add(o, "attributes", attrs); return json_string(o);
}

static char *user_mutate(App *app, int acting_user_id, const char *method,
                         const char *identifier, const char *body, int *status)
{
    struct json_object *object = NULL;
    if (strcmp(method, "DELETE")) object = parse_json_body(body);
    if (strcmp(method, "DELETE") && !object) { *status = 400; return error_json("A JSON user object is required."); }
    if (!strcmp(method, "POST")) {
        if (!user_system_permission(app, acting_user_id, "CREATE_USER")) {
            json_object_put(object); *status = 403; return error_json("Permission denied.");
        }
        const char *username = json_text_field(object, "username");
        const char *password = json_text_field(object, "password");
        if (!username || !*username || !password || !*password) {
            json_object_put(object); *status = 400; return error_json("Username and password are required.");
        }
        char salt[64]; char hash[EVP_MAX_MD_SIZE * 2 + 1];
        if (random_hex(salt, sizeof(salt), 16) ||
            password_hash_hex(password, salt, hash, sizeof(hash))) {
            json_object_put(object); *status = 500; return error_json("Unable to hash password.");
        }
        const char *entity_params[] = {username}; DbResult *r = db_query(app,
            "INSERT INTO guacamole_entity (name,type) VALUES ($1,'USER') RETURNING entity_id", 1, entity_params);
        if (!r || db_rows(r) != 1) {
            if (r)
                db_result_free(r);
            json_object_put(object);
            *status = 400;
            return error_json("Unable to create user.");
        }
        char entity_id[32]; copy_value(entity_id, sizeof(entity_id), db_value(r, 0, 0)); db_result_free(r);
        char disabled[2]; snprintf(disabled, sizeof(disabled), "%d", json_bool_field(object, "disabled", 0));
        const char *user_params[] = {entity_id, hash, salt, disabled};
        r = db_query(app,
            "INSERT INTO guacamole_user (entity_id,password_hash,password_salt,password_date,disabled) "
            "VALUES ($1,unhex($2),unhex($3),CURRENT_TIMESTAMP,$4) RETURNING user_id", 4, user_params);
        if (!r || db_rows(r) != 1) {
            if (r)
                db_result_free(r);
            json_object_put(object);
            *status = 400;
            return error_json("Unable to create user.");
        }
        char user_id[32]; copy_value(user_id, sizeof(user_id), db_value(r, 0, 0)); db_result_free(r);
        struct json_object *attributes = NULL; json_object_object_get_ex(object, "attributes", &attributes);
        if (replace_attributes(app, 3, user_id, attributes)) {
            json_object_put(object); *status = 500; return error_json("Unable to save user attributes.");
        }
        json_object_put(object); return strdup("{}");
    }
    if (!identifier || !*identifier) { json_object_put(object); *status = 400; return error_json("A username is required."); }
    const char *lookup_params[] = {identifier}; DbResult *r = db_query(app,
        "SELECT u.user_id,u.entity_id FROM guacamole_user u JOIN guacamole_entity e ON e.entity_id=u.entity_id "
        "WHERE e.name=$1 AND e.type='USER'", 1, lookup_params);
    if (!r || db_rows(r) != 1) {
        if (r)
            db_result_free(r);
        if (object)
            json_object_put(object);
        *status = 404;
        return error_json("User not found.");
    }
    char user_id[32], entity_id[32]; copy_value(user_id, sizeof(user_id), db_value(r, 0, 0)); copy_value(entity_id, sizeof(entity_id), db_value(r, 0, 1)); db_result_free(r);
    if (!strcmp(method, "DELETE")) {
        if (!user_system_admin(app, acting_user_id)) { *status = 403; return error_json("Permission denied."); }
        const char *params[] = {entity_id}; r = db_query(app, "DELETE FROM guacamole_entity WHERE entity_id=$1", 1, params);
        int deleted = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r);
        if (!deleted) { *status = 404; return error_json("User not found."); }
        return strdup("{}");
    }
    if (strcmp(method, "PUT")) { json_object_put(object); *status = 405; return error_json("Method not allowed."); }
    if (acting_user_id != atoi(user_id) && !user_system_admin(app, acting_user_id)) {
        json_object_put(object); *status = 403; return error_json("Permission denied.");
    }
    const char *username = json_text_field(object, "username"); if (!username || !*username) username = identifier;
    char disabled[2]; snprintf(disabled, sizeof(disabled), "%d", json_bool_field(object, "disabled", 0));
    const char *params[] = {username, disabled, user_id, entity_id};
    r = db_query(app, "UPDATE guacamole_entity SET name=$1 WHERE entity_id=$4", 4, params); int updated = r != NULL; if (r) db_result_free(r);
    if (!updated) { json_object_put(object); *status = 400; return error_json("Unable to update user."); }
    const char *user_update_params[] = {disabled, user_id};
    r = db_query(app, "UPDATE guacamole_user SET disabled=$1 WHERE user_id=$2", 2, user_update_params); if (!r) { json_object_put(object); *status = 500; return error_json("Unable to update user."); } db_result_free(r);
    const char *password = json_text_field(object, "password");
    if (password && *password) {
        char salt[64]; char hash[EVP_MAX_MD_SIZE * 2 + 1];
        if (random_hex(salt, sizeof(salt), 16) ||
            password_hash_hex(password, salt, hash, sizeof(hash))) { json_object_put(object); *status = 500; return error_json("Unable to hash password."); }
        const char *password_params[] = {hash, salt, user_id};
        r = db_query(app, "UPDATE guacamole_user SET password_hash=unhex($1),password_salt=unhex($2),password_date=CURRENT_TIMESTAMP WHERE user_id=$3", 3, password_params);
        if (!r) { json_object_put(object); *status = 500; return error_json("Unable to update password."); } db_result_free(r);
    }
    struct json_object *attributes = NULL;
    if (json_object_object_get_ex(object, "attributes", &attributes) && replace_attributes(app, 3, user_id, attributes)) {
        json_object_put(object); *status = 500; return error_json("Unable to save user attributes.");
    }
    json_object_put(object); return strdup("{}");
}

static char *user_password_update(App *app, int acting_user_id, const char *username,
                                  const char *body, int *status)
{
    struct json_object *object = parse_json_body(body);
    const char *old_password = json_text_field(object, "oldPassword");
    const char *new_password = json_text_field(object, "newPassword");
    if (!object || !old_password || !new_password || !*new_password) {
        if (object)
            json_object_put(object);
        *status = 400;
        return error_json("Old and new passwords are required.");
    }
    int target_id = 0;
    if (!jdbc_password_ok(app, username, old_password, &target_id) && !user_system_admin(app, acting_user_id)) {
        json_object_put(object); *status = 403; return error_json("Password verification failed.");
    }
    if (acting_user_id != target_id && !user_system_admin(app, acting_user_id)) {
        json_object_put(object); *status = 403; return error_json("Permission denied.");
    }
    if (!target_id) {
        json_object_put(object); *status = 404; return error_json("User not found.");
    }
    char salt[64]; char hash[EVP_MAX_MD_SIZE * 2 + 1];
    if (random_hex(salt, sizeof(salt), 16) ||
        password_hash_hex(new_password, salt, hash, sizeof(hash))) { json_object_put(object); *status = 500; return error_json("Unable to hash password."); }
    char id[32]; snprintf(id, sizeof(id), "%d", target_id); const char *params[] = {hash, salt, id};
    DbResult *r = db_query(app, "UPDATE guacamole_user SET password_hash=unhex($1),password_salt=unhex($2),password_date=CURRENT_TIMESTAMP WHERE user_id=$3", 3, params);
    int updated = r != NULL; if (r) db_result_free(r); json_object_put(object);
    if (!updated) { *status = 500; return error_json("Unable to update password."); }
    return strdup("{}");
}

static struct json_object *active_connection_object(Tunnel *t, Token *session)
{
    struct json_object *o = json_object_new_object();
    json_str(o, "identifier", t->uuid);
    if (t->connection_id[0]) json_str(o, "connectionIdentifier", t->connection_id); else json_object_object_add(o, "connectionIdentifier", json_object_new_null());
    json_object_object_add(o, "startDate", json_object_new_int64((int64_t)t->start_date * 1000));
    json_object_object_add(o, "remoteHost", json_object_new_null());
    json_str(o, "username", t->username);
    json_object_object_add(o, "connectable", json_object_new_boolean(
            !t->app->cfg.persistence_disabled && t->user_id == session->user_id &&
            (!t->app->cfg.same_login_only || !strcmp(t->owner_token, session->value))));
    return o;
}

static int tunnel_visible(App *app, Token *session, Tunnel *t)
{
    if (strcmp(t->datasource, "quickconnect"))
        return !strcmp(t->owner_token, session->value) || user_system_admin(app, session->user_id) ||
               (t->connection_id[0] && can_read_connection(app, session->user_id, t->connection_id));
    return t->user_id == session->user_id;
}

static char *active_connections_json(App *app, Token *session,
                                     const char *datasource,
                                     const char *identifier)
{
    struct json_object *root = json_object_new_object();
    pthread_mutex_lock(&app->tunnel_lock);
    for (Tunnel *t = app->tunnels; t; t = t->next) {
        if ((datasource && strcmp(t->datasource, datasource)) ||
            !t->uuid[0] || !tunnel_visible(app, session, t)) continue;
        if (identifier && strcmp(identifier, t->uuid)) continue;
        if (identifier) {
            struct json_object *single = active_connection_object(t, session);
            pthread_mutex_unlock(&app->tunnel_lock);
            json_object_put(root);
            return json_string(single);
        }
        json_object_object_add(root, t->uuid, active_connection_object(t, session));
    }
    pthread_mutex_unlock(&app->tunnel_lock);
    if (identifier) { json_object_put(root); return NULL; }
    return json_string(root);
}

static char *active_connections_patch(App *app, Token *session,
                                      const char *datasource,
                                      const char *body, int *status)
{
    struct json_object *patches = body && *body ? json_tokener_parse(body) : NULL;
    if (!patches || json_object_get_type(patches) != json_type_array) {
        if (patches)
            json_object_put(patches);
        *status = 400;
        return error_json("A JSON active-connection patch is required.");
    }
    pthread_mutex_lock(&app->tunnel_lock);
    size_t patch_count = json_object_array_length(patches);
    for (size_t i = 0; i < patch_count; i++) {
        struct json_object *entry = json_object_array_get_idx(patches, i), *op = NULL, *path = NULL;
        if (!entry || json_object_get_type(entry) != json_type_object ||
            !json_object_object_get_ex(entry, "op", &op) || !json_object_object_get_ex(entry, "path", &path) ||
            !json_object_get_string(op) || strcmp(json_object_get_string(op), "remove")) continue;
        const char *path_value = json_object_get_string(path); if (!path_value || path_value[0] != '/') continue;
        const char *id = path_value + 1;
        for (Tunnel *t = app->tunnels; t; t = t->next)
            if ((!datasource || !strcmp(t->datasource, datasource)) &&
                !strcmp(t->uuid, id) && !t->stop &&
                tunnel_visible(app, session, t)) {
                /* The registry lock prevents asynchronous tunnel destruction
                 * while tunnel_close() marks this exact object for shutdown.
                 * A duplicate remove operation sees t->stop and is ignored. */
                tunnel_close(t);
                break;
            }
    }
    pthread_mutex_unlock(&app->tunnel_lock);
    json_object_put(patches);
    return strdup("{}");
}

static char *connection_history_json(App *app, int user_id, const char *connection_id)
{
    char admin[2], uid[32]; snprintf(admin, sizeof(admin), "%d", user_system_admin(app, user_id)); snprintf(uid, sizeof(uid), "%d", user_id);
    const char *filter = connection_id ? connection_id : ""; const char *params[] = {admin, uid, filter};
    DbResult *r = db_query(app,
        "SELECT history_id,COALESCE(connection_id,''),connection_name,remote_host,"
        "unixepoch(start_date)*1000,unixepoch(end_date)*1000,"
        "username,(end_date IS NULL) "
        "FROM guacamole_connection_history h WHERE ($1='1' OR h.user_id=$2 OR EXISTS "
        "(SELECT 1 FROM guacamole_connection_permission p WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND p.connection_id=h.connection_id AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER'))) "
        "AND ($3='' OR h.connection_id=NULLIF($3,'')) ORDER BY start_date DESC", 3, params);
    struct json_object *root = json_object_new_array();
    if (!r) return json_string(root);
    for (int i = 0; i < db_rows(r); i++) {
        struct json_object *o = json_object_new_object();
        json_str(o, "identifier", db_value(r, i, 0)); json_object_object_add(o, "uuid", json_object_new_null());
        if (db_value(r, i, 1)[0]) json_str(o, "connectionIdentifier", db_value(r, i, 1)); else json_object_object_add(o, "connectionIdentifier", json_object_new_null());
        json_str(o, "connectionName", db_value(r, i, 2));
        if (db_is_null(r, i, 3)) json_object_object_add(o, "remoteHost", json_object_new_null()); else json_str(o, "remoteHost", db_value(r, i, 3));
        json_object_object_add(o, "startDate", json_object_new_int64(strtoll(db_value(r, i, 4), NULL, 10)));
        if (db_is_null(r, i, 5)) json_object_object_add(o, "endDate", json_object_new_null()); else json_object_object_add(o, "endDate", json_object_new_int64(strtoll(db_value(r, i, 5), NULL, 10)));
        int active = 0;
        pthread_mutex_lock(&app->tunnel_lock);
        for (Tunnel *t = app->tunnels; t; t = t->next) {
            pthread_mutex_lock(&t->lock);
            if (!t->stop && !t->upstream_closed &&
                !strcmp(t->history_id, db_value(r, i, 0))) {
                active = 1;
                if (t->uuid[0]) json_str(o, "uuid", t->uuid);
            }
            pthread_mutex_unlock(&t->lock);
        }
        pthread_mutex_unlock(&app->tunnel_lock);
        json_str(o, "username", db_value(r, i, 6));
        json_object_object_add(o, "active", json_object_new_boolean(active));
        json_object_object_add(o, "attributes", json_object_new_object()); json_object_object_add(o, "logs", json_object_new_object()); json_object_array_add(root, o);
    }
    db_result_free(r); return json_string(root);
}

static struct json_object *connection_group_object(const char *id, const char *name,
                                                   const char *type, const char *parent)
{
    struct json_object *o = json_object_new_object(); json_str(o, "identifier", id); json_str(o, "name", name);
    json_str(o, "type", type); json_str(o, "parentIdentifier", parent && *parent ? parent : "ROOT");
    json_object_object_add(o, "activeConnections", json_object_new_int(0)); return o;
}

static void add_attributes(App *app, struct json_object *object, int kind,
                           const char *identifier)
{
    const char *sql = NULL;
    if (kind == 1) sql = "SELECT attribute_name,attribute_value FROM guacamole_connection_attribute WHERE connection_id=$1 ORDER BY attribute_name";
    else if (kind == 2) sql = "SELECT attribute_name,attribute_value FROM guacamole_connection_group_attribute WHERE connection_group_id=$1 ORDER BY attribute_name";
    else if (kind == 3) sql = "SELECT attribute_name,attribute_value FROM guacamole_user_attribute WHERE user_id=$1 ORDER BY attribute_name";
    else if (kind == 4) sql = "SELECT attribute_name,attribute_value FROM guacamole_sharing_profile_attribute WHERE sharing_profile_id=$1 ORDER BY attribute_name";
    else if (kind == 5) sql = "SELECT attribute_name,attribute_value FROM guacamole_user_group_attribute WHERE user_group_id=$1 ORDER BY attribute_name";
    if (!sql) return;
    const char *params[] = {identifier}; DbResult *r = db_query(app, sql, 1, params); struct json_object *attributes = json_object_new_object();
    if (r) { for (int i = 0; i < db_rows(r); i++) json_str(attributes, db_value(r, i, 0), db_value(r, i, 1)); db_result_free(r); }
    json_object_object_add(object, "attributes", attributes);
}

static char *connection_group_json(App *app, int user_id, const char *identifier)
{
    if (!strcmp(identifier, "ROOT")) {
        struct json_object *root = connection_group_object("ROOT", "ROOT", "ORGANIZATIONAL", "ROOT");
        json_object_object_add(root, "childConnections", json_object_new_array()); json_object_object_add(root, "childConnectionGroups", json_object_new_array());
        return json_string(root);
    }
    if (!user_system_admin(app, user_id)) {
        char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {uid, identifier};
        DbResult *p = db_query(app,
            "SELECT 1 FROM guacamole_connection_group_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id "
            "WHERE u.user_id=$1 AND p.connection_group_id=$2 AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER') LIMIT 1", 2, params);
        int permitted = p && db_rows(p); if (p) db_result_free(p); if (!permitted) return NULL;
    }
    const char *params[] = {identifier}; DbResult *r = db_query(app,
        "SELECT connection_group_name,type,COALESCE(parent_id,'ROOT'),connection_group_id FROM guacamole_connection_group WHERE connection_group_id=$1", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return NULL; }
    struct json_object *o = connection_group_object(identifier, db_value(r, 0, 0), db_value(r, 0, 1), db_value(r, 0, 2));
    char group_id[32]; copy_value(group_id, sizeof(group_id), db_value(r, 0, 3)); db_result_free(r); add_attributes(app, o, 2, group_id);
    return json_string(o);
}

static struct json_object *connection_group_tree_node(DbResult *groups, DbResult *connections,
                                                       const char *parent, int depth)
{
    struct json_object *node = connection_group_object(parent, !strcmp(parent, "ROOT") ? "ROOT" : "", "ORGANIZATIONAL", "ROOT");
    if (strcmp(parent, "ROOT")) {
        for (int i = 0; groups && i < db_rows(groups); i++) if (!strcmp(db_value(groups, i, 0), parent)) {
            json_object_put(node); node = connection_group_object(db_value(groups, i, 0), db_value(groups, i, 1), db_value(groups, i, 3), db_value(groups, i, 2)); break;
        }
    }
    struct json_object *child_connections = json_object_new_array(), *child_groups = json_object_new_array();
    if (depth < 128) {
        for (int i = 0; connections && i < db_rows(connections); i++)
            if (!strcmp(db_value(connections, i, 3), parent))
                json_object_array_add(child_connections, connection_object(db_value(connections, i, 0), db_value(connections, i, 1), db_value(connections, i, 2), parent));
        for (int i = 0; groups && i < db_rows(groups); i++)
            if (!strcmp(db_value(groups, i, 2), parent))
                json_object_array_add(child_groups, connection_group_tree_node(groups, connections, db_value(groups, i, 0), depth + 1));
    }
    json_object_object_add(node, "childConnections", child_connections); json_object_object_add(node, "childConnectionGroups", child_groups); return node;
}

static char *connection_group_tree_json(App *app, int user_id, const char *root_id)
{
    char admin[2], uid[32]; snprintf(admin, sizeof(admin), "%d", user_system_admin(app, user_id)); snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {admin, uid};
    DbResult *groups = db_query(app,
        "WITH RECURSIVE visible(id) AS ("
        "SELECT connection_group_id FROM guacamole_connection_group_permission "
        "WHERE entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND permission IN ('READ','UPDATE','DELETE','ADMINISTER') "
        "UNION SELECT c.parent_id FROM guacamole_connection c JOIN guacamole_connection_permission p "
        "ON p.connection_id=c.connection_id WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER') "
        "UNION SELECT g.parent_id FROM guacamole_connection_group g JOIN visible v ON v.id=g.connection_group_id) "
        "SELECT connection_group_id,connection_group_name,COALESCE(parent_id,'ROOT'),type FROM guacamole_connection_group "
        "WHERE $1='1' OR connection_group_id IN (SELECT id FROM visible) ORDER BY connection_group_name", 2, params);
    DbResult *connections = db_query(app,
        "SELECT c.connection_id,c.connection_name,c.protocol,COALESCE(c.parent_id,'ROOT') FROM guacamole_connection c "
        "WHERE $1='1' OR EXISTS (SELECT 1 FROM guacamole_connection_permission p WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND p.connection_id=c.connection_id AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER')) ORDER BY c.connection_name", 2, params);
    int found = !strcmp(root_id, "ROOT");
    for (int i = 0; groups && i < db_rows(groups); i++)
        if (!strcmp(root_id, db_value(groups, i, 0))) found = 1;
    struct json_object *root = found ? connection_group_tree_node(groups, connections, root_id, 0) : NULL;
    if (groups)
        db_result_free(groups);
    if (connections)
        db_result_free(connections);
    return root ? json_string(root) : NULL;
}

static int can_modify_group(App *app, int user_id, const char *identifier, const char *permission)
{
    if (user_system_admin(app, user_id)) return 1;
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {uid, identifier, permission};
    DbResult *r = db_query(app,
        "SELECT 1 FROM guacamole_connection_group_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id "
        "WHERE u.user_id=$1 AND p.connection_group_id=$2 AND p.permission=$3 LIMIT 1", 3, params);
    int yes = r && db_rows(r); if (r) db_result_free(r); return yes;
}

static char *connection_group_mutate(App *app, int user_id, const char *method,
                                     const char *identifier, const char *body, int *status)
{
    struct json_object *object = NULL; if (strcmp(method, "DELETE")) object = parse_json_body(body);
    if (strcmp(method, "DELETE") && !object) { *status = 400; return error_json("A JSON connection-group object is required."); }
    if (!strcmp(method, "POST")) {
        if (!user_system_permission(app, user_id, "CREATE_CONNECTION_GROUP")) { json_object_put(object); *status = 403; return error_json("Permission denied."); }
        const char *name = json_text_field(object, "name"); const char *parent = json_text_field(object, "parentIdentifier"); if (!parent) parent = "ROOT";
        const char *type = json_text_field(object, "type"); if (!type) type = "ORGANIZATIONAL";
        if (!name || !*name) { json_object_put(object); *status = 400; return error_json("Connection-group name is required."); }
        const char *params[] = {name, parent, type}; DbResult *r = db_query(app,
            "INSERT INTO guacamole_connection_group (connection_group_name,parent_id,type) VALUES ($1,NULLIF($2,'ROOT'),$3) RETURNING connection_group_id", 3, params);
        if (!r || db_rows(r) != 1) { if (r) db_result_free(r); json_object_put(object); *status = 400; return error_json("Unable to create connection group."); }
        char new_id[32]; copy_value(new_id, sizeof(new_id), db_value(r, 0, 0)); db_result_free(r); struct json_object *attributes = NULL; json_object_object_get_ex(object, "attributes", &attributes);
        if (replace_attributes(app, 2, new_id, attributes)) { json_object_put(object); *status = 500; return error_json("Unable to save group attributes."); }
        json_object_put(object); struct json_object *result = json_object_new_object(); json_str(result, "identifier", new_id); return json_string(result);
    }
    if (!identifier || !*identifier || !strcmp(identifier, "ROOT")) { if (object) json_object_put(object); *status = 400; return error_json("A mutable connection-group identifier is required."); }
    if (!strcmp(method, "DELETE")) {
        if (!can_modify_group(app, user_id, identifier, "DELETE")) { *status = 403; return error_json("Permission denied."); }
        const char *params[] = {identifier}; DbResult *r = db_query(app, "DELETE FROM guacamole_connection_group WHERE connection_group_id=$1", 1, params);
        int deleted = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r); if (!deleted) { *status = 404; return error_json("Connection group not found."); } return strdup("{}");
    }
    if (strcmp(method, "PUT") || !can_modify_group(app, user_id, identifier, "UPDATE")) { json_object_put(object); *status = strcmp(method, "PUT") ? 405 : 403; return error_json(strcmp(method, "PUT") ? "Method not allowed." : "Permission denied."); }
    const char *name = json_text_field(object, "name"); const char *parent = json_text_field(object, "parentIdentifier"); if (!parent) parent = "ROOT";
    const char *type = json_text_field(object, "type"); if (!type) type = "ORGANIZATIONAL";
    if (!name || !*name) { json_object_put(object); *status = 400; return error_json("Connection-group name is required."); }
    if (strcmp(parent, "ROOT")) {
        DbResult *ancestors = db_query(app,
            "WITH RECURSIVE ancestors(id) AS (SELECT CAST($1 AS INTEGER) "
            "UNION SELECT g.parent_id FROM guacamole_connection_group g JOIN ancestors a "
            "ON g.connection_group_id=a.id) SELECT 1 FROM ancestors WHERE id=CAST($2 AS INTEGER)",
            2, (const char *[]) {parent, identifier});
        int cycle = !ancestors || db_rows(ancestors) > 0;
        if (ancestors) db_result_free(ancestors);
        if (cycle) { json_object_put(object); *status = 400; return error_json("A group cannot be moved into itself or its descendants."); }
    }
    const char *params[] = {name, parent, type, identifier}; DbResult *r = db_query(app,
        "UPDATE guacamole_connection_group SET connection_group_name=$1,parent_id=NULLIF($2,'ROOT'),type=$3 WHERE connection_group_id=$4", 4, params);
    int updated = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r); if (!updated) { json_object_put(object); *status = 404; return error_json("Connection group not found."); }
    struct json_object *attributes = NULL; if (json_object_object_get_ex(object, "attributes", &attributes) && replace_attributes(app, 2, identifier, attributes)) { json_object_put(object); *status = 500; return error_json("Unable to save group attributes."); }
    json_object_put(object); return strdup("{}");
}

static char *sharing_profile_json(App *app, int user_id, const char *identifier)
{
    if (!user_system_admin(app, user_id)) {
        char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *permission_params[] = {uid, identifier};
        DbResult *p = db_query(app,
            "SELECT 1 FROM guacamole_sharing_profile_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id "
            "WHERE u.user_id=$1 AND p.sharing_profile_id=$2 AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER') LIMIT 1", 2, permission_params);
        int permitted = p && db_rows(p); if (p) db_result_free(p); if (!permitted) return NULL;
    }
    const char *params[] = {identifier}; DbResult *r = db_query(app,
        "SELECT sharing_profile_id,sharing_profile_name,primary_connection_id FROM guacamole_sharing_profile WHERE sharing_profile_id=$1", 1, params);
    if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return NULL; }
    struct json_object *o = json_object_new_object(); json_str(o, "identifier", db_value(r, 0, 0)); json_str(o, "name", db_value(r, 0, 1)); json_str(o, "primaryConnectionIdentifier", db_value(r, 0, 2));
    char profile_id[32]; copy_value(profile_id, sizeof(profile_id), db_value(r, 0, 0)); db_result_free(r); add_attributes(app, o, 4, profile_id);
    return json_string(o);
}

static char *sharing_profiles_json(App *app, int user_id)
{
    char admin[2], uid[32]; snprintf(admin, sizeof(admin), "%d", user_system_admin(app, user_id)); snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {admin, uid};
    DbResult *r = db_query(app,
        "SELECT s.sharing_profile_id,s.sharing_profile_name,s.primary_connection_id FROM guacamole_sharing_profile s "
        "WHERE $1='1' OR EXISTS (SELECT 1 FROM guacamole_sharing_profile_permission p WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND p.sharing_profile_id=s.sharing_profile_id AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER')) ORDER BY s.sharing_profile_name", 2, params);
    struct json_object *root = json_object_new_object();
    if (r) { for (int i = 0; i < db_rows(r); i++) { struct json_object *o = json_object_new_object(); json_str(o, "identifier", db_value(r, i, 0)); json_str(o, "name", db_value(r, i, 1)); json_str(o, "primaryConnectionIdentifier", db_value(r, i, 2)); json_object_object_add(root, db_value(r, i, 0), o); } db_result_free(r); }
    return json_string(root);
}

static char *sharing_profile_parameters_json(App *app, int user_id, const char *identifier)
{
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {uid, identifier};
    DbResult *r = db_query(app,
        "SELECT parameter_name,parameter_value FROM guacamole_sharing_profile_parameter WHERE sharing_profile_id=$2 "
        "AND ($1 IN (SELECT u2.user_id FROM guacamole_system_permission sp JOIN guacamole_user u2 ON u2.entity_id=sp.entity_id WHERE sp.permission='ADMINISTER') "
        "OR EXISTS (SELECT 1 FROM guacamole_sharing_profile_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id WHERE u.user_id=$1 AND p.sharing_profile_id=$2 AND p.permission IN ('READ','UPDATE','DELETE','ADMINISTER'))) ORDER BY parameter_name", 2, params);
    if (!r)
        return NULL;
    struct json_object *o = json_object_new_object();
    for (int i = 0; i < db_rows(r); i++)
        json_str(o, db_value(r, i, 0), db_value(r, i, 1));
    db_result_free(r);
    return json_string(o);
}

static int replace_sharing_parameters(App *app, const char *identifier, struct json_object *parameters)
{
    if (!valid_string_map(parameters)) return -1;
    const char *id_params[] = {identifier}; DbResult *r = db_query(app, "DELETE FROM guacamole_sharing_profile_parameter WHERE sharing_profile_id=$1", 1, id_params);
    if (!r)
        return -1;
    db_result_free(r);
    if (!parameters || json_object_get_type(parameters) != json_type_object)
        return 0;
    json_object_object_foreach(parameters, name, value) {
        if (json_object_get_type(value) != json_type_string) continue;
        const char *params[] = {identifier, name, json_object_get_string(value)};
        r = db_query(app, "INSERT INTO guacamole_sharing_profile_parameter (sharing_profile_id,parameter_name,parameter_value) VALUES ($1,$2,$3)", 3, params);
        if (!r)
            return -1;
        db_result_free(r);
    }
    return 0;
}

static int can_modify_sharing_profile(App *app, int user_id, const char *identifier, const char *permission)
{
    if (user_system_admin(app, user_id)) return 1;
    char uid[32]; snprintf(uid, sizeof(uid), "%d", user_id); const char *params[] = {uid, identifier, permission};
    DbResult *r = db_query(app,
        "SELECT 1 FROM guacamole_sharing_profile_permission p JOIN guacamole_user u ON u.entity_id=p.entity_id "
        "WHERE u.user_id=$1 AND p.sharing_profile_id=$2 AND p.permission=$3 LIMIT 1", 3, params);
    int yes = r && db_rows(r); if (r) db_result_free(r); return yes;
}

static char *sharing_profile_mutate(App *app, int user_id, const char *method,
                                    const char *identifier, const char *body, int *status)
{
    struct json_object *object = NULL; if (strcmp(method, "DELETE")) object = parse_json_body(body);
    if (strcmp(method, "DELETE") && !object) { *status = 400; return error_json("A JSON sharing-profile object is required."); }
    if (!strcmp(method, "POST")) {
        if (!user_system_permission(app, user_id, "CREATE_SHARING_PROFILE")) { json_object_put(object); *status = 403; return error_json("Permission denied."); }
        const char *name = json_text_field(object, "name"); const char *primary = json_text_field(object, "primaryConnectionIdentifier");
        if (!name || !*name || !primary || !*primary) { json_object_put(object); *status = 400; return error_json("Sharing-profile name and primary connection are required."); }
        const char *params[] = {name, primary}; DbResult *r = db_query(app,
            "INSERT INTO guacamole_sharing_profile (sharing_profile_name,primary_connection_id) VALUES ($1,$2) RETURNING sharing_profile_id", 2, params);
        if (!r || db_rows(r) != 1) { if (r) db_result_free(r); json_object_put(object); *status = 400; return error_json("Unable to create sharing profile."); }
        char new_id[32]; copy_value(new_id, sizeof(new_id), db_value(r, 0, 0)); db_result_free(r); struct json_object *parameters = NULL, *attributes = NULL; json_object_object_get_ex(object, "parameters", &parameters); json_object_object_get_ex(object, "attributes", &attributes);
        if (replace_sharing_parameters(app, new_id, parameters) || replace_attributes(app, 4, new_id, attributes)) { json_object_put(object); *status = 500; return error_json("Unable to save sharing profile details."); }
        json_object_put(object); struct json_object *result = json_object_new_object(); json_str(result, "identifier", new_id); return json_string(result);
    }
    if (!identifier || !*identifier) { if (object) json_object_put(object); *status = 400; return error_json("A sharing-profile identifier is required."); }
    if (!strcmp(method, "DELETE")) {
        if (!can_modify_sharing_profile(app, user_id, identifier, "DELETE")) { *status = 403; return error_json("Permission denied."); }
        const char *params[] = {identifier}; DbResult *r = db_query(app, "DELETE FROM guacamole_sharing_profile WHERE sharing_profile_id=$1", 1, params); int deleted = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r); if (!deleted) { *status = 404; return error_json("Sharing profile not found."); } return strdup("{}");
    }
    if (strcmp(method, "PUT") || !can_modify_sharing_profile(app, user_id, identifier, "UPDATE")) { json_object_put(object); *status = strcmp(method, "PUT") ? 405 : 403; return error_json(strcmp(method, "PUT") ? "Method not allowed." : "Permission denied."); }
    const char *name = json_text_field(object, "name"); const char *primary = json_text_field(object, "primaryConnectionIdentifier"); if (!name || !*name || !primary || !*primary) { json_object_put(object); *status = 400; return error_json("Sharing-profile name and primary connection are required."); }
    const char *params[] = {name, primary, identifier}; DbResult *r = db_query(app, "UPDATE guacamole_sharing_profile SET sharing_profile_name=$1,primary_connection_id=$2 WHERE sharing_profile_id=$3", 3, params); int updated = r && db_affected_text(r) && atoi(db_affected_text(r)) > 0; if (r) db_result_free(r); if (!updated) { json_object_put(object); *status = 404; return error_json("Sharing profile not found."); }
    struct json_object *parameters = NULL, *attributes = NULL; if (json_object_object_get_ex(object, "parameters", &parameters) && replace_sharing_parameters(app, identifier, parameters)) { json_object_put(object); *status = 500; return error_json("Unable to save sharing profile parameters."); }
    if (json_object_object_get_ex(object, "attributes", &attributes) && replace_attributes(app, 4, identifier, attributes)) { json_object_put(object); *status = 500; return error_json("Unable to save sharing profile attributes."); }
    json_object_put(object); return strdup("{}");
}

static char *tunnels_json(App *app, const char *owner_token)
{
    struct json_object *root = json_object_new_array();
    pthread_mutex_lock(&app->tunnel_lock);
    for (Tunnel *t = app->tunnels; t; t = t->next)
        if (!strcmp(t->owner_token, owner_token) && t->uuid[0])
            json_object_array_add(root, json_object_new_string(t->uuid));
    pthread_mutex_unlock(&app->tunnel_lock);
    return json_string(root);
}

static char *tunnel_protocol_json(App *app, const char *uuid, const char *owner_token)
{
    char protocol[GUAC_MAX_PROTOCOL] = "";
    int initial_dpi = 0;
    pthread_mutex_lock(&app->tunnel_lock);
    for (Tunnel *t = app->tunnels; t; t = t->next) {
        if (!strcmp(t->uuid, uuid) && !strcmp(t->owner_token, owner_token)) {
            copy_value(protocol, sizeof(protocol), t->protocol);
            /* Reattachment resizes the existing terminal without changing
             * the DPI at which its font was initially rasterized. */
            if (!strcmp(protocol, "ssh") || !strcmp(protocol, "telnet")) {
                char *end;
                long dpi = strtol(t->dpi, &end, 10);
                if (!*end && dpi > 0 && dpi <= 1536)
                    initial_dpi = (int)dpi;
            }
            break;
        }
    }
    pthread_mutex_unlock(&app->tunnel_lock);
    if (!protocol[0]) return NULL;
    char *metadata = protocols_json(app);
    struct json_object *protocols = metadata ? json_tokener_parse(metadata) : NULL;
    free(metadata);
    struct json_object *definition = NULL;
    if (protocols && json_object_object_get_ex(protocols, protocol, &definition)) {
        json_object_get(definition);
        json_object_put(protocols);
    } else {
        if (protocols) json_object_put(protocols);
        definition = json_object_new_object();
        json_str(definition, "name", protocol);
        json_object_object_add(definition, "connectionForms", json_object_new_array());
    }
    if (initial_dpi)
        json_object_object_add(definition, "initialDpi", json_object_new_int(initial_dpi));
    return json_string(definition);
}

static char *tunnel_sharing_profiles_json(App *app, const char *uuid,
                                          const char *owner_token)
{
    char connection_id[64] = "";
    int user_id = 0;
    pthread_mutex_lock(&app->tunnel_lock);
    for (Tunnel *t = app->tunnels; t; t = t->next) {
        if (!strcmp(t->uuid, uuid) && !strcmp(t->owner_token, owner_token)) {
            copy_value(connection_id, sizeof(connection_id), t->connection_id);
            user_id = t->user_id;
            break;
        }
    }
    pthread_mutex_unlock(&app->tunnel_lock);
    if (!connection_id[0]) return NULL;
    char admin[2], uid[32];
    snprintf(admin, sizeof(admin), "%d", user_system_admin(app, user_id));
    snprintf(uid, sizeof(uid), "%d", user_id);
    const char *params[] = {admin, uid, connection_id};
    DbResult *r = db_query(app,
        "SELECT s.sharing_profile_id,s.sharing_profile_name,s.primary_connection_id "
        "FROM guacamole_sharing_profile s WHERE s.primary_connection_id=$3 AND "
        "($1='1' OR EXISTS (SELECT 1 FROM guacamole_sharing_profile_permission p "
        "WHERE p.entity_id=(SELECT entity_id FROM guacamole_user WHERE user_id=$2) "
        "AND p.sharing_profile_id=s.sharing_profile_id AND p.permission IN "
        "('READ','UPDATE','DELETE','ADMINISTER'))) ORDER BY s.sharing_profile_name", 3, params);
    struct json_object *root = json_object_new_object();
    if (r) {
        for (int i = 0; i < db_rows(r); i++) {
            struct json_object *o = json_object_new_object();
            json_str(o, "identifier", db_value(r, i, 0));
            json_str(o, "name", db_value(r, i, 1));
            json_str(o, "primaryConnectionIdentifier", db_value(r, i, 2));
            json_object_object_add(root, db_value(r, i, 0), o);
        }
        db_result_free(r);
    }
    return json_string(root);
}

static int split_path(char *path, char **parts, int max_parts)
{
    int n = 0; char *p = path; while (*p == '/') p++;
    while (*p && n < max_parts) { parts[n++] = p; char *slash = strchr(p, '/'); if (!slash) break; *slash = '\0'; p = slash + 1; }
    return n;
}

struct token_header_match { char name[64]; int length; };

static void find_token_header(const char *name, int length, void *opaque)
{
    struct token_header_match *match = opaque;
    if (match->length || length != 16 || strncasecmp(name, "Guacamole-Token:", 16)) return;
    memcpy(match->name, name, (size_t)length); match->name[length] = '\0'; match->length = length;
}

static int auth_header(struct lws *wsi, char *token, size_t size)
{
    if (lws_hdr_custom_copy(wsi, token, (int)size, "Guacamole-Token:", 16) > 0) return 1;
    struct token_header_match match = {{0}, 0};
    lws_hdr_custom_name_foreach(wsi, find_token_header, &match);
    return match.length && lws_hdr_custom_copy(wsi, token, (int)size, match.name, match.length) > 0;
}

static int request_token(struct lws *wsi, char *token, size_t size)
{
    if (auth_header(wsi, token, size)) return 1;
    return lws_get_urlarg_by_name_safe(wsi, "token", token, size) >= 0 && token[0];
}

static Token *authenticated(App *app, struct lws *wsi)
{
    char token[GUAC_MAX_TOKEN]; return request_token(wsi, token, sizeof(token)) ? token_lookup(app, token) : NULL;
}

static char *api_route_impl(App *app, struct lws *wsi, const char *request_path,
                       const char *method, const char *body, int *status)
{
    *status = 200; char path[PATH_MAX]; copy_value(path, sizeof(path), request_path);
    if (!strcmp(path, "/guacamole") || !strncmp(path, "/guacamole/", 11)) { memmove(path, path + 10, strlen(path + 10) + 1); if (!*path) copy_value(path, sizeof(path), "/"); }
    char *query = strchr(path, '?'); if (query) *query = '\0';
    char *parts[32]; int n = split_path(path, parts, 32);
    if (n == 2 && !strcmp(parts[0], "api") && !strcmp(parts[1], "tokens") && !strcmp(method, "POST")) {
        char existing_token[GUAC_MAX_TOKEN];
        if (form_value(body ? body : "", "token", existing_token, sizeof(existing_token))) {
            Token *existing = token_lookup(app, existing_token);
            if (existing) {
                struct json_object *o = json_object_new_object();
                json_str(o, "authToken", existing->value);
                json_str(o, "username", existing->username);
                json_str(o, "dataSource", existing->datasource);
                struct json_object *available = json_object_new_array();
                json_object_array_add(available, json_object_new_string(existing->datasource));
                if (strcmp(existing->datasource, "quickconnect")) json_object_array_add(available, json_object_new_string("quickconnect"));
                json_object_object_add(o, "availableDataSources", available);
                return json_string(o);
            }
        }
        char username[GUAC_MAX_USER], password[GUAC_MAX_FIELD];
        if (!form_value(body ? body : "", "username", username, sizeof(username)) || !form_value(body ? body : "", "password", password, sizeof(password))) {
            *status = 403; return auth_error_json("Invalid login", "INVALID_CREDENTIALS", 1);
        }
        int user_id = 0; if (!jdbc_password_ok(app, username, password, &user_id)) { *status = 403; return auth_error_json("Invalid login", "INVALID_CREDENTIALS", 1); }
        Token *t = token_create(app, username, user_id); if (!t) { *status = 500; return error_json("Unable to create session."); }
        struct json_object *o = json_object_new_object(); json_str(o, "authToken", t->value); json_str(o, "username", t->username); json_str(o, "dataSource", t->datasource);
        struct json_object *available = json_object_new_array();
        json_object_array_add(available, json_object_new_string(t->datasource));
        if (strcmp(t->datasource, "quickconnect")) json_object_array_add(available, json_object_new_string("quickconnect"));
        json_object_object_add(o, "availableDataSources", available); return json_string(o);
    }
    if (n == 2 && !strcmp(parts[0], "api") && !strcmp(parts[1], "languages")) {
        struct json_object *o = json_object_new_object(); json_str(o, "en", "English"); json_str(o, "de", "Deutsch"); json_str(o, "es", "Español"); json_str(o, "fr", "Français"); json_str(o, "it", "Italiano"); json_str(o, "ja", "日本語"); json_str(o, "ko", "한국어"); json_str(o, "nl", "Nederlands"); json_str(o, "no", "Norsk"); json_str(o, "pl", "Polski"); json_str(o, "pt", "Português"); json_str(o, "ru", "Русский"); json_str(o, "zh", "中文"); json_str(o, "cs", "Čeština"); json_str(o, "ca", "Català"); return json_string(o);
    }
    if (n == 2 && !strcmp(parts[0], "api") && !strcmp(parts[1], "patches")) return strdup("[]");
    Token *t = authenticated(app, wsi); if (!t) { *status = 403; return auth_error_json("Permission Denied.", "PERMISSION_DENIED", 0); }
    if (n == 2 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session")) {
        if (!strcmp(method, "DELETE")) { char token[GUAC_MAX_TOKEN]; if (request_token(wsi, token, sizeof(token))) token_remove(app, token); }
        return strdup("{}");
    }
    if (n == 3 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session") && !strcmp(parts[2], "tunnels")) return tunnels_json(app, t->value);
    if (n == 5 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session") && !strcmp(parts[2], "tunnels") && !strcmp(parts[4], "protocol")) {
        char *protocol = tunnel_protocol_json(app, parts[3], t->value);
        if (!protocol) { *status = 404; return error_json("Tunnel not found."); }
        return protocol;
    }
    if (n == 7 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session") &&
        !strcmp(parts[2], "tunnels") && !strcmp(parts[4], "activeConnection") &&
        !strcmp(parts[5], "connection") && !strcmp(parts[6], "sharingProfiles") &&
        !strcmp(method, "GET")) {
        char *profiles = tunnel_sharing_profiles_json(app, parts[3], t->value);
        if (!profiles) { *status = 404; return error_json("Tunnel not found."); }
        return profiles;
    }
    if (n == 5 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session") &&
        !strcmp(parts[2], "ext") && !strcmp(parts[3], "quickconnect") &&
        !strcmp(parts[4], "create") && !strcmp(method, "POST")) {
        char uri[GUAC_MAX_HTTP_BODY];
        if (!form_value(body ? body : "", "uri", uri, sizeof(uri)) || !uri[0]) {
            *status = 400; return error_json("A connection URI is required.");
        }
        QuickConnection *q = quick_create(app, t->value, uri);
        if (!q) { *status = 400; return error_json("Invalid Quick Connect URI."); }
        struct json_object *o = json_object_new_object(); json_str(o, "identifier", q->identifier);
        return json_string(o);
    }
    if (n >= 5 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session") &&
        !strcmp(parts[2], "data") && !strcmp(parts[3], "quickconnect")) {
        if (!strcmp(parts[4], "activeConnections") && n == 5 && !strcmp(method, "GET")) return active_connections_json(app, t, "quickconnect", NULL);
        if (!strcmp(parts[4], "activeConnections") && n == 6 && !strcmp(method, "GET")) return active_connections_json(app, t, "quickconnect", parts[5]);
        if (!strcmp(parts[4], "activeConnections") && n == 5 && !strcmp(method, "PATCH")) return active_connections_patch(app, t, "quickconnect", body, status);
        if (!strcmp(parts[4], "schema") && n == 6 && !strcmp(parts[5], "protocols")) return protocols_json(app);
        if (!strcmp(parts[4], "schema") && n == 6) return strdup("[]");
        if (!strcmp(parts[4], "self") && n == 6 &&
            (!strcmp(parts[5], "effectivePermissions") || !strcmp(parts[5], "permissions")))
            return strdup("{\"connectionPermissions\":{},\"connectionGroupPermissions\":{},\"sharingProfilePermissions\":{},\"activeConnectionPermissions\":{},\"userPermissions\":{},\"userGroupPermissions\":{},\"systemPermissions\":[]}");
        if (!strcmp(parts[4], "connectionGroups") && n == 7 &&
            !strcmp(parts[6], "tree")) return quick_tree_json(app, t->value);
        if (!strcmp(parts[4], "connectionGroups") && n == 6) return quick_tree_json(app, t->value);
        if (!strcmp(parts[4], "connections") && n == 6) {
            char *result = quick_connection_json(app, t->value, parts[5]);
            if (!result) *status = 404;
            return result;
        }
        if (!strcmp(parts[4], "connections") && n == 7 && !strcmp(parts[6], "parameters")) {
            char *result = quick_parameters_json(app, t->value, parts[5]);
            if (!result) *status = 404;
            return result;
        }
        if (!strcmp(parts[4], "connections") && n == 7 && !strcmp(parts[6], "history")) return strdup("[]");
        if (!strcmp(parts[4], "history") && n == 6 && !strcmp(parts[5], "connections")) return strdup("[]");
    }
    if (n >= 5 && !strcmp(parts[0], "api") && !strcmp(parts[1], "session") && !strcmp(parts[2], "data") && !strcmp(parts[3], t->datasource)) {
        if (!strcmp(parts[4], "activeConnections") && n == 5 && !strcmp(method, "GET")) return active_connections_json(app, t, t->datasource, NULL);
        if (!strcmp(parts[4], "activeConnections") && n == 6 && !strcmp(method, "GET")) return active_connections_json(app, t, t->datasource, parts[5]);
        if (!strcmp(parts[4], "activeConnections") && n == 5 && !strcmp(method, "PATCH")) return active_connections_patch(app, t, t->datasource, body, status);
        if (!strcmp(parts[4], "self") && n == 6 && !strcmp(parts[5], "userGroups") && !strcmp(method, "GET")) return parent_user_groups_json(app, t->username, 0);
        if (!strcmp(parts[4], "self") && n == 6 && !strcmp(parts[5], "permissions")) {
            if (!strcmp(method, "PATCH")) {
                char entity_id[32];
                if (user_entity_for_id(app, t->user_id, entity_id, sizeof(entity_id))) { *status = 404; return NULL; }
                return permissions_patch(app, t->user_id, entity_id, body, status);
            }
            if (!strcmp(method, "GET")) return permissions_json(app, t->user_id);
        }
        if (!strcmp(parts[4], "self") && n == 6 && !strcmp(parts[5], "effectivePermissions") && !strcmp(method, "GET")) return permissions_json(app, t->user_id);
        if (!strcmp(parts[4], "schema") && n == 6 && !strcmp(parts[5], "protocols")) return protocols_json(app);
        if (!strcmp(parts[4], "schema") && n == 6 && (!strcmp(parts[5], "userAttributes") || !strcmp(parts[5], "userPreferenceAttributes") || !strcmp(parts[5], "userGroupAttributes") || !strcmp(parts[5], "connectionAttributes") || !strcmp(parts[5], "sharingProfileAttributes") || !strcmp(parts[5], "connectionGroupAttributes"))) return strdup("[]");
        if (!strcmp(parts[4], "connectionGroups") && n == 5 && !strcmp(method, "POST")) return connection_group_mutate(app, t->user_id, method, NULL, body, status);
        if (!strcmp(parts[4], "connectionGroups") && n == 6 && (!strcmp(method, "PUT") || !strcmp(method, "DELETE"))) return connection_group_mutate(app, t->user_id, method, parts[5], body, status);
        if (!strcmp(parts[4], "connectionGroups") && n == 7 && !strcmp(parts[6], "tree") && !strcmp(method, "GET")) return connection_group_tree_json(app, t->user_id, parts[5]);
        if (!strcmp(parts[4], "connectionGroups") && n == 6 && !strcmp(method, "GET")) { char *result = connection_group_json(app, t->user_id, parts[5]); if (!result) *status = 404; return result; }
        if (!strcmp(parts[4], "connections") && n == 5 && !strcmp(method, "POST")) return connection_mutate(app, t->user_id, method, NULL, body, status);
        if (!strcmp(parts[4], "connections") && n == 6 && (!strcmp(method, "PUT") || !strcmp(method, "DELETE"))) return connection_mutate(app, t->user_id, method, parts[5], body, status);
        if (!strcmp(parts[4], "connections") && n == 5) return connections_json(app, t->user_id);
        if (!strcmp(parts[4], "connections") && n == 6) return connection_json(app, t->user_id, parts[5]);
        /* Stored parameters may contain credentials. Opening a tunnel
         * only requires READ and obtains its settings internally. */
        if (n == 7 && !strcmp(parts[6], "parameters") &&
                (!strcmp(parts[4], "connections") || !strcmp(parts[4], "sharingProfiles"))) {
            int profile = !strcmp(parts[4], "sharingProfiles");
            if (strcmp(method, "GET")) {
                *status = 405;
                return error_json("Method not allowed.");
            }
            int allowed = profile
                    ? can_modify_sharing_profile(app, t->user_id, parts[5], "UPDATE")
                    : can_modify_connection(app, t->user_id, parts[5], "UPDATE");
            if (!allowed) {
                *status = 403;
                return error_json("Permission denied.");
            }
            return profile ? sharing_profile_parameters_json(app, t->user_id, parts[5])
                           : connection_parameters_json(app, t->user_id, parts[5]);
        }
        if (!strcmp(parts[4], "connections") && n == 7 && !strcmp(parts[6], "history") && !strcmp(method, "GET")) return connection_history_json(app, t->user_id, parts[5]);
        if (!strcmp(parts[4], "history") && n == 6 && !strcmp(parts[5], "connections") && !strcmp(method, "GET")) return connection_history_json(app, t->user_id, NULL);
        if (!strcmp(parts[4], "users") && n == 5 && !strcmp(method, "POST")) return user_mutate(app, t->user_id, method, NULL, body, status);
        if (!strcmp(parts[4], "users") && n == 6 && (!strcmp(method, "PUT") || !strcmp(method, "DELETE"))) return user_mutate(app, t->user_id, method, parts[5], body, status);
        if (!strcmp(parts[4], "users") && n == 7 && !strcmp(parts[6], "password") && !strcmp(method, "PUT")) return user_password_update(app, t->user_id, parts[5], body, status);
        if (!strcmp(parts[4], "users") && n == 5) return users_json(app, t->user_id);
        if (!strcmp(parts[4], "users") && n == 6) return user_json(app, parts[5]);
        if (!strcmp(parts[4], "users") && n == 7 && !strcmp(parts[6], "userGroups") && !strcmp(method, "GET")) return parent_user_groups_json(app, parts[5], 0);
        if (!strcmp(parts[4], "users") && n == 7 && !strcmp(parts[6], "userGroups") && !strcmp(method, "PATCH")) return membership_patch(app, t->user_id, parts[5], 0, "parents", body, status);
        if (!strcmp(parts[4], "users") && n == 7 &&
            (!strcmp(parts[6], "permissions") || !strcmp(parts[6], "effectivePermissions"))) {
            char entity_id[32];
            if (entity_for_identifier(app, parts[5], 0, entity_id, sizeof(entity_id))) { *status = 404; return NULL; }
            if (!strcmp(method, "PATCH") && !strcmp(parts[6], "permissions")) return permissions_patch(app, t->user_id, entity_id, body, status);
            int target_id = user_id_for_name(app, parts[5]);
            if (!target_id) { *status = 404; return NULL; }
            return permissions_json(app, target_id);
        }
        if (!strcmp(parts[4], "userGroups") && n == 5 && !strcmp(method, "GET")) return user_groups_json(app, t->user_id);
        if (!strcmp(parts[4], "userGroups") && n == 5 && !strcmp(method, "POST")) return user_group_mutate(app, t->user_id, method, NULL, body, status);
        if (!strcmp(parts[4], "userGroups") && n == 6 && (!strcmp(method, "PUT") || !strcmp(method, "DELETE"))) return user_group_mutate(app, t->user_id, method, parts[5], body, status);
        if (!strcmp(parts[4], "userGroups") && n == 6 && !strcmp(method, "GET")) { char *result = user_group_json(app, t->user_id, parts[5]); if (!result) *status = 404; return result; }
        if (!strcmp(parts[4], "userGroups") && n == 7 && !strcmp(parts[6], "permissions")) {
            char entity_id[32];
            if (entity_for_identifier(app, parts[5], 1, entity_id, sizeof(entity_id))) { *status = 404; return NULL; }
            if (!strcmp(method, "PATCH")) return permissions_patch(app, t->user_id, entity_id, body, status);
            if (!strcmp(method, "GET")) return group_permissions_json(app, entity_id);
        }
        if (!strcmp(parts[4], "userGroups") && n == 7 && !strcmp(parts[6], "userGroups")) {
            if (!strcmp(method, "GET")) return parent_user_groups_json(app, parts[5], 1);
            if (!strcmp(method, "PATCH")) return membership_patch(app, t->user_id, parts[5], 1, "parents", body, status);
        }
        if (!strcmp(parts[4], "userGroups") && n == 7 && !strcmp(parts[6], "memberUsers")) {
            if (!strcmp(method, "GET")) { char *result = group_members_json(app, parts[5], 0); if (!result) *status = 404; return result; }
            if (!strcmp(method, "PATCH")) return membership_patch(app, t->user_id, parts[5], 1, "users", body, status);
        }
        if (!strcmp(parts[4], "userGroups") && n == 7 && !strcmp(parts[6], "memberUserGroups")) {
            if (!strcmp(method, "GET")) { char *result = group_members_json(app, parts[5], 1); if (!result) *status = 404; return result; }
            if (!strcmp(method, "PATCH")) return membership_patch(app, t->user_id, parts[5], 1, "groups", body, status);
        }
        if (!strcmp(parts[4], "sharingProfiles") && n == 5 && !strcmp(method, "POST")) return sharing_profile_mutate(app, t->user_id, method, NULL, body, status);
        if (!strcmp(parts[4], "sharingProfiles") && n == 6 && (!strcmp(method, "PUT") || !strcmp(method, "DELETE"))) return sharing_profile_mutate(app, t->user_id, method, parts[5], body, status);
        if (!strcmp(parts[4], "sharingProfiles") && n == 5 && !strcmp(method, "GET")) return sharing_profiles_json(app, t->user_id);
        if (!strcmp(parts[4], "sharingProfiles") && n == 6 && !strcmp(method, "GET")) { char *result = sharing_profile_json(app, t->user_id, parts[5]); if (!result) *status = 404; return result; }
        if (n == 5) return strdup("{}");
    }
    *status = 404; return error_json("Resource not found.");
}

static char *api_route(App *app, struct lws *wsi, const char *path,
                       const char *method, const char *body, int *status)
{
    int mutation = strcmp(method, "GET") &&
                   strstr(path, "/api/session/data/") != NULL;
    if (!mutation) return api_route_impl(app, wsi, path, method, body, status);

    pthread_mutex_lock(&app->db_lock);
    transaction_app = app;
    transaction_failed = 0;
    DbResult *r = db_query(app, "BEGIN IMMEDIATE", 0, NULL);
    char *result = NULL;
    if (r) {
        db_result_free(r);
        result = api_route_impl(app, wsi, path, method, body, status);
        if (result && *status < 400 && !transaction_failed) {
            r = db_query(app, "COMMIT", 0, NULL);
            if (r) db_result_free(r);
        }
        else r = NULL;
        if (!r) {
            DbResult *rollback = db_query(app, "ROLLBACK", 0, NULL);
            if (rollback) db_result_free(rollback);
        }
    }
    else *status = 500;

    if (transaction_failed && *status < 400) *status = 500;
    if (*status == 500) {
        free(result);
        result = error_json("Unable to save changes; no database changes were committed.");
    }
    transaction_app = NULL;
    pthread_mutex_unlock(&app->db_lock);
    return result;
}

static const char *mime_type(const char *path)
{
    const char *ext = strrchr(path, '.'); if (!ext) return "application/octet-stream";
    if (!strcmp(ext, ".html")) return "text/html; charset=utf-8";
    if (!strcmp(ext, ".js")) return "application/javascript; charset=utf-8";
    if (!strcmp(ext, ".css")) return "text/css; charset=utf-8";
    if (!strcmp(ext, ".json")) return "application/json; charset=utf-8";
    if (!strcmp(ext, ".svg")) return "image/svg+xml";
    if (!strcmp(ext, ".png")) return "image/png";
    if (!strcmp(ext, ".ico")) return "image/x-icon";
    if (!strcmp(ext, ".txt")) return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

static int write_http_response(struct lws *wsi, int status, const char *type, const char *body)
{
    struct http_pss *pss = lws_wsi_user(wsi);
    size_t len = body ? strlen(body) : 0;
    unsigned char *response = malloc(LWS_PRE + len + 1);
    if (!response) return -1;
    if (len) memcpy(response + LWS_PRE, body, len);
    free(pss->response);
    pss->response = response;
    pss->response_len = len;
    pss->response_offset = 0;
    pss->response_type = type;
    pss->response_status = status;
    pss->response_headers_sent = 0;
    lws_callback_on_writable(wsi);
    return 0;
}

static int write_http_pending(struct lws *wsi, struct http_pss *pss)
{
    if (!pss->response_headers_sent) {
        unsigned char headers[LWS_PRE + 2048];
        unsigned char *p = headers + LWS_PRE, *end = headers + sizeof(headers);
        if (lws_add_http_header_status(wsi, pss->response_status, &p, end) ||
            lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_CONTENT_TYPE,
                (const unsigned char *)pss->response_type, (int)strlen(pss->response_type), &p, end) ||
            lws_add_http_header_content_length(wsi, (lws_filepos_t)pss->response_len, &p, end) ||
            lws_add_http_header_by_name(wsi, (const unsigned char *)"Cache-Control:",
                (const unsigned char *)"no-store", 8, &p, end) ||
            lws_finalize_http_header(wsi, &p, end)) return -1;
        size_t len = (size_t)(p - (headers + LWS_PRE));
        if (lws_write(wsi, headers + LWS_PRE, len, LWS_WRITE_HTTP_HEADERS) != (int)len)
            return -1;
        pss->response_headers_sent = 1;
        lws_callback_on_writable(wsi);
        return 0;
    }

    size_t remaining = pss->response_len - pss->response_offset;
    size_t len = remaining < GUAC_WS_CHUNK ? remaining : GUAC_WS_CHUNK;
    if (len && lws_write(wsi, pss->response + LWS_PRE + pss->response_offset,
                        len, len == remaining ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP) != (int)len)
        return -1;
    pss->response_offset += len;
    if (pss->response_offset < pss->response_len) {
        lws_callback_on_writable(wsi);
        return 0;
    }

    /* Completion can release pss immediately. Clear it before that call. */
    free(pss->response);
    pss->response = NULL;
    pss->response_len = pss->response_offset = 0;
    return lws_http_transaction_completed(wsi) ? -1 : 0;
}

static int serve_static(App *app, struct lws *wsi, const char *request_path)
{
    char path[PATH_MAX]; copy_value(path, sizeof(path), request_path); char *query = strchr(path, '?'); if (query) *query = '\0';
    if (!strcmp(path, "/guacamole") || !strncmp(path, "/guacamole/", 11)) { memmove(path, path + 10, strlen(path + 10) + 1); if (!*path) copy_value(path, sizeof(path), "/"); }
    if (!strcmp(path, "/") || !strcmp(path, "")) copy_value(path, sizeof(path), "/index.html");
    if (!strcmp(path, "/session-policy.js")) {
        char policy[160];
        snprintf(policy, sizeof(policy),
                "window.guacSessionPolicy={persistent:%s,thumbnails:%s};",
                app->cfg.persistence_disabled ? "false" : "true",
                app->cfg.thumbnails_disabled ? "false" : "true");
        return write_http_response(wsi, 200, mime_type(path), policy);
    }
    if (strstr(path, "..") || path[0] != '/') return write_http_response(wsi, 400, "application/json", "{\"message\":\"Bad path.\"}");
    char filename[PATH_MAX]; if (snprintf(filename, sizeof(filename), "%s%s", app->cfg.web_root, path) >= (int)sizeof(filename)) return write_http_response(wsi, 414, "application/json", "{\"message\":\"Path too long.\"}");
    struct stat st; if (stat(filename, &st) || !S_ISREG(st.st_mode)) return write_http_response(wsi, 404, "application/json", "{\"message\":\"Not found.\"}");
    struct http_pss *pss = lws_wsi_user(wsi);
    pss->serving_file = 1;
    int rc = lws_serve_http_file(wsi, filename, mime_type(filename), NULL, 0);
    return rc < 0 ? -1 : rc;
}

static int http_callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    struct http_pss *pss = user; App *app = lws_context_user(lws_get_context(wsi));
    switch (reason) {
    case LWS_CALLBACK_HTTP: {
        free(pss->body);
        pss->body = NULL;
        pss->body_len = 0;
        char uri[PATH_MAX] = "/";
        const char *method = "GET";
        int uri_len = 0;
        if ((uri_len = lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_POST_URI)) > 0)
            method = "POST";
        else if ((uri_len = lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_PUT_URI)) > 0)
            method = "PUT";
        else if ((uri_len = lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_PATCH_URI)) > 0)
            method = "PATCH";
        else if ((uri_len = lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_DELETE_URI)) > 0)
            method = "DELETE";
        else {
            uri_len = lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_GET_URI);
            if (uri_len <= 0 && len && in) {
                size_t copy_len = len < sizeof(uri) - 1 ? len : sizeof(uri) - 1;
                memcpy(uri, in, copy_len); uri[copy_len] = '\0'; uri_len = (int)copy_len;
            }
            if (uri_len <= 0) copy_value(uri, sizeof(uri), "/");
        }
        copy_value(pss->path, sizeof(pss->path), uri); copy_value(pss->method, sizeof(pss->method), method);
        pss->post = strcmp(method, "GET") != 0;
        if (!strcmp(method, "DELETE")) {
            int status = 200;
            char *body = api_route(app, wsi, pss->path, method, NULL, &status);
            if (!body) { status = 404; body = error_json("Resource not found."); }
            pss->post = 0;
            int rc = write_http_response(wsi, status, "application/json; charset=utf-8", body);
            free(body);
            return rc;
        }
        if (pss->post) {
            char content_length[32] = {0};
            int content_length_len = lws_hdr_copy(wsi, content_length, sizeof(content_length), WSI_TOKEN_HTTP_CONTENT_LENGTH);
            if (content_length_len > 0 && atoi(trim(content_length)) != 0) return 0;
            int status = 200;
            char *body = api_route(app, wsi, pss->path, pss->method, NULL, &status);
            if (!body) { status = 404; body = error_json("Resource not found."); }
            pss->post = 0;
            int rc = write_http_response(wsi, status, "application/json; charset=utf-8", body);
            free(body); return rc;
        }
        char stripped[PATH_MAX]; copy_value(stripped, sizeof(stripped), uri); if (!strcmp(stripped, "/guacamole") || !strncmp(stripped, "/guacamole/", 11)) memmove(stripped, stripped + 10, strlen(stripped + 10) + 1);
        if (!strncmp(stripped, "/api/", 5) || !strcmp(stripped, "/api")) { int status = 200; char *body = api_route(app, wsi, uri, "GET", NULL, &status); if (!body) { status = 404; body = error_json("Resource not found."); } int rc = write_http_response(wsi, status, "application/json; charset=utf-8", body); free(body); return rc; }
        return serve_static(app, wsi, uri);
    }
    case LWS_CALLBACK_HTTP_BODY:
        if (!pss->post || !in || !len)
            return 0;
        if (pss->body_len + len > GUAC_MAX_HTTP_BODY)
            return -1;
        if (!pss->body)
            pss->body = malloc(GUAC_MAX_HTTP_BODY + 1);
        if (!pss->body)
            return -1;
        memcpy(pss->body + pss->body_len, in, len);
        pss->body_len += len;
        pss->body[pss->body_len] = '\0';
        return 0;
    case LWS_CALLBACK_HTTP_BODY_COMPLETION: {
        if (!pss->post) return 0;
        int status = 200;
        char *request_body = pss->body;
        pss->body = NULL;
        pss->body_len = 0;
        pss->post = 0;
        char *body = api_route(app, wsi, pss->path, pss->method,
                               request_body, &status);
        free(request_body);
        if (!body) { status = 404; body = error_json("Resource not found."); }
        int rc = write_http_response(wsi, status,
                "application/json; charset=utf-8", body);
        free(body);
        return rc;
    }
    case LWS_CALLBACK_HTTP_WRITEABLE:
        if (pss->response) return write_http_pending(wsi, pss);
        return pss->serving_file ? lws_serve_http_file_fragment(wsi) : 0;
    case LWS_CALLBACK_HTTP_FILE_COMPLETION:
        pss->serving_file = 0;
        return lws_http_transaction_completed(wsi);
    case LWS_CALLBACK_CLOSED_HTTP:
        if (pss) {
            free(pss->body); pss->body = NULL;
            free(pss->response); pss->response = NULL;
        }
        return 0;
    default: return 0;
    }
}

static int append_bytes(unsigned char **buffer, size_t *used, size_t *capacity,
                        const unsigned char *data, size_t len)
{
    if (!len) return 0;
    if (len > GUAC_MAX_QUEUE - *used) return -1;
    size_t needed = *used + len;
    if (*capacity < needed) {
        size_t capacity_next = *capacity ? *capacity : 65536;
        while (capacity_next < needed) {
            if (capacity_next > GUAC_MAX_QUEUE / 2) {
                capacity_next = GUAC_MAX_QUEUE;
                break;
            }
            capacity_next *= 2;
        }
        unsigned char *grown = realloc(*buffer, capacity_next);
        if (!grown) return -1;
        *buffer = grown;
        *capacity = capacity_next;
    }
    memcpy(*buffer + *used, data, len);
    *used += len;
    return 0;
}

/*
 * Track the outgoing Guacamole instruction framing.  Keepalive replies are
 * separate from the guacd byte stream and may only be emitted when this
 * parser is between complete instructions.  Injecting a reply into an
 * element value (especially a blob) corrupts the protocol stream.
 */
static void tunnel_output_invalid(Tunnel *t, const char *state,
                                  unsigned char byte)
{
    log_msg("output framing invalid uuid=%s state=%s byte=0x%02x",
            t->uuid, state, byte);
    t->output_invalid = 1;
    t->output_boundary = 0;
}

static void tunnel_output_consume(Tunnel *t, const unsigned char *data,
                                  size_t len)
{
    if (t->output_invalid) return;

    while (len) {
        unsigned char c = *data++;
        len--;

        switch (t->output_state) {
        case GUAC_OUTPUT_LENGTH:
            if (c >= '0' && c <= '9') {
                unsigned int digit = (unsigned int)(c - '0');
                if (t->output_element_length >
                    (SIZE_MAX - digit) / 10) {
                    tunnel_output_invalid(t, "length-overflow", c);
                    return;
                }
                t->output_element_length =
                    t->output_element_length * 10 + digit;
                t->output_boundary = 0;
            }
            else if (c == '.') {
                t->output_value_remaining = t->output_element_length;
                t->output_element_length = 0;
                t->output_state = GUAC_OUTPUT_VALUE;
                t->output_boundary = 0;
            }
            else {
                tunnel_output_invalid(t, "length", c);
                return;
            }
            break;

        case GUAC_OUTPUT_VALUE:
            if (t->output_utf8_remaining) {
                if ((c & 0xc0) != 0x80) {
                    tunnel_output_invalid(t, "utf8", c);
                    return;
                }
                if (!--t->output_utf8_remaining)
                    t->output_value_remaining--;
                break;
            }
            if (!t->output_value_remaining) {
                t->output_state = GUAC_OUTPUT_SEPARATOR;
                /* Re-process this separator in the next state. */
                data--;
                len++;
                break;
            }
            if (c <= 0x7f)
                t->output_value_remaining--;
            else if ((c & 0xe0) == 0xc0 && c >= 0xc2)
                t->output_utf8_remaining = 1;
            else if ((c & 0xf0) == 0xe0)
                t->output_utf8_remaining = 2;
            else if ((c & 0xf8) == 0xf0 && c <= 0xf4)
                t->output_utf8_remaining = 3;
            else {
                tunnel_output_invalid(t, "utf8-start", c);
                return;
            }
            break;

        case GUAC_OUTPUT_SEPARATOR:
            if (c == ',') {
                t->output_state = GUAC_OUTPUT_LENGTH;
                t->output_boundary = 0;
            }
            else if (c == ';') {
                t->output_state = GUAC_OUTPUT_LENGTH;
                t->output_element_length = 0;
                t->output_boundary = 1;
            }
            else {
                tunnel_output_invalid(t, "separator", c);
                return;
            }
            break;
        }
    }
}

/**
 * Remove bytes from the tunnel output queue while holding its lock. The
 * caller must request at most the number of unread bytes.
 *
 * @param t The tunnel whose output is being drained.
 * @param dst Buffer receiving the bytes in wire order.
 * @param len Number of bytes to consume.
 */
static void output_read(Tunnel *t, unsigned char *dst, size_t len)
{
    if (!len) return;
    size_t first = t->queue_cap - t->queue_head;
    if (first > len) first = len;
    memcpy(dst, t->queue + t->queue_head, first);
    if (len > first) memcpy(dst + first, t->queue, len - first);
    t->queue_len -= len;
    t->queue_head = t->queue_len ? (t->queue_head + len) % t->queue_cap : 0;
}

/**
 * Append to a locked tunnel's output queue. Existing bytes move only when
 * the buffer grows. Allocation failure leaves the unread data intact.
 *
 * @param t The destination tunnel.
 * @param data Source bytes, outside the queue.
 * @param len Number of bytes to append.
 * @return Zero on success, or -1 on overflow or allocation failure.
 */
static int output_append(Tunnel *t, const unsigned char *data, size_t len)
{
    if (!len) return 0;
    if (len > GUAC_MAX_QUEUE - t->queue_len) return -1;
    size_t needed = t->queue_len + len;
    if (needed > t->queue_cap) {
        size_t cap = t->queue_cap ? t->queue_cap : 65536;
        while (cap < needed)
            cap = cap > GUAC_MAX_QUEUE / 2 ? GUAC_MAX_QUEUE : cap * 2;
        unsigned char *grown = malloc(cap);
        if (!grown) return -1;
        size_t unread = t->queue_len;
        output_read(t, grown, unread);
        free(t->queue);
        t->queue = grown;
        t->queue_len = unread;
        t->queue_cap = cap;
    }
    size_t tail = (t->queue_head + t->queue_len) % t->queue_cap;
    size_t first = t->queue_cap - tail;
    if (first > len) first = len;
    memcpy(t->queue + tail, data, first);
    if (len > first) memcpy(t->queue, data + first, len - first);
    t->queue_len += len;
    return 0;
}

static int tunnel_queue_detached_locked(Tunnel *t,
                                        const unsigned char *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        /* Bound detached-session memory.  Resume at the next instruction. */
        if (t->queue_len >= GUAC_OUTPUT_HIGH_WATERMARK) {
            t->queue_head = t->queue_len = 0;
            t->replay_buffering = 0;
        }

        if (!t->replay_buffering) {
            tunnel_output_consume(t, data + i, 1);
            if (!t->output_invalid && t->output_boundary)
                t->replay_buffering = 1;
            continue;
        }

        if (output_append(t, data + i, 1))
            return -1;
        tunnel_output_consume(t, data + i, 1);
    }
    return 0;
}

static int tunnel_queue(Tunnel *t, const unsigned char *data, size_t len)
{
    if (!len) return 0;

    pthread_mutex_lock(&t->lock);
    /* Detachment can occur while the reader is waiting for browser output.
     * Recheck it after waking so a partial instruction is discarded correctly. */
    while (!t->stop && !t->detached &&
           t->queue_len >= GUAC_OUTPUT_HIGH_WATERMARK)
        pthread_cond_wait(&t->output_cond, &t->lock);
    int failed;
    /* A new browser must never receive the tail of an instruction sent
     * to the previous socket. Resume at the next complete instruction. */
    while (t->skip_partial_output && len) {
        tunnel_output_consume(t, data++, 1);
        len--;
        if (t->output_invalid) {
            pthread_mutex_unlock(&t->lock);
            return -1;
        }
        if (t->output_boundary)
            t->skip_partial_output = 0;
    }
    if (!len) {
        pthread_mutex_unlock(&t->lock);
        return 0;
    }
    if (t->detached)
        failed = t->stop || tunnel_queue_detached_locked(t, data, len);
    else {
        failed = t->stop || output_append(t, data, len);
        if (!failed)
            tunnel_output_consume(t, data, len);
    }
    struct lws *wsi = t->wsi;
    pthread_mutex_unlock(&t->lock);
    if (failed) return -1;
    if (wsi) lws_cancel_service(t->app->context);
    return 0;
}

static int tunnel_queue_pong(Tunnel *t, const unsigned char *data, size_t len)
{
    if (!len || len > sizeof(t->pong)) return -1;
    pthread_mutex_lock(&t->lock);
    int failed = t->stop;
    if (!failed && !t->detached) {
        /* A newer keepalive supersedes an older reply that has not sent yet. */
        memcpy(t->pong, data, len);
        t->pong_len = len;
    }
    struct lws *wsi = t->wsi;
    pthread_mutex_unlock(&t->lock);
    if (failed) return -1;
    if (wsi) lws_cancel_service(t->app->context);
    return 0;
}

static int tunnel_input_queue(Tunnel *t, const unsigned char *data, size_t len)
{
    if (!len) return 0;
    pthread_mutex_lock(&t->lock);
    int failed = t->stop || t->handshake_failed ||
                 append_bytes(&t->input_queue, &t->input_len,
                              &t->input_cap, data, len);
    if (!failed) pthread_cond_signal(&t->input_cond);
    pthread_mutex_unlock(&t->lock);
    return failed ? -1 : 0;
}

static void tunnel_request_stop(Tunnel *t, int handshake_failed)
{
    log_msg("tunnel stopping (%s)", handshake_failed ? "handshake failure" : "transport failure");
    pthread_mutex_lock(&t->lock);
    t->terminate_requested = 1;
    t->stop = 1;
    if (handshake_failed) t->handshake_failed = 1;
    int fd = t->fd;
    struct lws *wsi = t->wsi;
    pthread_cond_broadcast(&t->input_cond);
    pthread_cond_broadcast(&t->output_cond);
    pthread_mutex_unlock(&t->lock);

    if (fd >= 0) shutdown(fd, SHUT_RDWR);
    if (wsi) lws_cancel_service(t->app->context);
}

static void *tunnel_reader(void *arg)
{
    Tunnel *t = arg;
    unsigned char buf[8192];
    for (;;) {
        ssize_t n = recv(t->fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0)
            log_msg("upstream reader ended uuid=%s result=%zd errno=%d",
                    t->uuid, n, n < 0 ? errno : 0);
        if (n <= 0) break;
        if (tunnel_queue(t, buf, (size_t)n)) break;
    }
    pthread_mutex_lock(&t->lock);
    t->upstream_closed = 1;
    t->reader_finished = 1;
    if (t->detached) {
        t->terminate_requested = 1;
        t->stop = 1;
        pthread_cond_broadcast(&t->input_cond);
        pthread_cond_broadcast(&t->output_cond);
    }
    pthread_mutex_unlock(&t->lock);
    /* Only the event loop frees tunnels, after joining their threads. */
    lws_cancel_service(t->app->context);
    return NULL;
}

static void ws_args_free(struct ws_pss *pss)
{
    for (size_t i = 0; i < pss->uri_arg_count; i++) free(pss->uri_args[i]);
    pss->uri_arg_count = 0;
    free(pss->receive_buffer);
    pss->receive_buffer = NULL;
    pss->receive_len = 0;
    pss->receive_cap = 0;
}

static int ws_receive_append(struct ws_pss *pss, const unsigned char *data,
                             size_t len)
{
    return append_bytes(&pss->receive_buffer, &pss->receive_len,
                        &pss->receive_cap, data, len);
}

static int ws_process_message(Tunnel *t, const unsigned char *data, size_t len)
{
    while (len) {
        char *fields[GUAC_MAX_FIELDS] = {0};
        size_t count = 0;
        size_t used = 0;
        int parsed = guac_parse(data, len, fields, &count, &used);
        if (!parsed) return -1;
        if (parsed && count >= 3 && fields[0][0] == '\0' &&
            !strcmp(fields[1], "ping")) {
            const char *args[] = {"ping", fields[2]};
            unsigned char pong[256];
            int n = guac_encode(pong, sizeof(pong), "", 2, args);
            free_fields(fields, count);
            if (n <= 0) return -1;
            if (tunnel_queue_pong(t, pong, (size_t)n)) return -1;
            data += used;
            len -= used;
            continue;
        }
        int disconnect = parsed && count >= 1 && !strcmp(fields[0], "disconnect");
        if (count >= 3 && !strcmp(fields[0], "size")) {
            pthread_mutex_lock(&t->lock);
            copy_value(t->width, sizeof(t->width), fields[1]);
            copy_value(t->height, sizeof(t->height), fields[2]);
            pthread_mutex_unlock(&t->lock);
        }
        free_fields(fields, count);
        if (disconnect) {
            log_msg("websocket requested disconnect uuid=%s", t->uuid);
            tunnel_request_stop(t, 0);
            return 0;
        }
        if (tunnel_input_queue(t, data, used)) return -1;
        data += used;
        len -= used;
    }
    return 0;
}

static int fragment_value(const char *fragment, const char *name, char *out, size_t cap)
{
    if (cap) *out = '\0';
    const char *eq = strchr(fragment, '=');
    if (!eq || (size_t)(eq - fragment) != strlen(name) || strncmp(fragment, name, (size_t)(eq - fragment))) return -1;
    size_t len = strlen(eq + 1);
    if (len + 1 > cap) return -1;
    memcpy(out, eq + 1, len + 1);
    return 0;
}

static int ws_arg(const struct ws_pss *pss, const char *name, char *out, size_t cap)
{
    for (size_t i = 0; i < pss->uri_arg_count; i++)
        if (!fragment_value(pss->uri_args[i], name, out, cap)) return 0;
    if (cap) *out = '\0';
    return -1;
}

/* Caller holds the tunnel lock. A late resume must not beat cleanup. */
static int detached_expired(Tunnel *t)
{
    if (!t->detached || !t->app->cfg.detached_timeout) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec > t->expires_at.tv_sec ||
        (now.tv_sec == t->expires_at.tv_sec && now.tv_nsec >= t->expires_at.tv_nsec);
}

static Tunnel *tunnel_reattach(App *app, const char *uuid, Token *session,
                               struct lws *wsi, int handoff)
{
    Tunnel *found = NULL;
    unsigned char uuid_instruction[256], size_instruction[256];
    static const unsigned char sync_state_instruction[] = "9.syncstate;";
    int uuid_len = 0, size_len = 0;

    pthread_mutex_lock(&app->tunnel_lock);
    for (Tunnel *t = app->tunnels; t; t = t->next) {
        pthread_mutex_lock(&t->lock);
        int visible = !strcmp(t->datasource, "quickconnect")
                    ? t->user_id == session->user_id
                    : tunnel_visible(app, session, t);
        int eligible = t->uuid[0] && !strcmp(t->uuid, uuid) &&
                       (t->detached || (handoff && t->wsi && t->handshake_done)) &&
                       !t->output_invalid && !t->stop && !t->terminate_requested &&
                       !t->upstream_closed && !t->worker_finished &&
                       t->user_id == session->user_id &&
                       !app->cfg.persistence_disabled && !detached_expired(t) &&
                       (!app->cfg.same_login_only || !strcmp(t->owner_token, session->value)) &&
                       visible;
        if (eligible) {
            const char *uuid_args[] = {t->uuid};
            const char *size_args[] = {t->width, t->height, t->dpi};
            uuid_len = guac_encode(uuid_instruction, sizeof(uuid_instruction),
                                   "", 1, uuid_args);
            size_len = guac_encode(size_instruction, sizeof(size_instruction),
                                   "size", 3, size_args);
            if (uuid_len <= 0 || size_len <= 0) {
                pthread_mutex_unlock(&t->lock);
                break;
            }

            /* Only the event loop owns WebSocket callbacks. Remove the old
             * reference before scheduling close, including if CLOSED is
             * delayed until after the new browser disconnects. */
            if (!t->detached) {
                struct ws_pss *old = lws_wsi_user(t->wsi);
                if (!old || old->tunnel != t) {
                    pthread_mutex_unlock(&t->lock);
                    break;
                }
                old->tunnel = NULL;
                lws_set_timeout(t->wsi, PENDING_TIMEOUT_USER_OK, LWS_TO_KILL_ASYNC);
                t->queue_head = t->queue_len = 0;
                t->replay_buffering = t->output_boundary;
                pthread_cond_broadcast(&t->output_cond);
            }
            t->skip_partial_output = !t->replay_buffering;
            t->wsi = wsi;
            copy_value(t->owner_token, sizeof(t->owner_token), session->value);
            t->detached = 0;
            t->websocket_closed = 0;
            t->websocket_callback_finished = 0;
            t->pong_len = 0;
            memcpy(t->reattach_uuid, uuid_instruction, (size_t)uuid_len);
            t->reattach_uuid_len = (size_t)uuid_len;
            /* The framing parser follows the upstream byte stream as bytes
             * enter the queue.  The queued replay bytes are already included
             * in that parser state; resetting here would make the next live
             * bytes look like a fresh instruction after a partial replay. */
            t->replay_buffering = 1;
            found = t;
            pthread_mutex_unlock(&t->lock);
            if (tunnel_input_queue(found, size_instruction, (size_t)size_len) ||
                tunnel_input_queue(found, sync_state_instruction,
                                   sizeof(sync_state_instruction) - 1)) {
                /* The new WebSocket has not acquired this tunnel yet, so
                 * its CLOSED callback cannot release it after rejection. */
                pthread_mutex_lock(&found->lock);
                found->wsi = NULL;
                found->detached = 1;
                found->websocket_closed = 1;
                found->websocket_callback_finished = 1;
                pthread_mutex_unlock(&found->lock);
                tunnel_request_stop(found, 0);
                pthread_mutex_unlock(&app->tunnel_lock);
                lws_cancel_service(app->context);
                return NULL;
            }
            break;
        }
        pthread_mutex_unlock(&t->lock);
    }
    pthread_mutex_unlock(&app->tunnel_lock);

    if (!found) {
        log_msg("reattach rejected uuid=%s", uuid);
        return NULL;
    }

    lws_callback_on_writable(wsi);
    return found;
}

static size_t query_values(const struct ws_pss *pss, const char *name, char **values, size_t max_values)
{
    size_t count = 0;
    for (size_t i = 0; i < pss->uri_arg_count && count < max_values; i++) {
        const char *eq = strchr(pss->uri_args[i], '=');
        if (!eq || (size_t)(eq - pss->uri_args[i]) != strlen(name) || strncmp(pss->uri_args[i], name, (size_t)(eq - pss->uri_args[i]))) continue;
        values[count] = strdup(eq + 1);
        if (values[count]) count++;
    }
    return count;
}

static int tunnel_handshake(Tunnel *t, const struct ws_pss *pss)
{
    char id[64], type[8], token[GUAC_MAX_TOKEN], datasource[GUAC_MAX_DATASOURCE];
    int id_ok = ws_arg(pss, "GUAC_ID", id, sizeof(id));
    int token_ok = ws_arg(pss, "token", token, sizeof(token));
    if (id_ok < 0 || token_ok < 0) return -1;
    if (ws_arg(pss, "GUAC_TYPE", type, sizeof(type)) < 0)
        copy_value(type, sizeof(type), "c");
    if (strcmp(type, "c")) return -1;
    Token session_snapshot;
    if (!token_snapshot(t->app, token, &session_snapshot)) return -1;
    Token *session = &session_snapshot;
    copy_value(t->owner_token, sizeof(t->owner_token), token);
    copy_value(t->username, sizeof(t->username), session->username);
    copy_value(t->datasource, sizeof(t->datasource), session->datasource);
    /* Reserve before connecting, so simultaneous handshakes count too. */
    App *app = t->app;
    pthread_mutex_lock(&app->tunnel_lock);
    int session_count = 0;
    if (app->cfg.session_limit) {
        for (Tunnel *other = app->tunnels; other; other = other->next)
            if (other->reserved && other->user_id == session->user_id) session_count++;
        if (session_count >= app->cfg.session_limit) {
            pthread_mutex_unlock(&app->tunnel_lock);
            return -1;
        }
    }
    t->user_id = session->user_id;
    t->reserved = 1;
    pthread_mutex_unlock(&app->tunnel_lock);
    if (ws_arg(pss, "GUAC_DATA_SOURCE", datasource, sizeof(datasource)) < 0)
        copy_value(datasource, sizeof(datasource), session->datasource);
    copy_value(t->datasource, sizeof(t->datasource), datasource);

    QuickConnection *quick = NULL;
    char protocol[GUAC_MAX_PROTOCOL] = "";
    if (!strcmp(datasource, "quickconnect")) {
        quick = quick_find(t->app, id, token);
        if (!quick) return -1;
        copy_value(protocol, sizeof(protocol), quick->protocol);
    } else {
        if (strcmp(datasource, session->datasource) || !can_read_connection(t->app, session->user_id, id)) return -1;
        const char *p[] = {id};
        DbResult *r = db_query(t->app, "SELECT protocol,connection_name FROM guacamole_connection WHERE connection_id=$1", 1, p);
        if (!r || db_rows(r) != 1) { if (r) db_result_free(r); return -1; }
        copy_value(protocol, sizeof(protocol), db_value(r, 0, 0));
        copy_value(t->connection_id, sizeof(t->connection_id), id);
        char connection_name[GUAC_MAX_FIELD]; copy_value(connection_name, sizeof(connection_name), db_value(r, 0, 1));
        db_result_free(r);
        char user_id[32]; snprintf(user_id, sizeof(user_id), "%d", t->user_id);
        const char *history_params[] = {user_id, t->username, t->connection_id, connection_name};
        r = db_query(t->app,
            "INSERT INTO guacamole_connection_history (user_id,username,connection_id,connection_name,start_date) "
            "VALUES ($1,$2,$3,$4,CURRENT_TIMESTAMP) RETURNING history_id", 4, history_params);
        if (r && db_rows(r) == 1) copy_value(t->history_id, sizeof(t->history_id), db_value(r, 0, 0));
        if (r) db_result_free(r);
    }
    char requested_protocol[GUAC_MAX_PROTOCOL];
    if (ws_arg(pss, "GUAC_PROTOCOL", requested_protocol, sizeof(requested_protocol)) >= 0 &&
        strcmp(requested_protocol, protocol)) return -1;
    copy_value(t->protocol, sizeof(t->protocol), protocol);
    int fd = connect_tcp(t->app->cfg.guacd_host, t->app->cfg.guacd_port);
    if (fd < 0) return -1;
    pthread_mutex_lock(&t->lock);
    int stopped = t->stop;
    if (!stopped) t->fd = fd;
    pthread_mutex_unlock(&t->lock);
    if (stopped) { shutdown(fd, SHUT_RDWR); close(fd); return -1; }
    const char *select_args[] = {protocol}; if (send_instruction_fd(t->fd, "select", 1, select_args)) return -1;
    unsigned char *raw = NULL; size_t raw_len = 0; if (read_instruction_fd(t->fd, &raw, &raw_len)) return -1;
    char *fields[GUAC_MAX_FIELDS] = {0}; size_t count = 0, used = 0;
    if (!guac_parse(raw, raw_len, fields, &count, &used) || count < 1 || strcmp(fields[0], "args")) { free(raw); free_fields(fields, count); return -1; }
    const char *vals[GUAC_MAX_FIELDS]; char **owned = calloc(count, sizeof(char *)); if (!owned) { free(raw); free_fields(fields, count); return -1; }
    for (size_t i = 1; i < count; i++) {
        if (i == 1 && !strncmp(fields[i], "VERSION_", 8)) vals[i - 1] = "VERSION_1_5_0";
        else if (quick) vals[i - 1] = quick_parameter(quick, fields[i]);
        else {
            const char *params[] = {id, fields[i]}; DbResult *r = db_query(t->app, "SELECT parameter_value FROM guacamole_connection_parameter WHERE connection_id=$1 AND parameter_name=$2", 2, params);
            owned[i - 1] = strdup(r && db_rows(r) ? db_value(r, 0, 0) : ""); if (r) db_result_free(r); vals[i - 1] = owned[i - 1] ? owned[i - 1] : "";
        }
    }
    char width[32], height[32], dpi[32];
    if (ws_arg(pss, "GUAC_WIDTH", width, sizeof(width)) < 0 || !width[0]) strcpy(width, "1024");
    if (ws_arg(pss, "GUAC_HEIGHT", height, sizeof(height)) < 0 || !height[0]) strcpy(height, "768");
    if (ws_arg(pss, "GUAC_DPI", dpi, sizeof(dpi)) < 0 || !dpi[0]) strcpy(dpi, "96");
    pthread_mutex_lock(&t->lock);
    copy_value(t->width, sizeof(t->width), width);
    copy_value(t->height, sizeof(t->height), height);
    copy_value(t->dpi, sizeof(t->dpi), dpi);
    pthread_mutex_unlock(&t->lock);
    char *audio[32] = {0}, *video[32] = {0}, *image[64] = {0};
    size_t audio_count = query_values(pss, "GUAC_AUDIO", audio, 32);
    size_t video_count = query_values(pss, "GUAC_VIDEO", video, 32);
    size_t image_count = query_values(pss, "GUAC_IMAGE", image, 64);
    const char *size_args[] = {width, height, dpi}; int failed = send_instruction_fd(t->fd, "size", 3, size_args);
    if (!failed) failed = send_instruction_fd(t->fd, "audio", audio_count, (const char *const *)audio);
    if (!failed) failed = send_instruction_fd(t->fd, "video", video_count, (const char *const *)video);
    if (!failed) failed = send_instruction_fd(t->fd, "image", image_count, (const char *const *)image);
    char tz[128]; if (!failed && ws_arg(pss, "GUAC_TIMEZONE", tz, sizeof(tz)) >= 0) { const char *a[] = {tz}; failed = send_instruction_fd(t->fd, "timezone", 1, a); }
    if (!failed) failed = send_instruction_fd(t->fd, "connect", count - 1, vals);
    for (size_t i = 0; i < audio_count; i++)
        free(audio[i]);
    for (size_t i = 0; i < video_count; i++)
        free(video[i]);
    for (size_t i = 0; i < image_count; i++)
        free(image[i]);
    for (size_t i = 0; i < count; i++)
        free(fields[i]);
    for (size_t i = 0; i < count; i++)
        free(owned[i]);
    free(owned);
    free(raw);
    if (failed)
        return -1;
    if (read_instruction_fd(t->fd, &raw, &raw_len))
        return -1;
    count = 0;
    used = 0;
    if (!guac_parse(raw, raw_len, fields, &count, &used) || count < 2 || strcmp(fields[0], "ready")) { free(raw); free_fields(fields, count); return -1; }
    size_t remaining = raw_len - used;
    if (random_hex(t->uuid, sizeof(t->uuid), 16)) {
        free_fields(fields, count);
        free(raw);
        return -1;
    }
    const char *uuid_args[] = {t->uuid}; unsigned char uuid_instruction[256]; int uuid_len = guac_encode(uuid_instruction, sizeof(uuid_instruction), "", 1, uuid_args);
    if (uuid_len < 0 || tunnel_queue(t, uuid_instruction, (size_t)uuid_len) ||
        (remaining && tunnel_queue(t, raw + used, remaining))) { free_fields(fields, count); free(raw); return -1; }
    free_fields(fields, count); free(raw);
    return 0;
}

static void *tunnel_worker(void *arg)
{
    struct tunnel_worker_args *job = arg;
    Tunnel *t = job->tunnel;
    int failed = tunnel_handshake(t, &job->pss);
    ws_args_free(&job->pss);
    free(job);

    int reader_ok = 0;
    int stopped = 0;
    if (!failed) {
        pthread_mutex_lock(&t->lock);
        stopped = t->stop;
        if (!stopped) {
            t->handshake_done = 1;
            int reader_error = pthread_create(&t->reader, NULL, tunnel_reader, t);
            if (!reader_error) {
                t->reader_started = 1;
                reader_ok = 1;
            } else {
                t->reader_finished = 1;
            }
        }
        pthread_cond_broadcast(&t->input_cond);
        pthread_mutex_unlock(&t->lock);
    }

    if (failed || (!reader_ok && !stopped))
        tunnel_request_stop(t, 1);
    else if (reader_ok) {
        pthread_mutex_lock(&t->lock);
        struct lws *wsi = t->wsi;
        pthread_mutex_unlock(&t->lock);
        if (wsi) lws_cancel_service(t->app->context);
    }

    if (!failed && reader_ok && !stopped) {
        for (;;) {
            int send_heartbeat = 0;

            pthread_mutex_lock(&t->lock);
            while (!t->stop && !t->input_len) {
                /*
                 * guacd requires a client instruction at least once every
                 * 15 seconds. A sleeping browser or broken network may stop
                 * sending before its WebSocket closes. Keep the upstream
                 * user alive independently of browser transport state.
                 */
                struct timespec deadline;
                clock_gettime(CLOCK_MONOTONIC, &deadline);
                deadline.tv_sec += GUAC_HEARTBEAT_SECONDS;
                if (t->detached && t->app->cfg.detached_timeout &&
                        (t->expires_at.tv_sec < deadline.tv_sec ||
                         (t->expires_at.tv_sec == deadline.tv_sec &&
                          t->expires_at.tv_nsec < deadline.tv_nsec)))
                    deadline = t->expires_at;

                int wait_result = pthread_cond_clockwait(
                        &t->input_cond, &t->lock, CLOCK_MONOTONIC, &deadline);
                if (detached_expired(t)) {
                    t->terminate_requested = 1;
                    pthread_mutex_unlock(&t->lock);
                    tunnel_request_stop(t, 0);
                    pthread_mutex_lock(&t->lock);
                    break;
                }
                if (wait_result == ETIMEDOUT && !t->stop &&
                        !t->input_len) {
                    send_heartbeat = 1;
                    break;
                }
            }
            if (t->stop) {
                pthread_mutex_unlock(&t->lock);
                break;
            }

            if (send_heartbeat) {
                int fd = t->fd;
                pthread_mutex_unlock(&t->lock);

                /* A zero timestamp is valid and cannot be in guacd's future. */
                static const unsigned char heartbeat[] = "4.sync,1.0;";
                if (fd < 0 || send_full(fd, heartbeat, sizeof(heartbeat) - 1)) {
                    tunnel_request_stop(t, 0);
                    break;
                }
                continue;
            }

            unsigned char *data = t->input_queue;
            size_t len = t->input_len;
            int fd = t->fd;
            t->input_queue = NULL;
            t->input_len = 0;
            t->input_cap = 0;
            pthread_mutex_unlock(&t->lock);

            if (fd < 0 || send_full(fd, data, len)) {
                free(data);
                tunnel_request_stop(t, 0);
                break;
            }
            free(data);
        }
    }

    tunnel_finish_history(t);
    pthread_mutex_lock(&t->app->tunnel_lock);
    t->reserved = 0;
    pthread_mutex_unlock(&t->app->tunnel_lock);
    pthread_mutex_lock(&t->lock);
    t->worker_finished = 1;
    pthread_mutex_unlock(&t->lock);
    lws_cancel_service(t->app->context);
    return NULL;
}

static void tunnel_add(App *app, Tunnel *t)
{ pthread_mutex_lock(&app->tunnel_lock); t->next = app->tunnels; app->tunnels = t; pthread_mutex_unlock(&app->tunnel_lock); }

static void tunnel_remove(App *app, Tunnel *t)
{
    pthread_mutex_lock(&app->tunnel_lock); Tunnel **pp = &app->tunnels;
    while (*pp) { if (*pp == t) { *pp = t->next; break; } pp = &(*pp)->next; } pthread_mutex_unlock(&app->tunnel_lock);
}

static void tunnel_finish_history(Tunnel *t)
{
    char history_id[sizeof(t->history_id)];
    pthread_mutex_lock(&t->lock);
    if (!t->history_id[0] || t->history_finished) {
        pthread_mutex_unlock(&t->lock);
        return;
    }
    t->history_finished = 1;
    copy_value(history_id, sizeof(history_id), t->history_id);
    pthread_mutex_unlock(&t->lock);

    const char *params[] = {history_id};
    DbResult *r = db_query(t->app,
        "UPDATE guacamole_connection_history SET end_date=COALESCE(end_date,CURRENT_TIMESTAMP) WHERE history_id=$1",
        1, params);
    if (r) db_result_free(r);
}

static int tunnel_mark_destroy(Tunnel *t, int *fd)
{
    pthread_mutex_lock(&t->lock);
    int ready = t->terminate_requested && t->websocket_closed &&
                t->websocket_callback_finished && t->worker_finished &&
                (!t->reader_started || t->reader_finished) &&
                !t->websocket_callback_active && !t->destroying;
    if (!ready) {
        pthread_mutex_unlock(&t->lock);
        return 0;
    }
    t->destroying = 1;
    *fd = t->fd;
    t->fd = -1;
    pthread_mutex_unlock(&t->lock);
    return 1;
}

static void tunnel_destroy(Tunnel *t, int fd)
{
    /* Finished flags publish eligibility, not the end of thread execution.
     * Joining prevents freeing t while a finishing thread still uses it. */
    if (t->worker_started) pthread_join(t->worker, NULL);
    if (t->reader_started) pthread_join(t->reader, NULL);
    if (fd >= 0) close(fd);
    tunnel_remove(t->app, t);
    pthread_cond_destroy(&t->input_cond);
    pthread_cond_destroy(&t->output_cond);
    pthread_mutex_destroy(&t->lock);
    free(t->queue);
    free(t->input_queue);
    free(t);
}

static void tunnel_maybe_destroy(Tunnel *t)
{
    int fd;
    if (tunnel_mark_destroy(t, &fd)) tunnel_destroy(t, fd);
}

/* Called only by the event loop. Workers never remove registry entries. */
static void tunnel_reap(App *app)
{
    Tunnel *t = app->tunnels;
    while (t) {
        Tunnel *next = t->next;
        tunnel_maybe_destroy(t);
        t = next;
    }
}

static void tunnel_close(Tunnel *t)
{
    if (!t) return;
    pthread_mutex_lock(&t->lock);
    log_msg("tunnel close requested uuid=%s detached=%d stop=%d terminate=%d upstream_closed=%d worker_finished=%d",
            t->uuid, t->detached, t->stop, t->terminate_requested,
            t->upstream_closed, t->worker_finished);
    if (t->websocket_closed && !t->detached) {
        pthread_mutex_unlock(&t->lock);
        return;
    }
    t->websocket_callback_active = 1;
    t->terminate_requested = 1;
    t->websocket_closed = 1;
    if (t->detached) t->websocket_callback_finished = 1;
    t->stop = 1;
    t->wsi = NULL;
    int fd = t->fd;
    pthread_cond_broadcast(&t->input_cond);
    pthread_cond_broadcast(&t->output_cond);
    pthread_mutex_unlock(&t->lock);
    if (fd >= 0) shutdown(fd, SHUT_RDWR);

    pthread_mutex_lock(&t->lock);
    t->websocket_callback_active = 0;
    pthread_mutex_unlock(&t->lock);
}

static void tunnel_detach(Tunnel *t)
{
    if (!t) return;
    int terminate = 0;
    pthread_mutex_lock(&t->lock);
    if (t->app->cfg.persistence_disabled || t->terminate_requested || t->stop || !t->handshake_done || !t->uuid[0])
        terminate = 1;
    else {
        t->wsi = NULL;
        t->websocket_closed = 1;
        t->detached = 1;
        clock_gettime(CLOCK_MONOTONIC, &t->expires_at);
        t->expires_at.tv_sec += t->app->cfg.detached_timeout;
        t->input_len = 0;
        t->pong_len = 0;
        t->queue_head = t->queue_len = 0;
        t->skip_partial_output = 0;
        t->replay_buffering = !t->output_invalid && t->output_boundary;
        pthread_cond_broadcast(&t->input_cond);
        pthread_cond_broadcast(&t->output_cond);
    }
    if (!terminate)
        log_msg("tunnel detached uuid=%s replay=%d boundary=%d invalid=%d queue=%zu",
                t->uuid, t->replay_buffering, t->output_boundary,
                t->output_invalid, t->queue_len);
    pthread_mutex_unlock(&t->lock);
    if (terminate) tunnel_close(t);
}

static int ws_callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    struct ws_pss *pss = user; App *app = lws_context_user(lws_get_context(wsi));
    switch (reason) {
    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        pthread_mutex_lock(&app->tunnel_lock);
        for (Tunnel *t = app->tunnels; t; t = t->next) {
            pthread_mutex_lock(&t->lock);
            struct lws *target = t->wsi;
            int notify = target && (t->queue_len || t->reattach_uuid_len ||
                                    (t->pong_len && t->output_boundary) ||
                                    t->stop || t->upstream_closed);
            pthread_mutex_unlock(&t->lock);
            if (notify) lws_callback_on_writable(target);
        }
        pthread_mutex_unlock(&app->tunnel_lock);
        tunnel_reap(app);
        return 0;
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION:
        {
            for (size_t i = 0; i < GUAC_MAX_FIELDS; i++) {
                char fragment[GUAC_MAX_FIELD];
                int fragment_len = lws_hdr_copy_fragment(wsi, fragment, sizeof(fragment), WSI_TOKEN_HTTP_URI_ARGS, (int)i);
                if (fragment_len < 0) break;
                if (fragment_len >= (int)sizeof(fragment)) { ws_args_free(pss); return -1; }
                pss->uri_args[pss->uri_arg_count] = strdup(fragment);
                if (!pss->uri_args[pss->uri_arg_count]) { ws_args_free(pss); return -1; }
                pss->uri_arg_count++;
            }
        }
        return 0;
    case LWS_CALLBACK_ESTABLISHED: {
        char type[8], id[64], token[GUAC_MAX_TOKEN];
        if (ws_arg(pss, "GUAC_TYPE", type, sizeof(type)) >= 0 &&
            !strcmp(type, "a")) {
            if (ws_arg(pss, "GUAC_ID", id, sizeof(id)) < 0 ||
                ws_arg(pss, "token", token, sizeof(token)) < 0)
                return -1;
            Token session_snapshot;
            Token *session = token_snapshot(app, token, &session_snapshot)
                ? &session_snapshot : NULL;
            char request[8];
            int handoff = ws_arg(pss, "GUAC_HANDOFF", request, sizeof(request)) >= 0
                       && !strcmp(request, "1");
            Tunnel *existing = session ? tunnel_reattach(app, id, session, wsi, handoff) : NULL;
            if (!existing) return -1;
            pss->tunnel = existing;
            return 0;
        }
        Tunnel *t = calloc(1, sizeof(*t));
        if (!t) return -1;
        t->app = app;
        t->wsi = wsi;
        t->fd = -1;
        t->output_boundary = 1;
        t->start_date = time(NULL);
        pthread_mutex_init(&t->lock, NULL);
        pthread_cond_init(&t->input_cond, NULL);
        pthread_cond_init(&t->output_cond, NULL);
        pss->tunnel = t;
        tunnel_add(app, t);

        struct tunnel_worker_args *job = calloc(1, sizeof(*job));
        if (!job) {
            pthread_mutex_lock(&t->lock);
            t->worker_finished = 1;
            t->handshake_failed = 1;
            pthread_mutex_unlock(&t->lock);
            return -1;
        }
        job->tunnel = t;
        job->pss.uri_arg_count = pss->uri_arg_count;
        for (size_t i = 0; i < pss->uri_arg_count; i++) {
            job->pss.uri_args[i] = pss->uri_args[i];
            pss->uri_args[i] = NULL;
        }
        pss->uri_arg_count = 0;

        pthread_mutex_lock(&t->lock);
        int worker_error = pthread_create(&t->worker, NULL, tunnel_worker, job);
        if (!worker_error) {
            t->worker_started = 1;
        }
        pthread_mutex_unlock(&t->lock);
        if (worker_error) {
            ws_args_free(&job->pss);
            free(job);
            pthread_mutex_lock(&t->lock);
            t->worker_finished = 1;
            t->handshake_failed = 1;
            pthread_mutex_unlock(&t->lock);
            return -1;
        }
        return 0;
    }
    case LWS_CALLBACK_RECEIVE:
        if (!pss->tunnel || (!in && len)) return 0;
        pthread_mutex_lock(&pss->tunnel->lock);
        int stale_receive = pss->tunnel->wsi != wsi;
        pthread_mutex_unlock(&pss->tunnel->lock);
        if (stale_receive) {
            log_msg("stale websocket receive ignored uuid=%s",
                    pss->tunnel->uuid);
            return -1;
        }
        if (ws_receive_append(pss, in, len)) {
            log_msg("websocket receive buffer exhausted");
            return -1;
        }
        if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi)) return 0;
        int rc = ws_process_message(pss->tunnel, pss->receive_buffer,
                                    pss->receive_len);
        pss->receive_len = 0;
        if (rc) log_msg("websocket message rejected uuid=%s length=%zu",
                        pss->tunnel->uuid, len);
        return rc ? -1 : 0;
    case LWS_CALLBACK_SERVER_WRITEABLE: {
        Tunnel *t = pss->tunnel;
        if (!t) return -1;
        unsigned char data[LWS_PRE + GUAC_WS_CHUNK];
        size_t n = 0;
        int pong = 0;
        int closed = 0;
        pthread_mutex_lock(&t->lock);
        if (t->wsi != wsi) {
            log_msg("stale websocket writable ignored uuid=%s",
                    t->uuid);
            pthread_mutex_unlock(&t->lock);
            return -1;
        }
        if (t->stop) {
            log_msg("websocket writable stopped uuid=%s", t->uuid);
            pthread_mutex_unlock(&t->lock);
            return -1;
        }
        if (!t->handshake_done) {
            pthread_mutex_unlock(&t->lock);
            return 0;
        }

        if (t->reattach_uuid_len) {
            n = t->reattach_uuid_len;
            memcpy(data + LWS_PRE, t->reattach_uuid, n);
            t->reattach_uuid_len = 0;
            pong = 1;
        }
        /* output_boundary describes the end of the bytes currently queued,
         * not necessarily the bytes already received by the browser.  A
         * pong inserted while queue data remains can land in the middle of
         * a large blob instruction.  Only emit it after the queue has been
         * completely drained. */
        else if (t->pong_len && t->output_boundary && !t->queue_len) {
            n = t->pong_len;
            memcpy(data + LWS_PRE, t->pong, n);
            t->pong_len = 0;
            pong = 1;
        }
        else {
            n = t->queue_len < GUAC_WS_CHUNK ? t->queue_len : GUAC_WS_CHUNK;
        }

        if (n && !pong) {
            output_read(t, data + LWS_PRE, n);
            pthread_cond_broadcast(&t->output_cond);
        }
        closed = t->upstream_closed && !t->queue_len && !t->reattach_uuid_len &&
                 (!t->pong_len || t->output_boundary);
        pthread_mutex_unlock(&t->lock);
        if (n) {
            int written = lws_write(wsi, data + LWS_PRE, n, LWS_WRITE_TEXT);
            if (written < 0 || (size_t)written < n) {
                log_msg("websocket write incomplete uuid=%s requested=%zu written=%d",
                        t->uuid, n, written);
                return -1;
            }
        }
        pthread_mutex_lock(&t->lock);
        int again = t->queue_len != 0 || t->reattach_uuid_len ||
                    (t->pong_len && t->output_boundary);
        pthread_mutex_unlock(&t->lock);
        if (again) lws_callback_on_writable(wsi);
        if (closed) {
            log_msg("websocket writable upstream closed uuid=%s", t->uuid);
            return -1;
        }
        return 0;
    }
    case LWS_CALLBACK_WS_PEER_INITIATED_CLOSE: {
        unsigned int code = 0;
        if (in && len >= 2) {
            const unsigned char *close_data = in;
            code = ((unsigned int)close_data[0] << 8) | close_data[1];
        }
        log_msg("websocket peer close code=%u payload=%zu", code, len);
        return 0;
    }
    case LWS_CALLBACK_CLOSED:
        if (pss->tunnel) {
            Tunnel *t = pss->tunnel;
            pss->tunnel = NULL;
            pthread_mutex_lock(&t->lock);

            /* A reattach can replace t->wsi before libwebsockets delivers
             * CLOSED for the previous socket.  That stale callback must not
             * detach or terminate the newly attached WebSocket. */
            if (t->wsi && t->wsi != wsi) {
                log_msg("stale websocket closed (uuid=%s current=%p closed=%p)",
                        t->uuid[0] ? t->uuid : "pending",
                        (void *)t->wsi, (void *)wsi);
                pthread_mutex_unlock(&t->lock);
                ws_args_free(pss);
                return 0;
            }

            log_msg("websocket closed (uuid=%s)", t->uuid[0] ? t->uuid : "pending");
            t->websocket_callback_finished = 1;
            int terminate = t->terminate_requested || t->upstream_closed ||
                            t->worker_finished || !t->handshake_done || !t->uuid[0];
            log_msg("websocket close state uuid=%s stop=%d terminate=%d upstream_closed=%d worker_finished=%d detached=%d queue=%zu",
                    t->uuid, t->stop, t->terminate_requested,
                    t->upstream_closed, t->worker_finished, t->detached,
                    t->queue_len);
            pthread_mutex_unlock(&t->lock);
            if (terminate) tunnel_close(t);
            else tunnel_detach(t);
            tunnel_maybe_destroy(t);
        }
        ws_args_free(pss);
        return 0;
    default: return 0;
    }
}

static void tunnel_stop_all(App *app)
{
    pthread_mutex_lock(&app->tunnel_lock);
    for (Tunnel *t = app->tunnels; t; t = t->next) {
        pthread_mutex_lock(&t->lock);
        t->terminate_requested = 1;
        t->stop = 1;
        int fd = t->fd;
        pthread_cond_broadcast(&t->input_cond);
        pthread_cond_broadcast(&t->output_cond);
        pthread_mutex_unlock(&t->lock);
        if (fd >= 0) shutdown(fd, SHUT_RDWR);
    }
    pthread_mutex_unlock(&app->tunnel_lock);
}

static void tunnel_wait_all(App *app)
{
    /* Keep the context and WebSocket-owned tunnel pointers valid until all
     * workers have stopped using them. CLOSED callbacks run afterward. */
    tunnel_stop_all(app);
    for (Tunnel *t = app->tunnels; t; t = t->next) {
        if (t->worker_started) {
            pthread_join(t->worker, NULL);
            t->worker_started = 0;
        }
        if (t->reader_started) {
            pthread_join(t->reader, NULL);
            t->reader_started = 0;
        }
    }
}

static void signal_handler(int sig) { (void)sig; if (signal_app) signal_app->stop = 1; }

static int run_server(App *app)
{
    static const struct lws_protocols protocols[] = {
        {"http", http_callback, sizeof(struct http_pss), 0, 0, NULL, 0},
        {"guacamole", ws_callback, sizeof(struct ws_pss), 64 * 1024, 0, NULL, 0},
        {NULL, NULL, 0, 0, 0, NULL, 0}
    };
    struct lws_context_creation_info info; memset(&info, 0, sizeof(info)); info.port = app->cfg.bind_port; info.iface = app->cfg.bind_host; info.protocols = protocols; info.user = app; info.options = LWS_SERVER_OPTION_SKIP_SERVER_CANONICAL_NAME; info.server_string = "guac-lite";
    if (app->cfg.tls_cert[0]) {
#ifdef LWS_WITH_TLS
        info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
        info.ssl_cert_filepath = app->cfg.tls_cert;
        info.ssl_private_key_filepath = app->cfg.tls_key;
#else
        log_msg("Configured TLS requires libwebsockets with TLS support");
        return -1;
#endif
    }
    app->context = lws_create_context(&info); if (!app->context) { log_msg("unable to create libwebsockets context"); return -1; }
    log_msg("guac-lite listening on %s:%d", app->cfg.bind_host, app->cfg.bind_port);
    while (!app->stop) lws_service(app->context, 1000);
    tunnel_wait_all(app);
    lws_context_destroy(app->context);
    app->context = NULL;
    tunnel_reap(app);
    return 0;
}

static void usage(const char *argv0) { fprintf(stderr, "usage: %s [-c properties] [-w web-root] [-p port] [-b bind-host]\n", argv0); }

int main(int argc, char **argv)
{
    App app; memset(&app, 0, sizeof(app)); config_defaults(&app.cfg); int opt;
    const char *web_override = NULL, *port_override = NULL, *bind_override = NULL;
    while ((opt = getopt(argc, argv, "c:w:p:b:h")) != -1) { switch (opt) { case 'c': copy_value(app.cfg.properties, sizeof(app.cfg.properties), optarg); break; case 'w': web_override = optarg; break; case 'p': port_override = optarg; break; case 'b': bind_override = optarg; break; case 'h': usage(argv[0]); return 0; default: usage(argv[0]); return 2; } }
    if (config_load(&app.cfg))
        return 1;
    if (web_override) copy_value(app.cfg.web_root, sizeof(app.cfg.web_root), web_override);
    if (bind_override) copy_value(app.cfg.bind_host, sizeof(app.cfg.bind_host), bind_override);
    if (port_override) app.cfg.bind_port = atoi(port_override);
    if (app.cfg.bind_port < 1 || app.cfg.bind_port > 65535) {
        log_msg("invalid bind-port"); return 1;
    }
    pthread_mutex_init(&app.db_lock, NULL);
    pthread_mutex_init(&app.token_lock, NULL);
    pthread_mutex_init(&app.tunnel_lock, NULL);
    pthread_mutex_init(&app.quick_lock, NULL);
    if (db_connect(&app))
        return 1;
    signal_app = &app;
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
    int rc = run_server(&app);
    app.stop = 1;
    pthread_mutex_lock(&app.token_lock); while (app.tokens) { Token *t = app.tokens; app.tokens = t->next; free(t); } pthread_mutex_unlock(&app.token_lock);
    pthread_mutex_lock(&app.quick_lock); while (app.quick_connections) { QuickConnection *q = app.quick_connections; app.quick_connections = q->next; quick_release(q); } pthread_mutex_unlock(&app.quick_lock);
    db_close(app.db); pthread_mutex_destroy(&app.quick_lock); pthread_mutex_destroy(&app.tunnel_lock); pthread_mutex_destroy(&app.token_lock); pthread_mutex_destroy(&app.db_lock); return rc ? 1 : 0;
}
