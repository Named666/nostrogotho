/* NIP-05 verified users (src/nips/nip05.c): the name / domain / document
 * rules, then the whole policy against a fake HTTPS service and a fake
 * mgmt table, with explicit times: admission before and after a check,
 * candidates (queued, rejected, domain denied, queue full), re-verification
 * (refresh, failure count, give-up, withdrawal), name takeover, expiry,
 * exempt authors, passive mode and a reload from the stored rows. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "nips/nip05.h"
#include "nips/nip_plugin.h"
#include "ng_config.h"
#include "relay_core.h"
#include "storage.h"

static int failures;
static void check(const char *name, int ok) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) failures++;
}

/* ---- pure ---------------------------------------------------------------- */
static void names(void) {
    char l[NIP05_LOCAL_MAX], d[NIP05_DOMAIN_MAX];
    check("name ok", nip05_name_parse("bob@Example.COM", l, d) && !strcmp(l, "bob") && !strcmp(d, "example.com"));
    check("name root", nip05_name_parse("_@example.com", l, d) && !strcmp(l, "_"));
    check("name dotted local", nip05_name_parse("a.b-c_d@x.example.org", l, d));
    check("name: no @", !nip05_name_parse("bob.example.com", l, d));
    check("name: two @", !nip05_name_parse("a@b@example.com", l, d));
    check("name: empty local", !nip05_name_parse("@example.com", l, d));
    check("name: empty domain", !nip05_name_parse("bob@", l, d));
    check("name: space in local", !nip05_name_parse("b ob@example.com", l, d));
    check("name: query in local", !nip05_name_parse("bob?x=1@example.com", l, d));
    check("name: slash in domain", !nip05_name_parse("bob@example.com/x", l, d));
    check("name: port in domain", !nip05_name_parse("bob@example.com:8080", l, d));
    check("name: credentials in domain", !nip05_name_parse("bob@u:p@example.com", l, d));
    check("name: no dot", !nip05_name_parse("bob@localhost", l, d));
    check("name: ipv4 literal", !nip05_name_parse("bob@127.0.0.1", l, d));
    check("name: ipv6 literal", !nip05_name_parse("bob@[::1]", l, d));
    check("name: leading dot", !nip05_name_parse("bob@.example.com", l, d));
    check("name: double dot", !nip05_name_parse("bob@example..com", l, d));
    check("name: leading hyphen label", !nip05_name_parse("bob@-a.example.com", l, d));
    check("name: uppercase local (05.md: a-z0-9-_. only)", !nip05_name_parse("Bob@example.com", l, d));
    check("name: unicode", !nip05_name_parse("b\xc3\xb6" "b@example.com", l, d));
    char longl[80], buf[120];
    memset(longl, 'a', 65); longl[65] = '\0';
    snprintf(buf, sizeof buf, "%s@example.com", longl);
    check("name: local over 64", !nip05_name_parse(buf, l, d));
}

static void domains(void) {
    check("lists empty: allowed", nip05_domain_allowed("a.com", "", ""));
    check("whitelist hit", nip05_domain_allowed("a.com", "a.com, b.com", ""));
    check("whitelist miss", !nip05_domain_allowed("c.com", "a.com, b.com", ""));
    check("whitelist wins over blacklist", nip05_domain_allowed("a.com", "a.com", "a.com") && !nip05_domain_allowed("c.com", "a.com", "c.com"));
    check("blacklist hit", !nip05_domain_allowed("bad.com", "", "bad.com,worse.com"));
    check("blacklist miss", nip05_domain_allowed("good.com", "", "bad.com worse.com"));
    check("case-insensitive", nip05_domain_allowed("A.COM", "a.com", ""));
    check("no suffix match", !nip05_domain_allowed("sub.a.com", "a.com", "") && nip05_domain_allowed("sub.a.com", "", "a.com"));
}

#define PK1 "1111111111111111111111111111111111111111111111111111111111111111"
#define PK2 "2222222222222222222222222222222222222222222222222222222222222222"
static void bodies(void) {
    const char *d = "{\"names\":{\"bob\":\"" PK1 "\",\"_\":\"" PK2 "\"},\"relays\":{}}";
    check("body: match", nip05_body_has(d, strlen(d), "bob", PK1));
    check("body: root", nip05_body_has(d, strlen(d), "_", PK2));
    check("body: other key", !nip05_body_has(d, strlen(d), "bob", PK2));
    check("body: unknown name", !nip05_body_has(d, strlen(d), "alice", PK1));
    check("body: prefix of a name", !nip05_body_has(d, strlen(d), "bo", PK1));
    check("body: key prefix", !nip05_body_has(d, strlen(d), "bob", "11111111"));
    const char *n = "{\"names\":[\"bob\"]}";
    check("body: names not an object", !nip05_body_has(n, strlen(n), "bob", PK1));
    const char *nn = "{\"nope\":{}}";
    check("body: no names", !nip05_body_has(nn, strlen(nn), "bob", PK1));
    check("body: not json", !nip05_body_has("<html>", 6, "bob", PK1));
    const char *tr = "{\"names\":{\"bob\":\"" PK1 "\"} trailing";
    check("body: invalid json", !nip05_body_has(tr, strlen(tr), "bob", PK1));
}

/* ---- the policy ---------------------------------------------------------- */
typedef struct { char key[65], val[NIP05_NAME_MAX + 80]; bool used; } row_t;
static row_t rows[64];

static bool fake_apply(const storage_mgmt_op_t *ops, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int at = -1;
        for (int j = 0; j < 64; j++) if (rows[j].used && !strcmp(rows[j].key, ops[i].key)) at = j;
        if (!ops[i].value) { if (at >= 0) rows[at].used = false; continue; }
        if (at < 0) for (int j = 0; j < 64 && at < 0; j++) if (!rows[j].used) at = j;
        if (at < 0) return false;
        rows[at].used = true;
        snprintf(rows[at].key, sizeof rows[at].key, "%s", ops[i].key);
        snprintf(rows[at].val, sizeof rows[at].val, "%s", ops[i].value);
    }
    return true;
}
static bool fake_scan(void (*cb)(const char *, const char *, const char *, void *), void *arg) {
    for (int j = 0; j < 64; j++) if (rows[j].used) cb("nip05", rows[j].key, rows[j].val, arg);
    return true;
}
static storage_context_t fake_st;

static bool runner(relay_job_fn fn, relay_job_done_fn done, void *arg) {
    bool ok = fn(&fake_st, arg, true);
    done(arg, ok);
    return true;
}

/* document served per domain; NULL = the lookup fails */
typedef struct { const char *domain; const char *body; } doc_t;
static doc_t docs[8];
static int lookups;
static bool fake_get(const char *host, const char *connect_to, const char *path, int timeout_ms,
                     size_t max_body, bool allow_private, char **body, size_t *len) {
    (void) connect_to; (void) timeout_ms; (void) max_body; (void) allow_private;
    lookups++;
    if (strncmp(path, "/.well-known/nostr.json?name=", 29)) return false;
    for (int i = 0; docs[i].domain; i++)
        if (!strcmp(docs[i].domain, host)) {
            if (!docs[i].body) return false;
            *body = strdup(docs[i].body);
            *len = strlen(*body);
            return true;
        }
    return false;
}
static const nip_https_service_t fake_https = { NULL, fake_get, NULL };

static nip_plugin_t *plugin;
static void sweep(long long t) { for (int i = 0; i < 4; i++) nip05_step(t + i); }       /* one re-check per second of `now` */
static const row_t *row_of(const char *pk) {
    for (int j = 0; j < 64; j++) if (rows[j].used && !strcmp(rows[j].key, pk)) return &rows[j];
    return NULL;
}
static long long stamp_success(const char *pk) {
    const row_t *r = row_of(pk);
    long long a = -1, b = -1, c = -1; unsigned f = 0; char n[NIP05_NAME_MAX];
    return r && sscanf(r->val, "%319s %lld %lld %lld %u", n, &a, &b, &c, &f) == 5 ? b : -1;
}
static unsigned failures_of(const char *pk) {
    const row_t *r = row_of(pk);
    long long a, b, c; unsigned f = 99; char n[NIP05_NAME_MAX];
    return r && sscanf(r->val, "%319s %lld %lld %lld %u", n, &a, &b, &c, &f) == 5 ? f : 99;
}
static event_t mk(const char *pk, int kind, long long at, const char *content) {
    event_t e; memset(&e, 0, sizeof e);
    snprintf(e.id, sizeof e.id, "%064x", rand());
    snprintf(e.pubkey, sizeof e.pubkey, "%s", pk);
    e.kind = kind; e.created_at = (time_t) at;
    e.content = (char *) content; e.content_len = strlen(content);
    e.tags_json = (char *) "[]"; e.tags_json_len = 2;
    return e;
}
static char why[256];
static bool admit(const event_t *e) {
    why[0] = '\0';
    return plugin->accept_publish(NULL, e, why, sizeof why, plugin->ctx);
}
static bool why_is(const char *prefix) { return !strncmp(why, prefix, strlen(prefix)); }

static void configure(const char *mode, const char *extra) {
    ng_config_t cfg;
    ng_config_defaults(&cfg);
    char line[600];
    snprintf(line, sizeof line, "%s", mode);
    ng_config_set(&cfg, "verified_users_mode", line);
    ng_config_set(&cfg, "relay_pubkey", PK2 + 0);                  /* the operator: PK2 */
    ng_config_set(&cfg, "verified_users_max_consecutive_failures", "2");
    ng_config_set(&cfg, "verified_users_verify_update_frequency", "1 hour");
    ng_config_set(&cfg, "verified_users_verify_expiration", "1 day");
    if (extra) {
        char kv[600];
        snprintf(kv, sizeof kv, "%s", extra);
        char *eq = strchr(kv, '=');
        *eq = '\0';
        ng_config_set(&cfg, kv, eq + 1);
    }
    ng_config_publish(&cfg);
}

#define PK3 "3333333333333333333333333333333333333333333333333333333333333333"
#define PK4 "4444444444444444444444444444444444444444444444444444444444444444"

static void policy(void) {
    long long now = (long long) time(NULL);
    docs[0] = (doc_t) { "good.example", "{\"names\":{\"alice\":\"" PK1 "\"}}" };
    docs[1] = (doc_t) { "down.example", NULL };
    docs[2] = (doc_t) { "bad.example", "{\"names\":{\"mallory\":\"" PK4 "\"}}" };
    docs[3] = (doc_t) { NULL, NULL };
    nip_plugin_set_https(&fake_https);
    relay_core_set_job_runner(runner);
    memset(rows, 0, sizeof rows);
    fake_st.mgmt_apply = fake_apply;
    fake_st.mgmt_scan = fake_scan;
    for (nip_plugin_t *p = nip_plugins(); p; p = p->next) if (!strcmp(p->name, "nip05")) plugin = p;
    check("plugin registered", plugin != NULL);
    if (!plugin) return;

    /* disabled: everything passes, nothing is queued */
    configure("disabled", NULL);
    plugin->init(&fake_st, NULL);
    event_t note = mk(PK1, 1, now, "hi");
    event_t meta = mk(PK1, 0, now, "{\"name\":\"a\",\"nip05\":\"alice@good.example\"}");
    check("disabled: accepted", admit(&note) && admit(&meta));
    check("disabled: no work", !nip05_step(now) && lookups == 0);
    check("disabled: not enforced", !nip05_enforced());

    configure("enabled", NULL);
    plugin->init(&fake_st, NULL);
    check("enabled: enforced", nip05_enforced());
    check("idle step on an empty store: no work", !nip05_step(now));      /* the due scan then sleeps long: a new record must wake it */
    check("unknown author, kind 1: restricted", !admit(&note) && why_is("restricted:"));
    event_t nonip = mk(PK1, 0, now, "{\"name\":\"a\"}");
    check("kind 0 without nip05: restricted", !admit(&nonip) && why_is("restricted:") && !nip05_step(now));
    event_t badname = mk(PK1, 0, now, "{\"nip05\":\"alice@127.0.0.1\"}");
    check("kind 0 with an address: restricted, not queued", !admit(&badname) && why_is("restricted:") && !nip05_step(now));
    check("kind 0 with a nip05: queued", !admit(&meta) && why_is("restricted:") && strstr(why, "queued") != NULL);
    check("one lookup", nip05_step(now) && lookups == 1);
    char nm[NIP05_NAME_MAX];
    check("record created", nip05_record_name(PK1, nm) && !strcmp(nm, "alice@good.example"));
    check("stored durably", rows[0].used && !strncmp(rows[0].val, "alice@good.example ", 19));
    check("verified author: any kind passes", admit(&note) && admit(&meta));
    event_t other = mk(PK3, 1, now, "x");
    check("another author still blocked", !admit(&other) && why_is("restricted:"));

    /* a candidate whose document does not name it */
    event_t liar = mk(PK3, 0, now, "{\"nip05\":\"alice@good.example\"}");
    check("liar queued", !admit(&liar) && strstr(why, "queued") != NULL);
    check("liar checked", nip05_step(now));
    check("liar not recorded", !nip05_record_name(PK3, nm));
    event_t liar1 = mk(PK3, 1, now, "x");
    check("liar still blocked", !admit(&liar1) && why_is("restricted:"));

    /* a failed lookup records nothing */
    event_t offline = mk(PK3, 0, now + 1, "{\"nip05\":\"x@down.example\"}");
    check("offline candidate queued", !admit(&offline));
    check("offline checked, no record", nip05_step(now) && !nip05_record_name(PK3, nm));

    /* name takeover: bad.example's doc names PK4, a record of the same name elsewhere goes */
    docs[2].body = "{\"names\":{\"mallory\":\"" PK4 "\"}}";
    event_t m4 = mk(PK4, 0, now, "{\"nip05\":\"mallory@bad.example\"}");
    admit(&m4); nip05_step(now);
    check("second author recorded", nip05_record_name(PK4, nm));
    docs[2].body = "{\"names\":{\"mallory\":\"" PK3 "\"}}";
    event_t m3 = mk(PK3, 0, now + 5, "{\"nip05\":\"mallory@bad.example\"}");
    admit(&m3); nip05_step(now);
    check("takeover: new owner recorded", nip05_record_name(PK3, nm) && !nip05_record_name(PK4, nm));

    /* re-verification: one due record per step, oldest first, so sweep */
    int before = lookups;
    check("not due yet", !nip05_step(now + 100) && lookups == before);
    sweep(now + 3700);
    check("due: refreshed", lookups > before);
    check("refresh stamped", stamp_success(PK1) == now + 3700);
    docs[0].body = NULL;                                              /* the domain goes down */
    long long t = now + 8000;
    sweep(t);
    check("one failure counted, record kept", failures_of(PK1) == 1 && nip05_record_name(PK1, nm));
    sweep(t + 4000);
    check("two failures counted, record kept", failures_of(PK1) == 2 && nip05_record_name(PK1, nm));
    sweep(t + 8000);                                                  /* past max (2) */
    check("given up after max failures", !nip05_record_name(PK1, nm));
    check("the drop is stored", !row_of(PK1));

    /* a recovered lookup resets the count */
    docs[0].body = "{\"names\":{\"alice\":\"" PK1 "\"}}";
    event_t again = mk(PK1, 0, now + 10, "{\"nip05\":\"alice@good.example\"}");
    admit(&again); nip05_step(t + 9000);
    check("re-verified from scratch", nip05_record_name(PK1, nm));
    docs[0].body = NULL;
    sweep(t + 13000);
    check("failure after recovery counts from 1", failures_of(PK1) == 1);
    docs[0].body = "{\"names\":{\"alice\":\"" PK1 "\"}}";
    sweep(t + 17000);
    check("success resets the failures", failures_of(PK1) == 0);

    /* withdrawal: a good answer that no longer names the author drops the record at once */
    docs[0].body = "{\"names\":{\"alice\":\"" PK3 "\"}}";
    sweep(t + 21000);
    check("withdrawn: dropped at once", !nip05_record_name(PK1, nm));
    docs[0].body = "{\"names\":{\"alice\":\"" PK1 "\"}}";

    /* expiry (1 day): a record last verified long ago stops admitting */
    memset(rows, 0, sizeof rows);
    plugin->init(&fake_st, NULL);
    event_t old_meta = mk(PK1, 0, now, "{\"nip05\":\"alice@good.example\"}");
    admit(&old_meta);
    nip05_step(now - 3 * 86400);                                      /* verified three days ago */
    check("expired: restricted", !admit(&note) && why_is("restricted:") && strstr(why, "expired") != NULL);

    /* domain lists */
    memset(rows, 0, sizeof rows);
    configure("enabled", "verified_users_domain_blacklist=good.example");
    plugin->init(&fake_st, NULL);
    check("blacklisted domain: blocked", !admit(&meta) && why_is("blocked:"));
    configure("enabled", "verified_users_domain_whitelist=other.example");
    plugin->init(&fake_st, NULL);
    check("not on the whitelist: blocked", !admit(&meta) && why_is("blocked:"));
    configure("enabled", "verified_users_domain_whitelist=good.example");
    plugin->init(&fake_st, NULL);
    check("on the whitelist: queued", !admit(&meta) && why_is("restricted:") && nip05_step(now));
    check("on the whitelist: verified", admit(&note));
    configure("enabled", "verified_users_domain_whitelist=other.example");       /* the domain is removed later */
    check("record on a domain no longer allowed: blocked", !admit(&note) && why_is("blocked:"));

    /* exempt: the operator */
    configure("enabled", NULL);
    memset(rows, 0, sizeof rows);
    plugin->init(&fake_st, NULL);
    event_t op = mk(PK2, 1, now, "x");
    check("operator exempt", admit(&op));

    /* queue limit: the 257th distinct author is told the verifier is busy */
    int busy = 0;
    for (int i = 0; i < 300; i++) {
        char pk[65], c[96];
        snprintf(pk, sizeof pk, "%064x", 0x1000 + i);
        snprintf(c, sizeof c, "{\"nip05\":\"u%d@good.example\"}", i);
        event_t e = mk(pk, 0, now, c);
        admit(&e);
        if (strstr(why, "busy")) busy++;
    }
    check("queue full: busy", busy == 300 - 256);

    /* a reload sees the stored rows */
    memset(rows, 0, sizeof rows);
    plugin->init(&fake_st, NULL);
    event_t m1 = mk(PK1, 0, now, "{\"nip05\":\"alice@good.example\"}");
    admit(&m1); nip05_step(now);
    check("record stored", nip05_record_name(PK1, nm));
    plugin->init(&fake_st, NULL);                                     /* restart */
    check("after a reload: still verified", nip05_record_name(PK1, nm) && admit(&note));

    /* passive: never blocks, still records */
    configure("passive", NULL);
    memset(rows, 0, sizeof rows);
    plugin->init(&fake_st, NULL);
    check("passive: not enforced", !nip05_enforced());
    event_t stranger = mk(PK1, 1, now, "x");
    check("passive: stranger accepted", admit(&stranger));
    admit(&m1);
    check("passive: kind 0 checked", nip05_step(now) && nip05_record_name(PK1, nm));
}

int main(void) {
    names();
    domains();
    bodies();
    policy();
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
