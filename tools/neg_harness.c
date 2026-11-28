/* neg_harness - line protocol of hoytech/negentropy test/cpp/harness.cpp
 * for src/negentropy.c, so the reference fuzz/interop drivers (and
 * tests/test_negentropy.py) can run it against the C++ / JS reference:
 *   item,<timestamp>,<hex id>   seal   initiate   msg,<hex>
 * Output: msg,<hex> | have,<hex> | need,<hex> | done. FRAMESIZELIMIT env. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/negentropy.h"

static int hexval(int c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
static size_t from_hex(const char *h, size_t hl, uint8_t *out) {
    size_t n = 0;
    for (size_t i = 0; i + 1 < hl; i += 2) {
        int a = hexval(h[i]), b = hexval(h[i + 1]);
        if (a < 0 || b < 0) break;
        out[n++] = (uint8_t) (a * 16 + b);
    }
    return n;
}
static void put_hex(const char *pre, const uint8_t *p, size_t n) {
    fputs(pre, stdout);
    for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
    putchar('\n');
}
static void die(const char *m) { fprintf(stderr, "neg_harness: %s\n", m); exit(1); }

int main(void) {
    uint64_t limit = getenv("FRAMESIZELIMIT") ? strtoull(getenv("FRAMESIZELIMIT"), NULL, 10) : 0;
    neg_storage_t st;
    neg_t ne;
    bool have_ne = false;
    neg_storage_init(&st);
    size_t cap = 1 << 20;
    char *line = (char *) malloc(cap);
    uint8_t *bin = (uint8_t *) malloc(cap / 2 + 1);
    if (!line || !bin) die("oom");
    while (fgets(line, (int) cap, stdin)) {
        size_t l = strlen(line);
        while (l == cap - 1 && line[l - 1] != '\n') {          /* grow for long messages */
            cap *= 2;
            line = (char *) realloc(line, cap);
            bin = (uint8_t *) realloc(bin, cap / 2 + 1);
            if (!line || !bin) die("oom");
            if (!fgets(line + l, (int) (cap - l), stdin)) break;
            l = strlen(line);
        }
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (!l) continue;
        const char *err = "?";
        if (!strncmp(line, "item,", 5)) {
            char *c = strchr(line + 5, ',');
            if (!c) die("wrong num of fields");
            uint8_t id[32];
            if (from_hex(c + 1, strlen(c + 1), id) != 32) die("bad id");
            if (!neg_storage_add(&st, strtoull(line + 5, NULL, 10), id)) die("add");
        } else if (!strcmp(line, "seal")) {
            neg_storage_seal(&st);
            if (!neg_init(&ne, &st, limit, &err)) die(err);
            have_ne = true;
        } else if (!strcmp(line, "initiate")) {
            neg_buf_t out = { 0 };
            if (!have_ne || !neg_initiate(&ne, &out, &err)) die(err);
            if (limit && out.len > limit) die("initiate frameSizeLimit exceeded");
            put_hex("msg,", out.p, out.len);
            neg_buf_free(&out);
        } else if (!strncmp(line, "msg", 3)) {
            size_t ql = l > 4 ? from_hex(line + 4, l - 4, bin) : 0;
            neg_buf_t out = { 0 };
            if (!have_ne) die("not sealed");
            if (ne.initiator) {
                neg_ids_t have = { 0 }, need = { 0 };
                if (!neg_reconcile_ids(&ne, bin, ql, &out, &have, &need, &err)) die(err);
                for (size_t i = 0; i < have.n; i++) put_hex("have,", have.v[i], 32);
                for (size_t i = 0; i < need.n; i++) put_hex("need,", need.v[i], 32);
                neg_ids_free(&have); neg_ids_free(&need);
                if (out.len == 1) { puts("done"); fflush(stdout); neg_buf_free(&out); continue; }
            } else if (!neg_reconcile(&ne, bin, ql, &out, &err)) die(err);
            if (limit && out.len > limit) die("frameSizeLimit exceeded");
            put_hex("msg,", out.p, out.len);
            neg_buf_free(&out);
        } else {
            die("unknown cmd");
        }
        fflush(stdout);
    }
    neg_storage_free(&st);
    free(line); free(bin);
    return 0;
}
