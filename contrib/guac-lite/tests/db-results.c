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
