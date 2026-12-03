/* Standalone test for pqueue.c. Not part of the server build. */
#include "pqueue.h"
#include "common.h"
#include "task.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

_Static_assert(PQ_MAX_PRIORITY == PRIO_LOW, "pqueue.h and task.h disagree");
_Static_assert(AGING_STEP >= 2, "AGING_STEP must be >= 2");

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); } } while (0)

#define RUN(fn) do { fn(); puts("PASS " #fn); } while (0)

#define STREAM_MAX (4 * AGING_STEP + 8)

static PQueue q;

static double cpu_ms(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ================= basic contract ================= */

static void test_init_bad_args(void) {
    PQueue tmp;
    CHECK(pqueue_init(&tmp, 0) == -1);
    CHECK(pqueue_init(NULL, 4) == -1);
}

static void test_push_rejects_bad_input(void) {
    int x = 1;
    CHECK(pqueue_init(&q, 4) == 0);
    errno = 0; CHECK(pqueue_push(&q, NULL, PRIO_NORMAL) == -1);
    CHECK(errno == EINVAL);
    errno = 0; CHECK(pqueue_push(&q, &x, -1) == -1);
    CHECK(errno == EINVAL);                      /* negative must not wrap */
    errno = 0; CHECK(pqueue_push(&q, &x, PQ_MAX_PRIORITY + 1) == -1);
    CHECK(errno == EINVAL);
    pqueue_close(&q);
    CHECK(pqueue_pop(&q) == NULL);               /* nothing was inserted */
    pqueue_destroy(&q);
}

/* ================= ordering ================= */

static void test_strict_priority(void) {
    int v[3] = {0, 1, 2};
    CHECK(pqueue_init(&q, 8) == 0);
    CHECK(pqueue_push(&q, &v[0], PRIO_LOW) == 0);
    CHECK(pqueue_push(&q, &v[1], PRIO_NORMAL) == 0);
    CHECK(pqueue_push(&q, &v[2], PRIO_HIGH) == 0);
    CHECK(pqueue_pop(&q) == &v[2]);
    CHECK(pqueue_pop(&q) == &v[1]);
    CHECK(pqueue_pop(&q) == &v[0]);
    pqueue_close(&q);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_destroy(&q);
}

static void test_fifo_within_priority(void) {
    enum { N = 30 };
    int ids[N], last[3] = {-1, -1, -1};
    CHECK(pqueue_init(&q, N) == 0);
    for (int i = 0; i < N; i++) {
        ids[i] = i;
        CHECK(pqueue_push(&q, &ids[i], i % 3) == 0);
    }
    for (int i = 0; i < N; i++) {
        int *p = pqueue_pop(&q);
        CHECK(p != NULL);
        CHECK(*p > last[*p % 3]);                /* same priority: push order */
        last[*p % 3] = *p;
    }
    pqueue_close(&q);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_destroy(&q);
}

/* ================= starvation prevention ================= */

/* A victim of priority `prio` sits in the queue while one HIGH task arrives
 * and is popped, over and over. The victim must come out after EXACTLY
 * prio * AGING_STEP - 1 overtakes. */
static void check_trickle(int prio) {
    static int stream[STREAM_MAX];
    int victim = -1, found = 0;
    long overtakes = 0;
    CHECK(pqueue_init(&q, 4) == 0);
    CHECK(pqueue_push(&q, &victim, prio) == 0);
    for (int i = 0; i < STREAM_MAX && !found; i++) {
        CHECK(pqueue_push(&q, &stream[i], PRIO_HIGH) == 0);
        void *p = pqueue_pop(&q);
        if (p == &victim) {
            found = 1;
        } else {
            CHECK(p == &stream[i]);
            overtakes++;
        }
    }
    CHECK(found);                                /* it did not starve */
    CHECK(overtakes == (long)prio * AGING_STEP - 1);
    CHECK(pqueue_pop(&q) != NULL);               /* the remaining HIGH task */
    pqueue_close(&q);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_destroy(&q);
}

static void test_starvation_bound_trickle(void) {
    check_trickle(PRIO_NORMAL);
    check_trickle(PRIO_LOW);
}

/* Same bound when the HIGH tasks are already queued as a burst. */
static void test_starvation_bound_burst(void) {
    static int stream[3 * AGING_STEP];
    int victim = -1, pos = -1;
    CHECK(pqueue_init(&q, 3 * AGING_STEP + 4) == 0);
    CHECK(pqueue_push(&q, &victim, PRIO_LOW) == 0);
    for (int i = 0; i < 3 * AGING_STEP; i++)
        CHECK(pqueue_push(&q, &stream[i], PRIO_HIGH) == 0);
    int next_high = 0;
    for (int i = 0; i < 3 * AGING_STEP + 1; i++) {
        void *p = pqueue_pop(&q);
        CHECK(p != NULL);
        if (p == &victim) pos = i;
        else CHECK(p == &stream[next_high++]);   /* HIGH keep FIFO order */
    }
    CHECK(pos == 2 * AGING_STEP - 1);
    pqueue_close(&q);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_destroy(&q);
}

/* ================= close / blocking ================= */

static void test_drain_after_close_in_order(void) {
    int a = 1, b = 2;
    CHECK(pqueue_init(&q, 4) == 0);
    CHECK(pqueue_push(&q, &a, PRIO_LOW) == 0);
    CHECK(pqueue_push(&q, &b, PRIO_HIGH) == 0);
    pqueue_close(&q);
    CHECK(pqueue_push(&q, &a, PRIO_HIGH) == -1); /* closed: rejected */
    CHECK(pqueue_pop(&q) == &b);                 /* still priority order */
    CHECK(pqueue_pop(&q) == &a);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_close(&q);                            /* idempotent */
    pqueue_destroy(&q);
}

#define CONS 4
static void *pop_thread(void *arg) {
    void **out = arg;
    *out = pqueue_pop(&q);
    return NULL;
}

static void test_close_wakes_consumers(void) {
    pthread_t t[CONS];
    void *res[CONS];
    CHECK(pqueue_init(&q, 4) == 0);
    for (int i = 0; i < CONS; i++) {
        res[i] = (void *)&res;                   /* non-NULL sentinel */
        CHECK(pthread_create(&t[i], NULL, pop_thread, &res[i]) == 0);
    }
    usleep(100 * 1000);
    pqueue_close(&q);                            /* if it only signalled: hang */
    for (int i = 0; i < CONS; i++) {
        pthread_join(t[i], NULL);
        CHECK(res[i] == NULL);
    }
    pqueue_destroy(&q);
}

typedef struct { int *item; int prio; int rc; atomic_int returned; } PushJob;

static void *push_thread(void *arg) {
    PushJob *j = arg;
    j->rc = pqueue_push(&q, j->item, j->prio);
    atomic_store(&j->returned, 1);
    return NULL;
}

static void test_push_blocks_when_full_then_proceeds(void) {   /* backpressure */
    int a = 1, b = 2;
    pthread_t t;
    PushJob j = { &b, PRIO_HIGH, 99, 0 };
    CHECK(pqueue_init(&q, 1) == 0);
    CHECK(pqueue_push(&q, &a, PRIO_LOW) == 0);
    CHECK(pthread_create(&t, NULL, push_thread, &j) == 0);
    usleep(100 * 1000);
    CHECK(atomic_load(&j.returned) == 0);        /* blocked, queue is full */
    CHECK(pqueue_pop(&q) == &a);                 /* frees a slot */
    pthread_join(t, NULL);
    CHECK(j.rc == 0);
    CHECK(pqueue_pop(&q) == &b);
    pqueue_close(&q);
    pqueue_destroy(&q);
}

static void test_close_wakes_blocked_producer(void) {
    int a = 1, b = 2;
    pthread_t t;
    PushJob j = { &b, PRIO_HIGH, 99, 0 };
    CHECK(pqueue_init(&q, 1) == 0);
    CHECK(pqueue_push(&q, &a, PRIO_LOW) == 0);
    CHECK(pthread_create(&t, NULL, push_thread, &j) == 0);
    usleep(100 * 1000);
    pqueue_close(&q);
    pthread_join(t, NULL);
    CHECK(j.rc == -1);                           /* rejected, caller keeps b */
    CHECK(pqueue_pop(&q) == &a);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_destroy(&q);
}

typedef struct { double cpu; void *got; } SleepJob;

static void *sleeper_pop(void *arg) {
    SleepJob *s = arg;
    double t0 = cpu_ms();
    s->got = pqueue_pop(&q);
    s->cpu = cpu_ms() - t0;
    return NULL;
}

static void test_pop_does_not_spin(void) {       /* bonus: no busy waiting */
    int x = 1;
    pthread_t t;
    SleepJob s = { -1, NULL };
    CHECK(pqueue_init(&q, 4) == 0);
    CHECK(pthread_create(&t, NULL, sleeper_pop, &s) == 0);
    usleep(150 * 1000);
    CHECK(pqueue_push(&q, &x, PRIO_NORMAL) == 0);
    pthread_join(t, NULL);
    CHECK(s.got == &x);
    CHECK(s.cpu < 20.0);
    pqueue_close(&q);
    pqueue_destroy(&q);
}

/* ================= data-structure integrity ================= */

/* Swap-remove bugs show up as lost or duplicated items. */
static void test_fill_drain_cycles(void) {
    enum { CAP = 5, ROUNDS = 200 };
    static int ids[ROUNDS * CAP];
    unsigned seed = 12345;
    int next = 0;
    CHECK(pqueue_init(&q, CAP) == 0);
    for (int r = 0; r < ROUNDS; r++) {
        int n = 1 + (int)(rand_r(&seed) % CAP), base = next;
        int seen[CAP] = {0};
        for (int i = 0; i < n; i++) {
            ids[next] = next;
            CHECK(pqueue_push(&q, &ids[next], (int)(rand_r(&seed) % 3)) == 0);
            next++;
        }
        for (int i = 0; i < n; i++) {
            int *p = pqueue_pop(&q);
            CHECK(p != NULL);
            CHECK(*p >= base && *p < base + n);
            CHECK(!seen[*p - base]);             /* no duplicates */
            seen[*p - base] = 1;
        }
    }
    pqueue_close(&q);
    CHECK(pqueue_pop(&q) == NULL);
    pqueue_destroy(&q);
}

/* ================= concurrency ================= */

#define PRODUCERS     4
#define CONSUMERS     4
#define PER_PRODUCER  10000
#define TOTAL         (PRODUCERS * PER_PRODUCER)

static atomic_int seen_tab[TOTAL];

static void *producer(void *arg) {
    int id = (int)(intptr_t)arg;
    unsigned seed = (unsigned)id * 7919u + 1;
    for (int i = 0; i < PER_PRODUCER; i++) {
        int *p = malloc(sizeof *p);
        CHECK(p != NULL);
        *p = id * PER_PRODUCER + i;
        CHECK(pqueue_push(&q, p, (int)(rand_r(&seed) % 3)) == 0);
    }
    return NULL;
}

static void *consumer(void *arg) {
    (void)arg;
    int *p;
    while ((p = pqueue_pop(&q)) != NULL) {
        atomic_fetch_add(&seen_tab[*p], 1);
        free(p);
    }
    return NULL;
}

static void test_stress_exactly_once(void) {
    pthread_t p[PRODUCERS], c[CONSUMERS];
    CHECK(pqueue_init(&q, 8) == 0);              /* tiny: lots of blocking */
    for (int i = 0; i < CONSUMERS; i++)
        CHECK(pthread_create(&c[i], NULL, consumer, NULL) == 0);
    for (int i = 0; i < PRODUCERS; i++)
        CHECK(pthread_create(&p[i], NULL, producer, (void *)(intptr_t)i) == 0);
    for (int i = 0; i < PRODUCERS; i++)
        pthread_join(p[i], NULL);
    pqueue_close(&q);
    for (int i = 0; i < CONSUMERS; i++)
        pthread_join(c[i], NULL);
    for (int i = 0; i < TOTAL; i++)
        CHECK(atomic_load(&seen_tab[i]) == 1);
    pqueue_destroy(&q);
}

int main(void) {
    alarm(120);                                  /* a hang = failure */

    RUN(test_init_bad_args);
    RUN(test_push_rejects_bad_input);

    RUN(test_strict_priority);
    RUN(test_fifo_within_priority);

    RUN(test_starvation_bound_trickle);
    RUN(test_starvation_bound_burst);

    RUN(test_drain_after_close_in_order);
    RUN(test_close_wakes_consumers);
    RUN(test_push_blocks_when_full_then_proceeds);
    RUN(test_close_wakes_blocked_producer);
    RUN(test_pop_does_not_spin);

    RUN(test_fill_drain_cycles);
    RUN(test_stress_exactly_once);

    puts("ALL pqueue tests passed");
    return 0;
}