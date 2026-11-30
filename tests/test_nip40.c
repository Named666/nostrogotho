/* NIP-40 expiration: the parse (event_tags.c event_expiration), the stored
 * expiry index and the sweep (storage_write.c ngdb_purge_expired), on the
 * inputs where a shortcut could give the wrong answer: malformed values,
 * several expiration tags, the two parsers of the index (C on insert, SQL
 * for an old database) disagreeing, and more not-yet-expired candidates
 * than one sweep page. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sqlite3.h>
#include "storage.h"
#include "storage_internal.h"
#include "nips/nip40.h"

static int failures;
static void check(const char *name, int ok) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) failures++;
}

static char PK[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

static event_t mk(int n, long long at, const char *tags) {
    event_t e; memset(&e, 0, sizeof(e));
    snprintf(e.id, sizeof(e.id), "%064x", n);
    snprintf(e.pubkey, sizeof(e.pubkey), "%s", PK);
    memset(e.sig, 'b', MAX_SIG_SIZE); e.sig[MAX_SIG_SIZE] = '\0';
    e.created_at = (time_t) at; e.kind = 1;
    e.tags_json = (char *) tags; e.tags_json_len = strlen(tags);
    e.content = (char *) "c"; e.content_len = 1;
    return e;
}

static bool expired(const char *tags) { event_t e = mk(1, 1000, tags); return nip40_event_is_expired(&e); }

static void parse_cases(void) {
    char t[256];
    long long now = (long long) time(NULL);
    snprintf(t, sizeof t, "[[\"expiration\",\"%lld\"]]", now + 3600);
    check("future expiration: not expired", !expired(t));
    snprintf(t, sizeof t, "[[\"expiration\",\"%lld\"]]", now - 1);
    check("past expiration: expired", expired(t));
    check("no tags: not expired", !expired("[]"));
    /* malformed values are not an expiration (strtoll read them as 0) */
    check("\"abc\" ignored", !expired("[[\"expiration\",\"abc\"]]"));
    check("\"\" ignored", !expired("[[\"expiration\",\"\"]]"));
    check("\"123abc\" ignored", !expired("[[\"expiration\",\"123abc\"]]"));
    check("\"-5\" ignored", !expired("[[\"expiration\",\"-5\"]]"));
    check("\" 5\" ignored", !expired("[[\"expiration\",\" 5\"]]"));
    check("\"1e3\" ignored", !expired("[[\"expiration\",\"1e3\"]]"));
    check("number (not a string) ignored", !expired("[[\"expiration\",5]]"));
    check("19 digits ignored (overflow guard)", !expired("[[\"expiration\",\"9999999999999999999\"]]"));
    check("tag name only ignored", !expired("[[\"expiration\"]]"));
    check("\"0\" is a valid time: expired", expired("[[\"expiration\",\"0\"]]"));
    /* several tags: an expired one governs, a malformed one does not */
    snprintf(t, sizeof t, "[[\"expiration\",\"%lld\"],[\"expiration\",\"5\"]]", now + 3600);
    check("future + past: expired", expired(t));
    snprintf(t, sizeof t, "[[\"expiration\",\"abc\"],[\"expiration\",\"%lld\"]]", now + 3600);
    check("malformed + future: not expired", !expired(t));
    check("escaped digits decode: \"\\u0035\" = 5, expired", expired("[[\"expiration\",\"\\u0035\"]]"));
    /* the no-"expiration"-substring shortcut must not skip an escaped name */
    check("escaped name \"\\u0065xpiration\": expired", expired("[[\"\\u0065xpiration\",\"5\"]]"));
    check("name split by an escape elsewhere: expired", expired("[[\"t\",\"a\\nb\"],[\"expiration\",\"5\"]]"));
    check("no tag named expiration, no escapes: not expired", !expired("[[\"t\",\"expiratio\"],[\"xpiration\",\"5\"]]"));
}

/* The sweep collected at most 10000 candidates in rowid order and deleted
 * the expired ones among them: with 10000+ not-yet-expired candidates first,
 * every sweep re-read the same rows and the expired ones behind them stayed
 * (and kept counting in COUNT). */
static void purge_cases(void) {
    char path[] = "/tmp/ng_nip40_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { check("mkstemp", 0); return; }
    close(fd); unlink(path);
    char dsn[64]; snprintf(dsn, sizeof dsn, "file:%s", path);
    storage_context_t s; memset(&s, 0, sizeof s);
    storage_context_init_sqlite3(&s);
    if (!s.init(dsn)) { check("init", 0); return; }
    long long now = (long long) time(NULL);
    char later[64], past[64];
    snprintf(later, sizeof later, "[[\"expiration\",\"%lld\"]]", now + 86400);
    snprintf(past, sizeof past, "[[\"expiration\",\"%lld\"]]", now - 10);
    enum { LIVE = 10001 };
    sqlite3_exec(ngdb_conn, "BEGIN", NULL, NULL, NULL);
    bool ok = true;
    for (int i = 0; i < LIVE; i++) { event_t e = mk(i + 1, now - 100, later); ok &= s.insert_event(&e) == STORAGE_PUT_INSERTED; }
    event_t gone = mk(LIVE + 1, now - 100, past), gone2 = mk(LIVE + 2, now - 50, past);
    ok &= s.insert_event(&gone) == STORAGE_PUT_INSERTED && s.insert_event(&gone2) == STORAGE_PUT_INSERTED;
    sqlite3_exec(ngdb_conn, "COMMIT", NULL, NULL, NULL);
    check("10001 live + 2 expired inserted", ok);
    size_t deleted = 0;
    check("purge ok", s.purge_expired((time_t) now, &deleted));
    check("both expired events deleted behind 10001 live candidates", deleted == 2);
    event_t *g = ngdb_get_event_by_id(gone.id);
    check("expired event gone", g == NULL);
    if (g) event_free(g);
    deleted = 99;
    check("second purge: nothing left", s.purge_expired((time_t) now, &deleted) && deleted == 0);

    /* The insert path (C) and the backfill of an old database (SQL) must
     * index exactly the same (seq, at) for every tag shape. */
    static const char *const shapes[] = {
        "[[\"expiration\",\"abc\"]]", "[[\"expiration\",\"\"]]", "[[\"expiration\",\"-5\"]]",
        "[[\"expiration\",\" 7\"]]", "[[\"expiration\",\"1e3\"]]", "[[\"expiration\",7]]",
        "[[\"expiration\"]]", "[[\"expiration\",\"9999999999999999999\"]]", "[[\"expiration\",\"999999999999999999\"]]",
        "[[\"expiration\",\"0\"]]", "[[\"expiration\",\"\\u0035\"]]", "[[\"expiration\",\"50\"],[\"expiration\",\"40\"]]",
        "[[\"expiration\",\"x\"],[\"expiration\",\"60\"]]", "[[\"e\",\"expiration\"],[\"t\",\"\\\"expiration\\\"\"]]",
        "[[\"Expiration\",\"5\"]]", "[[\"expiration\",\"007\"]]", "[[[\"expiration\"],\"5\"]]",
        "[[\"\\u0065xpiration\",\"80\"]]",            /* an escaped name is still the name */
    };
    int nshape = (int) (sizeof shapes / sizeof shapes[0]);
    sqlite3_exec(ngdb_conn, "DELETE FROM event", NULL, NULL, NULL);
    for (int i = 0; i < nshape; i++) { event_t e = mk(50000 + i, 3000000000LL, shapes[i]); s.insert_event(&e); }
    sqlite3_exec(ngdb_conn, "CREATE TEMP TABLE c_rows AS SELECT seq, at FROM event_expiry; DELETE FROM event_expiry;", NULL, NULL, NULL);
    check("SQL backfill runs", sqlite3_exec(ngdb_conn, NGDB_EXPIRY_FILL_SQL, NULL, NULL, NULL) == SQLITE_OK);
    sqlite3_stmt *st;
    int diff = -1, nrows = -1;
    if (sqlite3_prepare_v2(ngdb_conn, "SELECT (SELECT count(*) FROM (SELECT * FROM c_rows EXCEPT SELECT seq, at FROM event_expiry))"
                           " + (SELECT count(*) FROM (SELECT seq, at FROM event_expiry EXCEPT SELECT * FROM c_rows)),"
                           " (SELECT count(*) FROM c_rows)", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        diff = sqlite3_column_int(st, 0); nrows = sqlite3_column_int(st, 1);
    }
    sqlite3_finalize(st);
    char msg[96]; snprintf(msg, sizeof msg, "C and SQL index the same rows (%d indexed, %d differ)", nrows, diff);
    check(msg, diff == 0 && nrows == 7);   /* 18 digits, "0", "\u0035", 50|40, x|60, "007", \u0065xpiration */
    s.deinit();
    char side[96];
    unlink(path);
    snprintf(side, sizeof side, "%s-wal", path); unlink(side);
    snprintf(side, sizeof side, "%s-shm", path); unlink(side);
    snprintf(side, sizeof side, "%s-tagidx", path); unlink(side);
}

int main(void) {
    parse_cases();
    purge_cases();
    return failures ? 1 : 0;
}
