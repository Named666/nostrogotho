/* NIP-50 index fed after OK (docs/PERF-REFACTOR.md section 8): the FTS5
 * index trails the event table up to meta 'fts_done'. Checks, in both
 * tag_index modes, with tiny knobs that force a backlog:
 *  - the lag bound (NG_FTS_LAG_MAX) holds at every commit;
 *  - at any time the index holds exactly the searchable rows at or below
 *    the mark (integrity-check passes, no orphans, nothing missing);
 *  - deleting, replacing, expiring or vanishing rows still waiting leaves
 *    no FTS rows behind and nothing comes back once the index catches up;
 *  - idle work catches up; search then matches the table exactly;
 *  - kill -9 in the middle of the backlog (during idle catch-up): after a
 *    restart every searchable event is indexed exactly once;
 *  - with the default knobs a normal batch leaves no backlog. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sqlite3.h>
#include "storage.h"
#include "storage_internal.h"
#include "json_util.h"

static int failures;
static void check(const char *name, int ok, const char *detail) {
    printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name, detail ? " -- " : "", detail ? detail : "");
    if (!ok) failures++;
}
static char PK[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
static char content_buf[512][40];

static event_t mkc(int n, int kind, long long at, const char *tags) {
    event_t e; memset(&e, 0, sizeof(e));
    snprintf(e.id, sizeof(e.id), "%064x", n);
    snprintf(e.pubkey, sizeof(e.pubkey), "%s", PK);
    memset(e.sig, 'b', MAX_SIG_SIZE); e.sig[MAX_SIG_SIZE] = '\0';
    e.created_at = (time_t) at; e.kind = kind;
    e.tags_json = (char *) tags; e.tags_json_len = strlen(tags);
    snprintf(content_buf[n % 512], sizeof content_buf[0], "word%d common", n);
    e.content = content_buf[n % 512]; e.content_len = strlen(e.content);
    return e;
}
static long long num_sql(const char *sql) {
    sqlite3_stmt *st; long long n = -1;
    if (sqlite3_prepare_v2(ngdb_conn, sql, -1, &st, NULL) != SQLITE_OK) return -1;
    if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return n;
}
#define MARK "(SELECT CAST(v AS INTEGER) FROM meta WHERE k = 'fts_done')"
#define ELIG "SELECT seq FROM event WHERE content != '' AND " NG_SEARCH_KIND_SQL("kind")
static long long backlog(void) { return num_sql("SELECT coalesce(max(seq),0) - " MARK " FROM event"); }
/* The index holds exactly the searchable rows at or below the mark. */
static bool fts_exact(void) {
    if (getenv("FTSDBG")) printf("  mark=%lld max=%lld docs=%lld elig<=mark=%lld missing=%lld orphan=%lld\n", num_sql("SELECT " MARK),
        num_sql("SELECT max(seq) FROM event"), num_sql("SELECT COUNT(*) FROM event_fts_docsize"),
        num_sql("SELECT COUNT(*) FROM (" ELIG " AND seq <= " MARK ")"),
        num_sql("SELECT COUNT(*) FROM (" ELIG " AND seq <= " MARK " EXCEPT SELECT id FROM event_fts_docsize)"),
        num_sql("SELECT COUNT(*) FROM (SELECT id FROM event_fts_docsize EXCEPT " ELIG " AND seq <= " MARK ")"));
    if (sqlite3_exec(ngdb_conn, "INSERT INTO event_fts(event_fts) VALUES('integrity-check')", NULL, NULL, NULL) != SQLITE_OK)
        return false;
    return num_sql("SELECT COUNT(*) FROM (" ELIG " AND seq <= " MARK " EXCEPT SELECT id FROM event_fts_docsize)") == 0 &&
           num_sql("SELECT COUNT(*) FROM (SELECT id FROM event_fts_docsize EXCEPT " ELIG " AND seq <= " MARK ")") == 0;
}
static int rows;
static void count_rows(const char *json, const event_t *ev) { (void) ev; if (json) rows++; }
static int search(storage_context_t *s, const char *q) {
    char fj[128]; snprintf(fj, sizeof fj, "{\"search\":\"%s\"}", q);
    filter_t f;
    if (!json_parse_filter(fj, &f)) return -2;
    rows = 0; int n = 0;
    bool ok = s->send_records(count_rows, "s", &f, 1, false, &n, NULL) == NG_OK;
    filter_release(&f);
    return ok ? rows : -1;
}
static int catch_up(storage_context_t *s) { int n = 0; while (s->idle_work() && n < 100000) n++; return n; }

static bool open_db(storage_context_t *s, const char *dsn) {
    memset(s, 0, sizeof *s);
    storage_context_init_sqlite3(s);
    return s->init(dsn);
}
static void unlink_db(const char *path) {
    char side[96];
    unlink(path);
    snprintf(side, sizeof(side), "%s-wal", path); unlink(side);
    snprintf(side, sizeof(side), "%s-shm", path); unlink(side);
    snprintf(side, sizeof(side), "%s-tagidx", path); unlink(side);
}

static void suite(bool mem) {
    char path[] = "/tmp/ng_ftslag_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { check("mkstemp", 0, NULL); return; }
    close(fd); unlink(path);
    char dsn[64]; snprintf(dsn, sizeof(dsn), "file:%s", path);
    storage_set_tag_index_mode(mem, 0, 0);
    storage_context_t s;
    check("open", open_db(&s, dsn), NULL);
    size_t d = 0;

    /* 1. A batch of 40: 2 fed at commit, the lag bound (10) caps the rest. */
    bool ok = s.begin_batch();
    for (int i = 1; i <= 40; i++) { event_t e = mkc(i, 1, 1000 + i, "[]"); ok = ok && s.insert_event(&e) == STORAGE_PUT_INSERTED; }
    ok = ok && s.commit_batch();
    check("burst: committed", ok, NULL);
    check("burst: backlog bounded by NG_FTS_LAG_MAX", backlog() == 10, NULL);
    check("burst: index exact up to the mark", fts_exact(), NULL);
    check("burst: newest not yet searchable", search(&s, "word40") == 0 && search(&s, "word30") == 1, NULL);

    /* 2. Changes to rows still waiting (and one already indexed). */
    event_t k0a = mkc(41, 0, 2000, "[]"), k0b = mkc(42, 0, 2001, "[]");
    event_t x = mkc(43, 1, 2002, "[[\"expiration\",\"5\"]]"), v = mkc(44, 1, 2003, "[]");
    memset(v.pubkey, 'e', 64);
    char vpk[65]; memset(vpk, 'e', 64); vpk[64] = 0;
    ok = s.begin_batch() && s.insert_event(&k0a) == STORAGE_PUT_INSERTED && s.insert_event(&x) == STORAGE_PUT_INSERTED &&
         s.insert_event(&v) == STORAGE_PUT_INSERTED && s.commit_batch();
    check("pending: setup", ok, NULL);
    event_t e39 = mkc(39, 1, 0, "[]"), e5 = mkc(5, 1, 0, "[]");
    ok = s.begin_batch() && s.delete_by_id(e39.id, &d) && d == 1 && s.delete_by_id(e5.id, &d) && d == 1 &&
         s.replaceable_admit(&k0b, NULL) == STORAGE_ADMIT_NEWEST && s.insert_event(&k0b) == STORAGE_PUT_INSERTED &&
         s.purge_expired(999999, &d) && d == 1 && s.vanish(vpk, 9000, NULL, &d) && d == 1 && s.commit_batch();
    check("pending: delete / replace / expire / vanish committed", ok, NULL);
    check("pending: index exact up to the mark", fts_exact(), NULL);

    /* 3. Catch up in idle chunks of 3. */
    int chunks = catch_up(&s);
    char det[64]; snprintf(det, sizeof det, "%d chunks", chunks);
    snprintf(det, sizeof det, "%d chunks, backlog %lld", chunks, backlog());
    check("idle: caught up", backlog() == 0 && chunks >= 1, det);
    check("idle: index exact", fts_exact(), NULL);
    check("idle: survivors searchable once each", search(&s, "common") == 38 + 1 && search(&s, "word40") == 1 &&
          search(&s, "word42") == 1, NULL);
    check("idle: deleted / replaced / expired / vanished stay gone", search(&s, "word39") == 0 && search(&s, "word5") == 0 &&
          search(&s, "word41") == 0 && search(&s, "word43") == 0 && search(&s, "word44") == 0, NULL);

    /* 4. tag_index = sqlite reuses the seq of a deleted newest row. */
    {
        event_t a = mkc(60, 1, 3000, "[]"), b = mkc(61, 1, 3001, "[]");
        ok = s.begin_batch() && s.insert_event(&a) == STORAGE_PUT_INSERTED && s.commit_batch() && catch_up(&s) >= 0 &&
             s.begin_batch() && s.delete_by_id(a.id, &d) && d == 1 && s.insert_event(&b) == STORAGE_PUT_INSERTED &&
             s.commit_batch() && catch_up(&s) >= 0;
        check("seq reuse: indexed", ok && fts_exact() && backlog() == 0 && search(&s, "word61") == 1 && search(&s, "word60") == 0, NULL);
        ok = s.begin_batch() && s.delete_by_id(b.id, &d) && d == 1 && s.commit_batch();
        check("seq reuse: deleted cleanly", ok && fts_exact() && search(&s, "word61") == 0, NULL);
    }

    /* 5. Rolled back batch: neither rows nor mark move. */
    {
        long long m0 = num_sql("SELECT " MARK);
        event_t r = mkc(70, 1, 4000, "[]");
        ok = s.begin_batch() && s.insert_event(&r) == STORAGE_PUT_INSERTED && s.rollback_batch();
        check("rollback: mark and index unchanged", ok && num_sql("SELECT " MARK) == m0 && fts_exact() &&
              search(&s, "word70") == 0, NULL);
    }
    s.deinit();

    /* 6. kill -9 in the middle of the backlog, then restart. */
    pid_t pid = fork();
    if (pid == 0) {
        storage_context_t c;
        if (!open_db(&c, dsn)) _exit(3);
        for (int b = 0; b < 4; b++) {
            if (!c.begin_batch()) _exit(4);
            for (int i = 0; i < 25; i++) { event_t e = mkc(100 + b * 25 + i, 1, 5000 + b * 25 + i, "[]"); if (c.insert_event(&e) != STORAGE_PUT_INSERTED) _exit(5); }
            if (!c.commit_batch()) _exit(6);
        }
        (void) c.idle_work();          /* one idle chunk committed, ~7 rows still waiting */
        raise(SIGKILL);
        _exit(7);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    check("crash: child killed mid-backlog", WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, NULL);
    check("crash: reopen", open_db(&s, dsn), NULL);
    long long bl = backlog();
    snprintf(det, sizeof det, "backlog %lld", bl);
    check("crash: backlog survived the restart", bl > 0 && bl <= 10, det);
    check("crash: index exact up to the mark", fts_exact(), NULL);
    catch_up(&s);
    check("crash: caught up, every event indexed exactly once", backlog() == 0 && fts_exact() &&
          search(&s, "common") == 39 + 100 && search(&s, "word199") == 1 && search(&s, "word100") == 1 &&
          num_sql("SELECT COUNT(*) FROM event_fts_docsize") == num_sql("SELECT COUNT(*) FROM (" ELIG ")"), NULL);
    s.deinit();
    unlink_db(path);
}

/* Default knobs (step 64): a normal batch is indexed before its commit. */
static void normal_load(void) {
    char path[] = "/tmp/ng_ftslag_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) { check("mkstemp", 0, NULL); return; }
    close(fd); unlink(path);
    char dsn[64]; snprintf(dsn, sizeof(dsn), "file:%s", path);
    storage_set_tag_index_mode(true, 0, 0);
    storage_context_t s;
    check("normal: open", open_db(&s, dsn), NULL);
    bool ok = true;
    for (int b = 0; b < 20 && ok; b++) {
        ok = s.begin_batch();
        for (int i = 0; i < 50; i++) { event_t e = mkc(1000 + b * 50 + i, 1, 1000 + b * 50 + i, "[]"); ok = ok && s.insert_event(&e) == STORAGE_PUT_INSERTED; }
        ok = ok && s.commit_batch();
        if (backlog() != 0) { printf("  batch %d backlog %lld\n", b, backlog()); ok = false; }
    }
    check("normal: batches of 50 leave no backlog", ok && fts_exact() && num_sql("SELECT COUNT(*) FROM event_fts_docsize") == 1000, NULL);
    s.deinit();
    unlink_db(path);
}

int main(int argc, char **argv) {
    (void) argc; (void) argv;
    if (!getenv("NG_FTS_STEP")) {
        /* The knobs are read once per process: run the small-knob suite
         * in a child with them set, the default-knob check here. */
        pid_t pid = fork();
        if (pid == 0) {
            setenv("NG_FTS_STEP", "2", 1); setenv("NG_FTS_LAG_MAX", "10", 1); setenv("NG_FTS_IDLE_CHUNK", "3", 1);
            execv("/proc/self/exe", argv);
            _exit(9);
        }
        normal_load();
        int st = 0;
        waitpid(pid, &st, 0);
        check("small-knob suite", WIFEXITED(st) && WEXITSTATUS(st) == 0, NULL);
        return failures ? 1 : 0;
    }
    printf("== tag_index = memory\n");
    suite(true);
    printf("== tag_index = sqlite\n");
    suite(false);
    return failures ? 1 : 0;
}
