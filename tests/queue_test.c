/* Standalone test for the Queue. Not part of the server build. */
#include "queue.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define PRODUCERS     4
#define CONSUMERS     4
#define PER_PRODUCER  10000
#define TOTAL         (PRODUCERS * PER_PRODUCER)

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); } } while (0)

static Queue q;
static atomic_int seen[TOTAL];

static void *producer(void *arg) {
    int id = (int)(intptr_t)arg;
    for (int i = 0; i < PER_PRODUCER; i++) {
        int *p = malloc(sizeof *p);
        CHECK(p != NULL);
        *p = id * PER_PRODUCER + i;
        CHECK(queue_push(&q, p) == 0);
    }
    return NULL;
}

static void *consumer(void *arg) {
    (void)arg;
    int *p;
    while ((p = queue_pop(&q)) != NULL) {
        atomic_fetch_add(&seen[*p], 1);
        free(p);
    }
    return NULL;
}

static void *blocked_pusher(void *arg) {
    static int x = 42;
    return (void *)(intptr_t)queue_push(arg, &x);
}

/* 1. many producers/consumers, tiny queue => lots of blocking.
 *    Every item must arrive exactly once. */
static void test_stress(void) {
    pthread_t p[PRODUCERS], c[CONSUMERS];
    CHECK(queue_init(&q, 8) == 0);
    for (int i = 0; i < CONSUMERS; i++)
        CHECK(pthread_create(&c[i], NULL, consumer, NULL) == 0);
    for (int i = 0; i < PRODUCERS; i++)
        CHECK(pthread_create(&p[i], NULL, producer, (void *)(intptr_t)i) == 0);
    for (int i = 0; i < PRODUCERS; i++)
        pthread_join(p[i], NULL);
    queue_close(&q);                       /* consumers drain, then see NULL */
    for (int i = 0; i < CONSUMERS; i++)
        pthread_join(c[i], NULL);
    for (int i = 0; i < TOTAL; i++)
        CHECK(atomic_load(&seen[i]) == 1);
    queue_destroy(&q);
    puts("PASS stress (exactly-once delivery)");
}

/* 2. close() must wake consumers blocked on an empty queue.
 *    (If it doesn't, this test hangs.) */
static void test_close_wakes_consumers(void) {
    pthread_t c[CONSUMERS];
    CHECK(queue_init(&q, 4) == 0);
    for (int i = 0; i < CONSUMERS; i++)
        CHECK(pthread_create(&c[i], NULL, consumer, NULL) == 0);
    usleep(100 * 1000);                    /* let them block in pop */
    queue_close(&q);
    for (int i = 0; i < CONSUMERS; i++)
        pthread_join(c[i], NULL);
    CHECK(queue_pop(&q) == NULL);
    queue_destroy(&q);
    puts("PASS close wakes blocked consumers");
}

/* 3. close() must wake a producer blocked on a full queue, push must fail
 *    afterwards, and already-queued items must still be drainable. */
static void test_close_wakes_producers(void) {
    static int a = 1, b = 2;
    pthread_t t;
    void *ret;
    CHECK(queue_init(&q, 2) == 0);
    CHECK(queue_push(&q, &a) == 0);
    CHECK(queue_push(&q, &b) == 0);                /* now full */
    CHECK(pthread_create(&t, NULL, blocked_pusher, &q) == 0);
    usleep(100 * 1000);                            /* let it block in push */
    queue_close(&q);
    pthread_join(t, &ret);
    CHECK((intptr_t)ret == -1);                    /* woken, rejected */
    CHECK(queue_push(&q, &a) == -1);               /* closed => reject */
    CHECK(queue_pop(&q) == &a);                    /* FIFO, drained after close */
    CHECK(queue_pop(&q) == &b);
    CHECK(queue_pop(&q) == NULL);                  /* closed + empty */
    queue_close(&q);                               /* idempotent */
    queue_destroy(&q);
    puts("PASS close wakes blocked producers, drains, rejects push");
}

int main(void) {
    test_stress();
    test_close_wakes_consumers();
    test_close_wakes_producers();
    return 0;
}