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

#ifndef GUAC_LITE_DB_H
#define GUAC_LITE_DB_H

#include <stddef.h>

typedef struct Db Db;
typedef struct DbResult DbResult;

typedef struct {
    const char *backend;
    const char *sqlite_path;
} DbConfig;

Db *db_open(const DbConfig *config, char *error, size_t error_size);
void db_close(Db *db);

DbResult *db_execute(Db *db, const char *sql, int parameter_count,
                     const char *const *parameters,
                     char *error, size_t error_size);
void db_result_free(DbResult *result);
int db_rows(const DbResult *result);
const char *db_value(const DbResult *result, int row, int column);
int db_is_null(const DbResult *result, int row, int column);
const char *db_affected_text(const DbResult *result);

const char *db_backend_name(const Db *db);
int db_is_sqlite(const Db *db);

#endif
