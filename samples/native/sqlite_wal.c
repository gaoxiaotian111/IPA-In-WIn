#include <sqlite3.h>
#include <stdio.h>
#include <string.h>

static int value(sqlite3 *db, const char *sql, const char *expected) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    int ok = rc == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW &&
             strcmp((const char *)sqlite3_column_text(stmt, 0), expected) == 0;
    if (!ok) fprintf(stderr, "%s: %s\n", sql, sqlite3_errmsg(db));
    return sqlite3_finalize(stmt) == SQLITE_OK && ok;
}

int main(void) {
    const char *path = "/var/tmp/shared-wal.sqlite";
    sqlite3 *writer = NULL, *reader = NULL;
    if (sqlite3_open(path, &writer) || !value(writer, "pragma journal_mode=WAL", "wal")) return 1;
    if (sqlite3_exec(writer, "create table score(v); insert into score values(17)", NULL, NULL, NULL) ||
        sqlite3_open(path, &reader) || sqlite3_exec(reader, "begin", NULL, NULL, NULL) ||
        !value(reader, "select sum(v) from score", "17")) return 2;
    if (sqlite3_exec(writer, "insert into score values(25)", NULL, NULL, NULL) ||
        !value(reader, "select sum(v) from score", "17") || sqlite3_exec(reader, "commit", NULL, NULL, NULL) ||
        !value(reader, "select sum(v) from score", "42") || sqlite3_close(reader)) return 3;
    if (sqlite3_wal_checkpoint_v2(writer, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL) ||
        sqlite3_close(writer) || sqlite3_open_v2(path, &reader, SQLITE_OPEN_READONLY, NULL) ||
        !value(reader, "select sum(v) from score", "42") || !value(reader, "pragma integrity_check", "ok") ||
        sqlite3_close(reader)) return 4;
    puts("SQLite WAL: reader snapshot 17, committed sum 42, checkpoint and reopened integrity verified");
    return 0;
}
