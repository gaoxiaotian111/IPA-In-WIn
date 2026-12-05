#include <errno.h>
#include <fcntl.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *home = getenv("HOME");
    if (argc != 2 || !home || strcmp(home, getenv("CFFIXED_USER_HOME"))) return 1;
    char save[512], temp[512], database[512], preference[512];
    snprintf(save, sizeof save, "%s/Documents/score.dat", home);
    snprintf(temp, sizeof temp, "%s/tmp/new-score", home);
    snprintf(database, sizeof database, "%s/Library/scores.sqlite3", home);
    snprintf(preference, sizeof preference, "%s/Library/Preferences/present", home);
    printf("container %s\n", home);
    if (!strcmp(argv[1], "empty")) {
        if (!access(save, F_OK) || errno != ENOENT || !access(database, F_OK) ||
            errno != ENOENT || !access(preference, F_OK) || errno != ENOENT) return 2;
        puts("fresh isolated application volume");
        return 0;
    }
    sqlite3 *db = NULL;
    if (!strcmp(argv[1], "write")) {
        int fd = open(temp, O_CREAT | O_EXCL | O_RDWR, 0640);
        if (fd < 0 || write(fd, "score42", 7) != 7 || fsetxattr(fd, "sample.version", "1", 1, 0, 0) ||
            fsync(fd) || close(fd) || rename(temp, save)) return 3;
        fd = open(preference, O_CREAT | O_WRONLY, 0600);
        if (fd < 0 || write(fd, "Y", 1) != 1 || close(fd)) return 4;
        if (sqlite3_open(database, &db) || sqlite3_exec(db,
            "pragma journal_mode=WAL; create table score(v); begin immediate; insert into score values(17),(25); commit;",
            NULL, NULL, NULL) || sqlite3_close(db)) return 5;
        puts("file, attributes, preference and SQL commit saved");
        return 0;
    }
    if (strcmp(argv[1], "read")) return 6;
    int fd = open(save, O_RDONLY);
    char bytes[7], version;
    struct stat st;
    if (fd < 0 || read(fd, bytes, sizeof bytes) != sizeof bytes || memcmp(bytes, "score42", 7) ||
        fstat(fd, &st) || (st.st_mode & 0777) != 0640 || fgetxattr(fd, "sample.version", &version, 1, 0, 0) != 1 ||
        version != '1' || close(fd) || access(preference, F_OK) || !access(temp, F_OK) || errno != ENOENT) return 7;
    if (sqlite3_open_v2(database, &db, SQLITE_OPEN_READONLY, NULL)) return 8;
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "select count(*),sum(v) from score", -1, &stmt, NULL) ||
        sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_int(stmt, 0) != 2 || sqlite3_column_int(stmt, 1) != 42 ||
        sqlite3_finalize(stmt) || sqlite3_prepare_v2(db, "pragma integrity_check", -1, &stmt, NULL) ||
        sqlite3_step(stmt) != SQLITE_ROW || strcmp((const char *)sqlite3_column_text(stmt, 0), "ok") ||
        sqlite3_finalize(stmt) || sqlite3_close(db)) return 9;
    puts("restarted process verified file, mode, xattr, preference, SQLite sum 42 and integrity");
    return 0;
}
