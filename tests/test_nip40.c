/* NIP-40 expiration: the parse (nips/nip40.c) and the storage sweep
 * (storage_write.c ngdb_purge_expired), on the inputs where a shortcut could
 * give the wrong answer: malformed values, several expiration tags, and more
 * not-yet-expired candidates than one sweep collects. */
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
