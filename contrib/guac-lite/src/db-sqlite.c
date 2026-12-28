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

#define _POSIX_C_SOURCE 200809L
#include "db.h"

#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Db {
    sqlite3 *connection;
};

struct DbResult {
    int rows;
    int columns;
    char **values;
    unsigned char *nulls;
    char affected[32];
};

static void set_error(char *error, size_t error_size, const char *message) {
    if (error && error_size)
        snprintf(error, error_size, "%s", message ? message : "SQLite error");
}

static int configure(Db *db, char *error, size_t error_size) {
    static const char pragmas[] =
        "PRAGMA foreign_keys=ON;"
        "PRAGMA journal_mode=WAL;"
        "PRAGMA synchronous=NORMAL;"
        "PRAGMA busy_timeout=5000;";
    char *detail = NULL;
    int rc = sqlite3_exec(db->connection, pragmas, NULL, NULL, &detail);
    if (rc != SQLITE_OK) {
        set_error(error, error_size, detail ? detail : sqlite3_errmsg(db->connection));
        sqlite3_free(detail);
        return -1;
    }
    return 0;
}

Db *db_open(const DbConfig *config, char *error, size_t error_size) {
    if (!config || !config->backend || strcmp(config->backend, "sqlite")) {
        set_error(error, error_size,
                  "this binary supports only database-backend: sqlite");
        return NULL;
    }
    if (!config->sqlite_path || !config->sqlite_path[0]) {
        set_error(error, error_size, "sqlite-path is required");
        return NULL;
    }

    Db *db = calloc(1, sizeof(*db));
    if (!db) {
        set_error(error, error_size, "out of memory");
        return NULL;
    }

    int rc = sqlite3_open_v2(config->sqlite_path, &db->connection,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX,
                             NULL);
    if (rc != SQLITE_OK) {
        set_error(error, error_size,
                  db->connection ? sqlite3_errmsg(db->connection)
                                 : "unable to allocate SQLite connection");
        db_close(db);
        return NULL;
    }
    if (configure(db, error, error_size)) {
        db_close(db);
        return NULL;
    }

    sqlite3_stmt *statement = NULL;
    rc = sqlite3_prepare_v2(db->connection,
            "SELECT version FROM guac_lite_schema",
            -1, &statement, NULL);
    if (rc != SQLITE_OK || sqlite3_step(statement) != SQLITE_ROW
            || sqlite3_column_int(statement, 0) != 1
            || sqlite3_step(statement) != SQLITE_DONE) {
        set_error(error, error_size,
                  rc != SQLITE_OK ? sqlite3_errmsg(db->connection)
                                  : "unsupported or missing SQLite schema version");
        sqlite3_finalize(statement);
        db_close(db);
        return NULL;
    }
    sqlite3_finalize(statement);
    return db;
}

void db_close(Db *db) {
    if (!db)
        return;
    if (db->connection)
        sqlite3_close(db->connection);
    free(db);
}

static int append_row(DbResult *result, sqlite3_stmt *statement,
                      char *error, size_t error_size) {
    int columns = sqlite3_column_count(statement);
    size_t old_cells = (size_t) result->rows * (size_t) columns;
    size_t new_cells = old_cells + (size_t) columns;
    char **values = realloc(result->values, new_cells * sizeof(*values));
    if (!values) {
        set_error(error, error_size, "out of memory");
        return -1;
    }
    result->values = values;
    unsigned char *nulls = realloc(result->nulls, new_cells * sizeof(*nulls));
    if (!nulls) {
        set_error(error, error_size, "out of memory");
        return -1;
    }
    result->nulls = nulls;

    /* Include the partial row in cleanup if copying a cell fails. */
    for (int column = 0; column < columns; column++)
        result->values[old_cells + (size_t)column] = NULL;
    result->rows++;

    for (int column = 0; column < columns; column++) {
        size_t cell = old_cells + (size_t) column;
        result->values[cell] = NULL;
        result->nulls[cell] = sqlite3_column_type(statement, column) == SQLITE_NULL;
        if (!result->nulls[cell]) {
            const unsigned char *value = sqlite3_column_text(statement, column);
            result->values[cell] = strdup(value ? (const char *) value : "");
            if (!result->values[cell]) {
                set_error(error, error_size, "out of memory");
                return -1;
            }
        }
    }
    return 0;
}

DbResult *db_execute(Db *db, const char *sql, int parameter_count,
                     const char *const *parameters,
                     char *error, size_t error_size) {
    sqlite3_stmt *statement = NULL;
    int rc = sqlite3_prepare_v2(db->connection, sql, -1, &statement, NULL);
    if (rc != SQLITE_OK) {
        set_error(error, error_size, sqlite3_errmsg(db->connection));
        return NULL;
    }
    int slots = sqlite3_bind_parameter_count(statement);
    for (int slot = 1; slot <= slots; slot++) {
        const char *name = sqlite3_bind_parameter_name(statement, slot);
        char *end = NULL;
        long parameter = name && name[0] == '$' ? strtol(name + 1, &end, 10) : 0;
        if (!name || !end || *end || parameter < 1 || parameter > parameter_count) {
            snprintf(error, error_size, "invalid or missing SQL parameter name: %s",
                     name ? name : "(anonymous)");
            sqlite3_finalize(statement);
            return NULL;
        }
        const char *value = parameters ? parameters[parameter - 1] : NULL;
        rc = value
            ? sqlite3_bind_text(statement, slot, value, -1, SQLITE_TRANSIENT)
            : sqlite3_bind_null(statement, slot);
        if (rc != SQLITE_OK) {
            set_error(error, error_size, sqlite3_errmsg(db->connection));
            sqlite3_finalize(statement);
            return NULL;
        }
    }

    DbResult *result = calloc(1, sizeof(*result));
    if (!result) {
        set_error(error, error_size, "out of memory");
        sqlite3_finalize(statement);
        return NULL;
    }
    result->columns = sqlite3_column_count(statement);
    while ((rc = sqlite3_step(statement)) == SQLITE_ROW) {
        if (append_row(result, statement, error, error_size)) {
            sqlite3_finalize(statement);
            db_result_free(result);
            return NULL;
        }
    }
    if (rc != SQLITE_DONE) {
        set_error(error, error_size, sqlite3_errmsg(db->connection));
        sqlite3_finalize(statement);
        db_result_free(result);
        return NULL;
    }
    snprintf(result->affected, sizeof(result->affected), "%d",
             sqlite3_changes(db->connection));
    sqlite3_finalize(statement);
    return result;
}

void db_result_free(DbResult *result) {
    if (!result)
        return;
    size_t cells = (size_t) result->rows * (size_t) result->columns;
    for (size_t i = 0; i < cells; i++)
        free(result->values[i]);
    free(result->values);
    free(result->nulls);
    free(result);
}

int db_rows(const DbResult *result) {
    return result ? result->rows : 0;
}

const char *db_value(const DbResult *result, int row, int column) {
    if (!result || row < 0 || row >= result->rows
            || column < 0 || column >= result->columns)
        return "";
    const char *value = result->values[(size_t) row * result->columns + column];
    return value ? value : "";
}

int db_is_null(const DbResult *result, int row, int column) {
    if (!result || row < 0 || row >= result->rows
            || column < 0 || column >= result->columns)
        return 1;
    return result->nulls[(size_t) row * result->columns + column];
}

const char *db_affected_text(const DbResult *result) {
    return result ? result->affected : "";
}

const char *db_backend_name(const Db *db) {
    (void) db;
    return "sqlite";
}

int db_is_sqlite(const Db *db) {
    (void) db;
    return 1;
}
