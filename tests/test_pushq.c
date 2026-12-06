/* Unit tests for pushq (the push mirroring window): the cursor never passes
 * an unsettled event, skips advance it only when nothing is in flight,
 * retries hold it, restarts and seq reuse go back, verdicts by prefix. */
#include <stdio.h>
#include <string.h>
#include "../src/util/pushq.c"

static int fails;
#define CHECK(c) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint8_t *id(int k) { static uint8_t b[8][32]; uint8_t *p = b[k & 7]; memset(p, 0, 32); p[0] = (uint8_t) k; p[1] = (uint8_t) (k >> 8); return p; }

int main(void) {
    pushq_t q;
    CHECK(pushq_init(&q, 4, 10) && q.cur == 10 && q.pos == 10);
    pushq_skip(&q, 11);                          /* nothing in flight: the cursor follows */
    CHECK(q.cur == 11 && q.pos == 11);
    pushq_sent(&q, 12, id(12), 100);
    pushq_skip(&q, 13);                          /* in flight: the cursor waits */
    pushq_sent(&q, 14, id(14), 101);
    CHECK(q.cur == 11 && q.pos == 14 && q.n == 2);
    CHECK(pushq_oldest_sent(&q) == 100);
    CHECK(pushq_answer(&q, id(14), PQ_OK) && q.cur == 11);   /* out of order: still held by 12 */
    CHECK(pushq_answer(&q, id(12), PQ_DUP) && q.cur == 14 && q.n == 0);
    CHECK(!pushq_answer(&q, id(12), PQ_OK));     /* a second answer is ignored */
    /* window full */
    for (int s = 15; s < 19; s++) pushq_sent(&q, s, id(s), 200 + s);
    CHECK(pushq_full(&q));
    pushq_sent(&q, 19, id(19), 300);             /* refused while full */
    CHECK(q.pos == 18 && q.n == 4);
    /* a retry holds the cursor until it is settled */
    CHECK(pushq_answer(&q, id(15), PQ_AGAIN) && q.nretry == 1 && q.cur == 14);
    CHECK(pushq_answer(&q, id(16), PQ_REJECT) && q.cur == 14);
    CHECK(pushq_oldest_sent(&q) == 217);         /* 15 waits for its retry, 16 settled */
    CHECK(pushq_take_retry(&q, 400) == 15 && q.nretry == 0 && pushq_take_retry(&q, 400) == 0);
    CHECK(pushq_answer(&q, id(15), PQ_OK) && q.cur == 16);
    CHECK(pushq_answer(&q, id(17), PQ_AUTH) && q.nretry == 1);
    pushq_settle(&q, 17);                        /* its row is gone */
    CHECK(q.nretry == 0 && q.cur == 17);
    /* restart: forget the window, resume after the cursor */
    pushq_restart(&q);
    CHECK(q.n == 0 && q.pos == 17 && q.cur == 17);
    CHECK(!pushq_answer(&q, id(18), PQ_OK));     /* late answer from the old connection */
    /* seq reuse: a taken seq handed out again goes back before it */
    pushq_sent(&q, 18, id(18), 500); pushq_sent(&q, 19, id(19), 501);
    pushq_reused(&q, 25);                        /* not taken yet: nothing to do */
    CHECK(q.pos == 19 && q.n == 2);
    pushq_reused(&q, 19);
    CHECK(q.n == 0 && q.cur == 17 && q.pos == 17);
    pushq_skip(&q, 18); pushq_skip(&q, 19);
    pushq_reused(&q, 19);                        /* settled already: the cursor steps back */
    CHECK(q.cur == 18 && q.pos == 18);
    pushq_free(&q);
    /* verdicts */
    CHECK(pushq_verdict(true, "", 0) == PQ_OK);
    CHECK(pushq_verdict(true, "duplicate: have it", 18) == PQ_DUP);
    CHECK(pushq_verdict(false, "duplicate: have it", 18) == PQ_DUP);
    CHECK(pushq_verdict(false, "rate-limited: slow down", 23) == PQ_AGAIN);
    CHECK(pushq_verdict(false, "error: storage full", 19) == PQ_AGAIN);
    CHECK(pushq_verdict(false, "auth-required: x", 16) == PQ_AUTH);
    CHECK(pushq_verdict(false, "blocked: no", 11) == PQ_REJECT);
    CHECK(pushq_verdict(false, "invalid: bad", 12) == PQ_REJECT);
    CHECK(pushq_verdict(false, "", 0) == PQ_REJECT);
    CHECK(pushq_verdict(false, NULL, 5) == PQ_REJECT);
    CHECK(pushq_verdict(false, "rate", 4) == PQ_REJECT);
    if (fails) { fprintf(stderr, "%d failure(s)\n", fails); return 1; }
    printf("test_pushq: all passed\n");
    return 0;
}
