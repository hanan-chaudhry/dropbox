/* Standalone test for task.c (uses queue.c as the Task Queue).
 * Not part of the server build. */
#include "../include/task.h"
#include "../include/queue.h"

#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); } } while (0)

#define RUN(fn) do { fn(); puts("PASS " #fn); } while (0)

static char *dup_bytes(const void *src, size_t n) {
    char *p = malloc(n ? n : 1);
    CHECK(p != NULL);
    memcpy(p, src, n);
    return p;
}

static double cpu_ms(void) {                 /* CPU time of the calling thread */
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* ================= task_create / task_destroy ================= */

static void test_create_basic(void) {
    char *pl = dup_bytes("hello", 5);
    Task *t = task_create(CMD_UPLOAD, "alice", "notes.txt", pl, 5);
    CHECK(t != NULL);
    CHECK(t->cmd == CMD_UPLOAD);
    CHECK(strcmp(t->user, "alice") == 0);
    CHECK(strcmp(t->filename, "notes.txt") == 0);
    CHECK(t->payload == pl);                  /* ownership taken, not copied */
    CHECK(t->payload_len == 5);
    CHECK(t->done == 0);
    CHECK(t->status == ST_OK);
    CHECK(t->result == NULL && t->result_len == 0);
    CHECK(t->priority == PRIO_NORMAL);
    task_destroy(t);                          /* frees pl: valgrind checks */
}

static void test_create_list_no_filename_no_payload(void) {
    Task *t = task_create(CMD_LIST, "bob", NULL, NULL, 0);
    CHECK(t != NULL);
    CHECK(t->filename[0] == '\0');
    CHECK(t->payload == NULL && t->payload_len == 0);
    task_destroy(t);
}

static void test_create_rejects_bad_args(void) {
    char u31[32], u32[33], f63[64], f64[65];
    char *pl = dup_bytes("x", 1);
    memset(u31, 'u', 31); u31[31] = '\0';
    memset(u32, 'u', 32); u32[32] = '\0';
    memset(f63, 'f', 63); f63[63] = '\0';
    memset(f64, 'f', 64); f64[64] = '\0';

    errno = 0; CHECK(task_create(CMD_UPLOAD, NULL, "a.txt", pl, 1) == NULL);
    CHECK(errno == EINVAL);
    errno = 0; CHECK(task_create(CMD_UPLOAD, u32, "a.txt", pl, 1) == NULL);
    CHECK(errno == EINVAL);                   /* rejected, NOT truncated */
    errno = 0; CHECK(task_create(CMD_UPLOAD, "alice", f64, pl, 1) == NULL);
    CHECK(errno == EINVAL);
    errno = 0; CHECK(task_create(CMD_UPLOAD, "alice", "a.txt", NULL, 1) == NULL);
    CHECK(errno == EINVAL);
    free(pl);          /* on failure the caller kept ownership: free ONCE
                          (a double free here = task_create wrongly freed it) */
    Task *t = task_create(CMD_LIST, u31, f63, NULL, 0);   /* exact limits fit */
    if(t == NULL) perror("error");
    CHECK(t != NULL);
    CHECK(strlen(t->user) == 31);
    CHECK(strlen(t->filename) == 63);
    task_destroy(t);
}

static void test_destroy_null_and_uncompleted(void) {
    task_destroy(NULL);                       /* must not crash */

    /* The "queue_push failed" path: never pushed, never completed. */
    char *pl = dup_bytes("abc", 3);
    Task *t = task_create(CMD_UPLOAD, "alice", "a.txt", pl, 3);
    CHECK(t != NULL);
    task_destroy(t);                          /* frees payload, no result */
}

static void test_destroy_frees_result(void) {
    char *pl  = dup_bytes("abc", 3);
    char *res = dup_bytes("OK 3\n", 5);
    Task *t = task_create(CMD_DOWNLOAD, "alice", "a.txt", pl, 3);
    CHECK(t != NULL);
    task_complete(t, ST_OK, res, 5);
    task_wait(t);
    task_destroy(t);                          /* frees payload AND result */
}

/* ================= completion / waiting (Problem 1) ================= */

static void test_complete_before_wait(void) {      /* the lost-wakeup case */
    Task *t = task_create(CMD_LIST, "bob", NULL, NULL, 0);
    char *res = dup_bytes("OK 0\n", 5);
    CHECK(t != NULL);
    task_complete(t, ST_OK, res, 5);
    task_wait(t);                   /* must return at once (alarm = hang) */
    CHECK(t->status == ST_OK);
    CHECK(t->result == res && t->result_len == 5);
    task_wait(t);                   /* waiting again is harmless */
    task_destroy(t);
}

typedef struct {
    Task *t;
    atomic_int returned;
    double cpu_ms;
} Waiter;

static void *waiter_thread(void *arg) {
    Waiter *w = arg;
    double t0 = cpu_ms();
    task_wait(w->t);
    w->cpu_ms = cpu_ms() - t0;
    atomic_store(&w->returned, 1);
    return NULL;
}

static void test_wait_blocks_until_complete(void) {   /* client waits first */
    Waiter w;
    pthread_t th;
    char *res = dup_bytes("OK bye\n", 7);
    w.t = task_create(CMD_DELETE, "bob", "x.txt", NULL, 0);
    CHECK(w.t != NULL);
    atomic_init(&w.returned, 0);
    w.cpu_ms = -1;
    CHECK(pthread_create(&th, NULL, waiter_thread, &w) == 0);

    usleep(150 * 1000);
    CHECK(atomic_load(&w.returned) == 0);     /* still blocked: no result yet */

    task_complete(w.t, ST_NOTFOUND, res, 7);
    CHECK(pthread_join(th, NULL) == 0);
    CHECK(atomic_load(&w.returned) == 1);
    CHECK(w.cpu_ms < 20.0);                   /* it slept, it did not spin */
    CHECK(w.t->status == ST_NOTFOUND);
    CHECK(w.t->result_len == 7 && memcmp(w.t->result, "OK bye\n", 7) == 0);
    task_destroy(w.t);
}

static void test_worker_failure_still_completes(void) {
    /* Worker could not malloc a result: it must still complete the task. */
    Task *t = task_create(CMD_DOWNLOAD, "bob", "a.txt", NULL, 0);
    CHECK(t != NULL);
    task_complete(t, ST_IOERR, NULL, 0);
    task_wait(t);
    CHECK(t->status == ST_IOERR);
    CHECK(t->result == NULL && t->result_len == 0);
    task_destroy(t);
}

/* ================= pool: every result reaches the right client ========= */

#define CLIENTS     16
#define PER_CLIENT  200

static Queue tq;
static atomic_long worker_done;

/* Worker: derives the result from the payload id, so a task completed with
 * another task's data is detected. Never touches the Task after complete. */
static void *worker(void *arg) {
    (void)arg;
    Task *t;
    while ((t = queue_pop(&tq)) != NULL) {
        long id, v;
        CHECK(t->payload_len == sizeof id);
        memcpy(&id, t->payload, sizeof id);
        CHECK(atoi(t->user + 4) == (int)(id / PER_CLIENT));  /* "userN" */
        v = id * 3 + 1;
        char *res = dup_bytes(&v, sizeof v);
        if (id % 4 == 0)      sched_yield();  /* vary the interleaving so  */
        else if (id % 8 == 1) usleep(50);     /* both orders (worker first */
        atomic_fetch_add(&worker_done, 1);    /* / client first) happen    */
        task_complete(t, ST_OK, res, sizeof v);   /* LAST touch of t */
    }
    return NULL;
}

static void *client(void *arg) {
    int cid = (int)(intptr_t)arg;
    char user[MAX_USERNAME_LEN];
    snprintf(user, sizeof user, "user%d", cid);
    for (int i = 0; i < PER_CLIENT; i++) {
        long id = (long)cid * PER_CLIENT + i, v;
        char *pl = dup_bytes(&id, sizeof id);
        Task *t = task_create(CMD_UPLOAD, user, "f.txt", pl, sizeof id);
        CHECK(t != NULL);
        CHECK(queue_push(&tq, t) == 0);
        task_wait(t);
        CHECK(t->status == ST_OK);
        CHECK(t->result_len == sizeof v);
        memcpy(&v, t->result, sizeof v);
        CHECK(v == id * 3 + 1);               /* MY result, not another's */
        task_destroy(t);          /* immediately: races the worker's unlock;
                                     ASan/TSan catch a bad signal order */
    }
    return NULL;
}

static void test_pool_results_reach_right_client(void) {
    pthread_t w[4], c[CLIENTS];
    atomic_init(&worker_done, 0);
    CHECK(queue_init(&tq, 8) == 0);
    for (int i = 0; i < 4; i++)
        CHECK(pthread_create(&w[i], NULL, worker, NULL) == 0);
    for (int i = 0; i < CLIENTS; i++)
        CHECK(pthread_create(&c[i], NULL, client, (void *)(intptr_t)i) == 0);
    for (int i = 0; i < CLIENTS; i++)
        pthread_join(c[i], NULL);
    queue_close(&tq);
    for (int i = 0; i < 4; i++)
        pthread_join(w[i], NULL);
    CHECK(atomic_load(&worker_done) == CLIENTS * PER_CLIENT);  /* exactly once */
    queue_destroy(&tq);
}

/* ================= shutdown: queued tasks are still completed ========== */

#define QUEUED 20

static void test_queued_tasks_completed_after_close(void) {
    Task *t[QUEUED];
    pthread_t w[2];
    atomic_init(&worker_done, 0);
    CHECK(queue_init(&tq, QUEUED) == 0);
    for (long id = 0; id < QUEUED; id++) {    /* tasks wait in the queue ... */
        char *pl = dup_bytes(&id, sizeof id);
        t[id] = task_create(CMD_UPLOAD, "user0", "f.txt", pl, sizeof id);
        CHECK(t[id] != NULL);
        CHECK(queue_push(&tq, t[id]) == 0);
    }
    queue_close(&tq);                         /* ... queue closed before any
                                                 worker exists */
    for (int i = 0; i < 2; i++)
        CHECK(pthread_create(&w[i], NULL, worker, NULL) == 0);
    for (long id = 0; id < QUEUED; id++) {    /* nobody may wait forever */
        long v;
        task_wait(t[id]);
        CHECK(t[id]->status == ST_OK);
        memcpy(&v, t[id]->result, sizeof v);
        CHECK(v == id * 3 + 1);
        task_destroy(t[id]);
    }
    for (int i = 0; i < 2; i++)
        pthread_join(w[i], NULL);
    CHECK(atomic_load(&worker_done) == QUEUED);
    queue_destroy(&tq);
}

int main(void) {
    alarm(120);                               /* a hang = failure */

    RUN(test_create_basic);
    RUN(test_create_list_no_filename_no_payload);
    RUN(test_create_rejects_bad_args);
    RUN(test_destroy_null_and_uncompleted);
    RUN(test_destroy_frees_result);

    RUN(test_complete_before_wait);
    RUN(test_wait_blocks_until_complete);
    RUN(test_worker_failure_still_completes);

    RUN(test_pool_results_reach_right_client);
    RUN(test_queued_tasks_completed_after_close);

    puts("ALL task tests passed");
    return 0;
}