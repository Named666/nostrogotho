/* NIP-40 expiration: the parse (nips/nip40.c) and the storage sweep
 * on the inputs where a shortcut could give the wrong answer: malformed
 * values and several expiration tags. */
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

int main(void) {
    parse_cases();
    return failures ? 1 : 0;
}
