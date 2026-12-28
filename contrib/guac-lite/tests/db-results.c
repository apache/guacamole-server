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
#include <stdlib.h>
#include <string.h>

static char *fault_injected_strdup(const char *value);
#define strdup fault_injected_strdup
#include "../src/db-sqlite.c"
#undef strdup

static int copies_before_failure = -1;

static char *fault_injected_strdup(const char *value)
{
    if (copies_before_failure == 0) return NULL;
    if (copies_before_failure > 0) copies_before_failure--;
    return strdup(value);
}

int main(void)
{
    Db db = {0};
    if (sqlite3_open(":memory:", &db.connection) != SQLITE_OK) return 1;
    char error[128];
    for (int failure = 0; failure < 3; failure++) {
        copies_before_failure = failure;
        DbResult *result = db_execute(&db, "SELECT 'one','two','three'", 0, NULL,
                                      error, sizeof(error));
        if (result || strcmp(error, "out of memory")) return 1;
        /* Sanitizer builds also verify that all preceding cells were freed. */
    }
    copies_before_failure = -1;
    DbResult *result = db_execute(&db, "SELECT NULL,'complete'", 0, NULL, error, sizeof(error));
    if (!result || db_rows(result) != 1 || !db_is_null(result, 0, 0) ||
        strcmp(db_value(result, 0, 1), "complete")) return 1;
    db_result_free(result);
    sqlite3_close(db.connection);
    puts("SQLite partial-row allocation failure checks passed");
    return 0;
}
