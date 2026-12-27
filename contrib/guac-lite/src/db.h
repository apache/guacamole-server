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
