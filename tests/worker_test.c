/* Build:
 *   F="-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude"
 *   gcc $F -o worker_test tests/worker_test.c src/worker.c src/storage.c \
 *          src/pqueue.c src/task.c src/queue.c
 * Run:  timeout 120 ./worker_test [test_name]
 */
#include "worker.h"
#include"storage.h"
#include"pqueue.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ROOT     "worker_test_dir"
#define NWORKERS 4

static atomic_int failures;

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
    atomic_fetch_add(&failures, 1); } } while (0)

typedef struct {
    PQueue    q;
    Storage   st;
    WorkerCtx ctx;
    pthread_t w[NWORKERS];
    int       nw;
} Env;

static void env_init(Env *e)
{
    if (system("rm -rf " ROOT) != 0) { fprintf(stderr, "rm failed\n"); abort(); }
    if (storage_init(&e->st, ROOT) != 0) { fprintf(stderr, "storage_init failed\n"); abort(); }
    if (pqueue_init(&e->q, 64) != 0)     { fprintf(stderr, "pqueue_init failed\n"); abort(); }
    e->ctx.tasks = &e->q;
    e->ctx.storage = &e->st;
    e->nw = 0;
}

static void env_start_workers(Env *e, int n)
{
    for (int i = 0; i < n; i++) {
        if (pthread_create(&e->w[i], NULL, worker_main, &e->ctx) != 0) {
            fprintf(stderr, "pthread_create failed\n"); abort();
        }
        e->nw++;
    }
}

/* close the queue, join the workers. Safe to call twice. */
static void env_stop_workers(Env *e)
{
    pqueue_close(&e->q);
    for (int i = 0; i < e->nw; i++) pthread_join(e->w[i], NULL);
    e->nw = 0;
}

static void env_down(Env *e)
{
    env_stop_workers(e);
    pqueue_destroy(&e->q);
    storage_destroy(&e->st);
}

static Task *make_task(Command c, const char *user, const char *file,
                       const char *payload, size_t plen)
{
    char *copy = NULL;
    if (plen > 0) {
        copy = malloc(plen);
        if (copy == NULL) abort();
        memcpy(copy, payload, plen);
    }
    Task *t = task_create(c, user, file, copy, plen);
    if (t == NULL) { fprintf(stderr, "task_create failed\n"); abort(); }
    t->priority = (c == CMD_LIST || c == CMD_DELETE) ? PRIO_HIGH : PRIO_NORMAL;
    return t;
}

/* through the real queue and real worker threads */
static Task *request(Env *e, Command c, const char *user, const char *file,
                     const char *payload, size_t plen)
{
    Task *t = make_task(c, user, file, payload, plen);
    if (pqueue_push(&e->q, t, t->priority) != 0) {
        fprintf(stderr, "pqueue_push failed\n"); abort();
    }
    task_wait(t);
    return t;
}

/* no threads: call the worker function directly, then wait (returns at once) */
static Task *direct(Env *e, Command c, const char *user, const char *file,
                    const char *payload, size_t plen)
{
    Task *t = make_task(c, user, file, payload, plen);
    worker_execute(&e->st, t);
    task_wait(t);
    return t;
}

static size_t count_lines(const Task *t)
{
    size_t n = 0;
    for (size_t i = 0; i < t->result_len; i++)
        if (t->result[i] == '\n') n++;
    return n;
}

/* deterministic binary content that differs per (uid, i); includes NUL bytes */
static size_t fill(char *buf, int uid, int i)
{
    size_t len = 50 + (size_t)((i * 37 + uid * 11) % 400);
    for (size_t k = 0; k < len; k++)
        buf[k] = (char)((uid * 31 + i * 17 + (int)k) & 0xFF);
    return len;
}

/* ---------- 1. every command, no threads ---------- */
static void test_execute_direct(void)
{
    Env e; env_init(&e);
    char d[100]; memset(d, 'x', sizeof d);
    Task *t;

    t = direct(&e, CMD_UPLOAD, "alice", "a.txt", d, 100);
    CHECK(t->status == ST_OK); task_destroy(t);

    t = direct(&e, CMD_UPLOAD, "alice", "a.txt", d, 100);
    CHECK(t->status == ST_EXISTS); task_destroy(t);

    t = direct(&e, CMD_UPLOAD, "alice", "../x", d, 100);
    CHECK(t->status == ST_BADNAME); task_destroy(t);

    t = direct(&e, CMD_UPLOAD, "alice", "empty", NULL, 0);
    CHECK(t->status == ST_SIZE); task_destroy(t);

    t = direct(&e, CMD_DOWNLOAD, "alice", "a.txt", NULL, 0);
    CHECK(t->status == ST_OK);
    CHECK(t->result_len == 100 && t->result != NULL && memcmp(t->result, d, 100) == 0);
    task_destroy(t);

    t = direct(&e, CMD_LIST, "alice", NULL, NULL, 0);
    CHECK(t->status == ST_OK);
    CHECK(t->result_len == strlen("a.txt 100\n") &&
          memcmp(t->result, "a.txt 100\n", t->result_len) == 0);
    CHECK(count_lines(t) == 1);
    task_destroy(t);

    t = direct(&e, CMD_LIST, "nobody", NULL, NULL, 0);
    CHECK(t->status == ST_OK && t->result_len == 0);
    task_destroy(t);

    t = direct(&e, CMD_DELETE, "alice", "a.txt", NULL, 0);
    CHECK(t->status == ST_OK); task_destroy(t);

    t = direct(&e, CMD_DOWNLOAD, "alice", "a.txt", NULL, 0);
    CHECK(t->status == ST_NOTFOUND && t->result == NULL); task_destroy(t);

    t = direct(&e, CMD_DELETE, "alice", "a.txt", NULL, 0);
    CHECK(t->status == ST_NOTFOUND); task_destroy(t);

    /* a command the worker doesn't know must still complete the task */
    t = make_task(CMD_LIST, "alice", NULL, NULL, 0);
    t->cmd = (Command)99;
    worker_execute(&e.st, t);
    task_wait(t);
    CHECK(t->status == ST_IOERR);
    task_destroy(t);

    env_down(&e);
}

/* ---------- 2. workers exit when the queue closes while idle ---------- */
static void test_idle_workers_exit(void)
{
    Env e; env_init(&e);
    env_start_workers(&e, NWORKERS);
    usleep(100000);              /* let them all block in pqueue_pop */
    env_stop_workers(&e);        /* hangs (-> timeout) if close doesn't wake them */
    env_down(&e);
}

/* ---------- 3. tasks queued before close are all completed ---------- */
static void test_drain_on_close(void)
{
    enum { K = 20 };
    Env e; env_init(&e);
    Task *ts[K];
    char d[10]; memset(d, 'd', sizeof d);

    for (int i = 0; i < K; i++) {
        char name[16]; snprintf(name, sizeof name, "d%d", i);
        ts[i] = make_task(CMD_UPLOAD, "drain", name, d, sizeof d);
        if (pqueue_push(&e.q, ts[i], ts[i]->priority) != 0) abort();
    }
    pqueue_close(&e.q);                    /* close FIRST, then start workers */
    env_start_workers(&e, 2);
    env_stop_workers(&e);                  /* joins; close again must be harmless */

    for (int i = 0; i < K; i++) {
        task_wait(ts[i]);                  /* hangs (-> timeout) if one was dropped */
        CHECK(ts[i]->status == ST_OK);
        task_destroy(ts[i]);
    }
    CHECK(storage_used(&e.st, "drain") == K * sizeof d);
    env_down(&e);
}

/* ---------- 4. many clients, one user each: no mixed-up answers ---------- */
typedef struct { Env *e; int id; int iters; size_t expect_used, expect_files; } ClientArg;

static void *client_main(void *p)
{
    ClientArg *a = p;
    char user[16], name[16], buf[512];
    snprintf(user, sizeof user, "user%02d", a->id);
    size_t live = 0, used = 0;

    for (int i = 0; i < a->iters; i++) {
        snprintf(name, sizeof name, "f%d", i);
        size_t len = fill(buf, a->id, i);

        Task *t = request(a->e, CMD_UPLOAD, user, name, buf, len);
        CHECK(t->status == ST_OK); task_destroy(t);
        live++; used += len;

        t = request(a->e, CMD_DOWNLOAD, user, name, NULL, 0);
        CHECK(t->status == ST_OK);
        CHECK(t->result_len == len && t->result != NULL && memcmp(t->result, buf, len) == 0);
        task_destroy(t);

        t = request(a->e, CMD_LIST, user, NULL, NULL, 0);
        CHECK(t->status == ST_OK && count_lines(t) == live);
        task_destroy(t);

        if (i % 2 == 1) {
            t = request(a->e, CMD_DELETE, user, name, NULL, 0);
            CHECK(t->status == ST_OK); task_destroy(t);
            live--; used -= len;
            t = request(a->e, CMD_DOWNLOAD, user, name, NULL, 0);
            CHECK(t->status == ST_NOTFOUND); task_destroy(t);
        }
    }
    a->expect_used = used; a->expect_files = live;
    return NULL;
}

static void test_pool_many_users(void)
{
    enum { C = 8 };
    Env e; env_init(&e);
    env_start_workers(&e, NWORKERS);
    pthread_t th[C]; ClientArg ca[C];
    for (int i = 0; i < C; i++) {
        ca[i] = (ClientArg){ .e = &e, .id = i, .iters = 30 };
        if (pthread_create(&th[i], NULL, client_main, &ca[i]) != 0) abort();
    }
    for (int i = 0; i < C; i++) pthread_join(th[i], NULL);

    for (int i = 0; i < C; i++) {
        char user[16]; snprintf(user, sizeof user, "user%02d", i);
        CHECK(storage_used(&e.st, user) == ca[i].expect_used);
        Task *t = request(&e, CMD_LIST, user, NULL, NULL, 0);
        CHECK(count_lines(t) == ca[i].expect_files);
        task_destroy(t);
    }
    env_down(&e);
}

/* ---------- 5. many clients, ONE user ---------- */
static atomic_int n_ok, n_exists;
typedef struct { Env *e; int id; } SharedArg;

static void *shared_main(void *p)
{
    SharedArg *a = p;
    char buf[100], name[16];
    memset(buf, 'A' + a->id, sizeof buf);

    Task *t = request(a->e, CMD_UPLOAD, "shared", "common", buf, sizeof buf);
    CHECK(t->status == ST_OK || t->status == ST_EXISTS);
    if (t->status == ST_OK) atomic_fetch_add(&n_ok, 1);
    else if (t->status == ST_EXISTS) atomic_fetch_add(&n_exists, 1);
    task_destroy(t);

    snprintf(name, sizeof name, "mine%d", a->id);
    t = request(a->e, CMD_UPLOAD, "shared", name, buf, sizeof buf);
    CHECK(t->status == ST_OK); task_destroy(t);

    t = request(a->e, CMD_DOWNLOAD, "shared", name, NULL, 0);
    CHECK(t->status == ST_OK && t->result_len == sizeof buf &&
          memcmp(t->result, buf, sizeof buf) == 0);
    task_destroy(t);
    return NULL;
}

static void test_same_user_many_clients(void)
{
    enum { T = 6 };
    Env e; env_init(&e);
    env_start_workers(&e, NWORKERS);
    atomic_store(&n_ok, 0); atomic_store(&n_exists, 0);
    pthread_t th[T]; SharedArg sa[T];
    for (int i = 0; i < T; i++) {
        sa[i] = (SharedArg){ .e = &e, .id = i };
        if (pthread_create(&th[i], NULL, shared_main, &sa[i]) != 0) abort();
    }
    for (int i = 0; i < T; i++) pthread_join(th[i], NULL);

    CHECK(atomic_load(&n_ok) == 1);
    CHECK(atomic_load(&n_exists) == T - 1);

    Task *t = request(&e, CMD_LIST, "shared", NULL, NULL, 0);
    CHECK(count_lines(t) == 1 + T);
    task_destroy(t);

    t = request(&e, CMD_DOWNLOAD, "shared", "common", NULL, 0);   /* not torn */
    CHECK(t->status == ST_OK && t->result_len == 100);
    for (size_t k = 1; t->status == ST_OK && k < t->result_len; k++)
        CHECK(t->result[k] == t->result[0]);
    task_destroy(t);

    CHECK(storage_used(&e.st, "shared") == 100 * (1 + T));
    env_down(&e);
}

int main(void)
{
    static const struct { const char *name; void (*fn)(void); } tests[] = {
        { "test_execute_direct",         test_execute_direct },
        { "test_idle_workers_exit",      test_idle_workers_exit },
        { "test_drain_on_close",         test_drain_on_close },
        { "test_pool_many_users",        test_pool_many_users },
        { "test_same_user_many_clients", test_same_user_many_clients },
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int before = atomic_load(&failures);
        tests[i].fn();
        printf("%s %s\n", atomic_load(&failures) == before ? "PASS" : "FAIL", tests[i].name);
    }
    int f = atomic_load(&failures);
    if (f) {
        printf("%d FAILED\n", f);
        return 1;
    }
    printf("ALL PASSED\n");
    return 0;
}