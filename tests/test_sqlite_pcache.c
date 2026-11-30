/* The vendored SQLite patch in pcache1Rekey (thirdparty/VENDOR.md): a rekey
 * to the lock-page number no longer raises the cache's iMaxKey. Wrong case
 * for that shortcut: a page cached above the end of the database that a
 * truncate then fails to drop. That would show up after a ROLLBACK of a
 * transaction that grew the file through b-tree balances (pages beyond the
 * old end must leave the cache) or as a corrupt tree. So: 2 KiB pages (lock
 * page 524289), a large cache, random 32-byte keys (balances on every
 * commit), some transactions rolled back, deletes, then integrity_check and
 * exact row counts on this connection and a fresh one. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sqlite3.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } else printf("PASS: " __VA_ARGS__), printf("\n"); } while (0)

static long long count(sqlite3 *db) {
    sqlite3_stmt *st; long long n = -1;
    sqlite3_prepare_v2(db, "SELECT count(*) FROM t", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st); return n;
}
static int intact(sqlite3 *db) {
    sqlite3_stmt *st; int ok = 0;
    sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, NULL);
    if (sqlite3_step(st) == SQLITE_ROW) ok = !strcmp((const char *) sqlite3_column_text(st, 0), "ok");
    sqlite3_finalize(st); return ok;
}

int main(void) {
    char path[] = "/tmp/ng_pcache_XXXXXX";
    int fd = mkstemp(path); if (fd < 0) return 1; close(fd); unlink(path);
    sqlite3 *db;
    if (sqlite3_open(path, &db) != SQLITE_OK) return 1;
    sqlite3_exec(db, "PRAGMA page_size = 2048; PRAGMA journal_mode = WAL; PRAGMA cache_size = -65536;"
                     "CREATE TABLE t (k BLOB PRIMARY KEY, v TEXT) WITHOUT ROWID; CREATE INDEX tv ON t(v);", NULL, NULL, NULL);
    sqlite3_stmt *ins, *del;
    sqlite3_prepare_v2(db, "INSERT INTO t VALUES (?, ?)", -1, &ins, NULL);
    sqlite3_prepare_v2(db, "DELETE FROM t WHERE k >= ? AND k < ?", -1, &del, NULL);
    srand(7);
    long long want = 0;
    for (int tx = 0; tx < 120; tx++) {
        int rollback = tx % 7 == 3;
        long long added = 0;
        sqlite3_exec(db, "BEGIN", NULL, NULL, NULL);
        for (int i = 0; i < 400; i++) {
            unsigned char k[32]; char v[200];
            for (int j = 0; j < 32; j++) k[j] = (unsigned char) rand();
            int vl = 20 + rand() % 170;
            for (int j = 0; j < vl; j++) v[j] = (char) ('a' + rand() % 26);
            sqlite3_bind_blob(ins, 1, k, 32, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 2, v, vl, SQLITE_TRANSIENT);
            if (sqlite3_step(ins) == SQLITE_DONE) added++;
            sqlite3_reset(ins);
        }
        if (tx % 5 == 4) {                       /* delete a key range: merges, freelist */
            unsigned char lo[1] = { (unsigned char) rand() }, hi[1] = { (unsigned char) (lo[0] + 3) };
            if (hi[0] > lo[0]) {
                long long before = count(db);
                sqlite3_bind_blob(del, 1, lo, 1, SQLITE_STATIC); sqlite3_bind_blob(del, 2, hi, 1, SQLITE_STATIC);
                sqlite3_step(del); sqlite3_reset(del);
                added -= before - count(db);
            }
        }
        sqlite3_exec(db, rollback ? "ROLLBACK" : "COMMIT", NULL, NULL, NULL);
        if (!rollback) want += added;
        if (count(db) != want) { CHECK(0, "count after tx %d (%s): %lld, want %lld", tx, rollback ? "rollback" : "commit", count(db), want); break; }
    }
    sqlite3_finalize(ins); sqlite3_finalize(del);
    CHECK(count(db) == want, "row count after 120 transactions (every 7th rolled back): %lld", want);
    CHECK(intact(db), "integrity_check on the writing connection");
    sqlite3 *db2;
    sqlite3_open(path, &db2);
    CHECK(count(db2) == want && intact(db2), "a fresh connection sees the same rows, intact");
    sqlite3_close(db2); sqlite3_close(db);
    char p2[64]; unlink(path); snprintf(p2, sizeof p2, "%s-wal", path); unlink(p2); snprintf(p2, sizeof p2, "%s-shm", path); unlink(p2);
    return fails ? 1 : 0;
}
