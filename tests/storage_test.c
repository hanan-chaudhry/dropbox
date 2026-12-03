/* Build: gcc $F -o storage_test tests/storage_test.c src/storage.c
 * Run one test:  ./storage_test test_basic
 * Creates ./storage_test_dir (removed at the start of each test). */
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "storage.h"

#define ROOT "storage_test_dir"

static int failures;
static const char *only;                       /* optional test-name filter */
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
                      failures++; return; } } while (0)

static void run(const char *name, void (*fn)(void)) {
    if (only != NULL && strcmp(only, name) != 0) return;
    int before = failures;
    fn();
    if (failures == before) printf("PASS %s\n", name);
}

/* ---------- helpers ---------- */
static int fresh(Storage *s) {
    if (system("rm -rf " ROOT) != 0) return -1;
    return storage_init(s, ROOT);
}

/* What is really on disk for a user. */
static int disk_stats(const char *user, size_t *files, size_t *bytes, size_t *tmps) {
    char dir[300], path[600];
    snprintf(dir, sizeof dir, ROOT "/%s", user);
    DIR *d = opendir(dir);
    *files = *bytes = *tmps = 0;
    if (d == NULL) return 0;                       /* no dir = nothing on disk */
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (e->d_name[0] == '~') { (*tmps)++; continue; }
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0) { closedir(d); return -1; }
        (*files)++;
        *bytes += (size_t)st.st_size;
    }
    closedir(d);
    return 0;
}

/* What LIST says for a user. */
static int list_stats(Storage *s, const char *user, size_t *n, size_t *bytes) {
    char *out = NULL; size_t len = 0, cnt = 0, seen = 0;
    if (storage_list(s, user, &out, &len, &cnt) != ST_OK || out == NULL) return -1;
    *n = cnt; *bytes = 0;
    char *p = out; char name[64]; size_t sz; int consumed;
    while (*p && sscanf(p, "%63s %zu%n", name, &sz, &consumed) == 2) {
        *bytes += sz; seen++;
        p += consumed;
        while (*p == '\n') p++;
    }
    free(out);
    return seen == cnt ? 0 : -1;
}

/* THE invariant: LIST == disk == quota counter, no temp files left. */
static int consistent(Storage *s, const char *user) {
    size_t lf, lb, df, db, dt;
    if (list_stats(s, user, &lf, &lb) != 0) { printf("  list parse failed\n"); return 0; }
    if (disk_stats(user, &df, &db, &dt) != 0) { printf("  disk scan failed\n"); return 0; }
    size_t used = storage_used(s, user);
    if (lf != df || lb != db || used != db || dt != 0 || db > USER_QUOTA_BYTES) {
        printf("  %s: list=%zu/%zu disk=%zu/%zu used=%zu tmp=%zu\n", user, lf, lb, df, db, used, dt);
        return 0;
    }
    return 1;
}

static char *make_buf(size_t len, char fill) {
    char *b = malloc(len);
    if (b != NULL) memset(b, fill, len);
    return b;
}

/* ---------- single-threaded ---------- */
static void test_basic(void) {
    Storage s; char *out = NULL; size_t n = 0;
    char *d = make_buf(100, 'x');
    CHECK(d != NULL);
    CHECK(fresh(&s) == 0);
    int st = (int)storage_upload(&s, "alice", "a.txt", d, 100);
    CHECK((TaskStatus)st == ST_OK);
    st = (int)storage_download(&s, "alice", "a.txt", &out, &n);
    CHECK((TaskStatus)st == ST_OK);
    CHECK(n == 100 && memcmp(out, d, 100) == 0);
    free(out);
    CHECK(storage_used(&s, "alice") == 100);
    CHECK(consistent(&s, "alice"));
    CHECK(storage_delete(&s, "alice", "a.txt") == ST_OK);
    CHECK(storage_download(&s, "alice", "a.txt", &out, &n) == ST_NOTFOUND);
    CHECK(storage_delete(&s, "alice", "a.txt") == ST_NOTFOUND);
    CHECK(storage_used(&s, "alice") == 0);
    CHECK(consistent(&s, "alice"));
    free(d);
    storage_destroy(&s);
}

static void test_errors(void) {
    Storage s; char *out = NULL; size_t n = 0;
    char big_name[80];
    char *d = make_buf(MAX_FILE_BYTES + 1, 'x');
    CHECK(d != NULL);
    CHECK(fresh(&s) == 0);
    memset(big_name, 'a', 64); big_name[64] = '\0';

    CHECK(storage_upload(&s, "alice", "dup", d, 10) == ST_OK);
    CHECK(storage_upload(&s, "alice", "dup", d, 10) == ST_EXISTS);
    CHECK(storage_upload(&s, "alice", "zero", d, 0) == ST_SIZE);
    CHECK(storage_upload(&s, "alice", "huge", d, MAX_FILE_BYTES + 1) == ST_SIZE);
    CHECK(storage_upload(&s, "alice", "../x", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "alice", "a/b", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "alice", "..", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "alice", ".", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "alice", "", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "alice", "~x", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "alice", "a b", d, 10) == ST_BADNAME);
    int st = (int)storage_upload(&s, "alice", big_name, d, 10);
    CHECK((TaskStatus)st == ST_BADNAME);
    CHECK(storage_upload(&s, "../evil", "f", d, 10) == ST_BADNAME);
    CHECK(storage_upload(&s, "al", "f", d, 10) == ST_BADNAME);
    CHECK(storage_download(&s, "alice", "../x", &out, &n) == ST_BADNAME);
    CHECK(storage_delete(&s, "alice", "a/b") == ST_BADNAME);
    CHECK(storage_download(&s, "nobody", "f", &out, &n) == ST_NOTFOUND);
    CHECK(storage_used(&s, "alice") == 10);          /* only "dup" got in */
    CHECK(consistent(&s, "alice"));
    free(d);
    storage_destroy(&s);
}

static void test_quota_exact(void) {
    Storage s;
    char *d = make_buf(MAX_FILE_BYTES, 'q');
    char name[16];
    CHECK(d != NULL);
    CHECK(fresh(&s) == 0);
    size_t fit = USER_QUOTA_BYTES / MAX_FILE_BYTES;   /* 4 with 1 MB / 256 KB */
    for (size_t i = 0; i < fit; i++) {
        snprintf(name, sizeof name, "big%zu", i);
        CHECK(storage_upload(&s, "alice", name, d, MAX_FILE_BYTES) == ST_OK);
    }
    /* quota is an exact multiple of the file max, so even 1 more byte must fail */
    CHECK(storage_upload(&s, "alice", "onemore", d, 1) == ST_QUOTA);
    CHECK(consistent(&s, "alice"));
    CHECK(storage_delete(&s, "alice", "big0") == ST_OK);
    CHECK(storage_upload(&s, "alice", "again", d, MAX_FILE_BYTES) == ST_OK);   /* freed space reusable */
    CHECK(consistent(&s, "alice"));
    free(d);
    storage_destroy(&s);
}

static void test_rebuild_after_restart(void) {
    Storage s; char *out = NULL; size_t n = 0;
    char *d = make_buf(500, 'r');
    FILE *f;
    CHECK(d != NULL);
    CHECK(fresh(&s) == 0);
    CHECK(storage_upload(&s, "alice", "one", d, 500) == ST_OK);
    CHECK(storage_upload(&s, "alice", "two", d, 300) == ST_OK);
    CHECK(storage_upload(&s, "bobby", "three", d, 200) == ST_OK);
    storage_destroy(&s);

    f = fopen(ROOT "/alice/~stale", "w");                 /* simulated crash leftover */
    CHECK(f != NULL);
    fputs("junk", f);
    CHECK(fclose(f) == 0);

    CHECK(storage_init(&s, ROOT) == 0);                    /* NOT fresh() */
    CHECK(storage_used(&s, "alice") == 800);
    CHECK(storage_used(&s, "bobby") == 200);
    CHECK(consistent(&s, "alice"));                        /* includes tmp == 0 */
    CHECK(consistent(&s, "bobby"));
    CHECK(storage_download(&s, "alice", "one", &out, &n) == ST_OK);
    CHECK(n == 500 && memcmp(out, d, 500) == 0);
    free(out);
    free(d);
    storage_destroy(&s);
}

static void test_destroy_safety(void) {
    Storage s;
    storage_destroy(NULL);
    CHECK(fresh(&s) == 0);
    storage_destroy(&s);
}

/* ---------- multi-threaded ---------- */
static Storage gs;
static atomic_int go, n_ok, n_exists, n_quota, n_other, n_bad;
static void wait_go(void) { while (!atomic_load(&go)) sched_yield(); }
static void reset_counters(void) {
    atomic_store(&go, 0); atomic_store(&n_ok, 0); atomic_store(&n_exists, 0);
    atomic_store(&n_quota, 0); atomic_store(&n_other, 0); atomic_store(&n_bad, 0);
}
static void count(TaskStatus st) {
    if (st == ST_OK) atomic_fetch_add(&n_ok, 1);
    else if (st == ST_EXISTS) atomic_fetch_add(&n_exists, 1);
    else if (st == ST_QUOTA) atomic_fetch_add(&n_quota, 1);
    else atomic_fetch_add(&n_other, 1);
}

/* QUOTA RACE: many threads, distinct names, one user. Exactly the uploads that
 * fit may succeed. A non-atomic check-then-reserve lets too many through. */
#define QSZ 100000
static void *quota_thread(void *arg) {
    char name[16];
    snprintf(name, sizeof name, "f%d", (int)(intptr_t)arg);
    char *b = make_buf(QSZ, 'q');
    if (b == NULL) { atomic_fetch_add(&n_bad, 1); return NULL; }
    wait_go();
    count(storage_upload(&gs, "alice", name, b, QSZ));
    free(b);
    return NULL;
}

static void test_quota_race(void) {
    enum { NT = 16 };
    pthread_t t[NT];
    reset_counters();
    CHECK(fresh(&gs) == 0);
    for (int i = 0; i < NT; i++) CHECK(pthread_create(&t[i], NULL, quota_thread, (void *)(intptr_t)i) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    int fit = (int)(USER_QUOTA_BYTES / QSZ);              /* 10 */
    CHECK(atomic_load(&n_bad) == 0);
    CHECK(atomic_load(&n_ok) == fit);
    CHECK(atomic_load(&n_quota) == NT - fit);
    CHECK(atomic_load(&n_other) == 0);
    CHECK(storage_used(&gs, "alice") == (size_t)fit * QSZ);
    CHECK(consistent(&gs, "alice"));
    storage_destroy(&gs);
}

/* SAME-NAME RACE: exactly one upload of a name may win. */
static void *same_name_thread(void *arg) {
    char *b = make_buf(2000, (char)('a' + (int)(intptr_t)arg));
    if (b == NULL) { atomic_fetch_add(&n_bad, 1); return NULL; }
    wait_go();
    count(storage_upload(&gs, "alice", "shared", b, 2000));
    free(b);
    return NULL;
}

static void test_same_name_race(void) {
    enum { NT = 16 };
    pthread_t t[NT];
    reset_counters();
    CHECK(fresh(&gs) == 0);
    for (int i = 0; i < NT; i++) CHECK(pthread_create(&t[i], NULL, same_name_thread, (void *)(intptr_t)i) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    CHECK(atomic_load(&n_bad) == 0);
    CHECK(atomic_load(&n_ok) == 1);
    CHECK(atomic_load(&n_exists) == NT - 1);
    CHECK(atomic_load(&n_other) == 0);
    CHECK(storage_used(&gs, "alice") == 2000);
    CHECK(consistent(&gs, "alice"));
    storage_destroy(&gs);
}

/* HAMMER: 6 sessions of ONE user on 5 shared names. Every file's content is a
 * function of its fill byte (len = 1000 + k*37, all bytes 'A'+k), so any torn
 * or mixed download is detected. */
static void *hammer_thread(void *arg) {
    unsigned seed = (unsigned)(intptr_t)arg * 2654435761u + 1u;
    wait_go();
    for (int i = 0; i < 400; i++) {
        seed = seed * 1103515245u + 12345u;
        unsigned r = seed >> 8;
        char name[16];
        snprintf(name, sizeof name, "n%u", r % 5u);
        switch ((r >> 4) % 4u) {
        case 0: {
            int k = (int)((r >> 8) % 26u);
            size_t len = 1000 + (size_t)k * 37;
            char *d = make_buf(len, (char)('A' + k));
            if (d == NULL) { atomic_fetch_add(&n_bad, 1); break; }
            TaskStatus st = storage_upload(&gs, "alice", name, d, len);
            if (st != ST_OK && st != ST_EXISTS) atomic_fetch_add(&n_bad, 1);
            free(d);
            break;
        }
        case 1: {
            char *out = NULL; size_t n = 0;
            TaskStatus st = storage_download(&gs, "alice", name, &out, &n);
            if (st == ST_OK) {
                int k = (out != NULL && n > 0) ? out[0] - 'A' : -1;
                int good = (k >= 0 && k < 26 && n == 1000 + (size_t)k * 37);
                for (size_t j = 0; good && j < n; j++)
                    if (out[j] != out[0]) good = 0;
                if (!good) atomic_fetch_add(&n_bad, 1);
                free(out);
            } else if (st != ST_NOTFOUND) {
                atomic_fetch_add(&n_bad, 1);
            }
            break;
        }
        case 2: {
            TaskStatus st = storage_delete(&gs, "alice", name);
            if (st != ST_OK && st != ST_NOTFOUND) atomic_fetch_add(&n_bad, 1);
            break;
        }
        default: {
            size_t nf, nb;
            if (list_stats(&gs, "alice", &nf, &nb) != 0) atomic_fetch_add(&n_bad, 1);
            break;
        }
        }
    }
    return NULL;
}

static void test_same_user_hammer(void) {
    enum { NT = 6 };
    pthread_t t[NT];
    reset_counters();
    CHECK(fresh(&gs) == 0);
    for (int i = 0; i < NT; i++) CHECK(pthread_create(&t[i], NULL, hammer_thread, (void *)(intptr_t)(i + 1)) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    CHECK(atomic_load(&n_bad) == 0);
    CHECK(consistent(&gs, "alice"));                 /* LIST, disk, quota all agree */
    storage_destroy(&gs);
}

/* MANY USERS at once: creation of UserStores races on the table (the
 * rdlock -> wrlock -> re-check path). Each user ends with exactly its own data. */
static void *user_thread(void *arg) {
    int id = (int)(intptr_t)arg;
    char user[16], name[16];
    snprintf(user, sizeof user, "user%d", id);
    char *b = make_buf(5000, 'u');
    if (b == NULL) { atomic_fetch_add(&n_bad, 1); return NULL; }
    wait_go();
    for (int i = 0; i < 20; i++) {
        snprintf(name, sizeof name, "f%d", i);
        if (storage_upload(&gs, user, name, b, 5000) != ST_OK) atomic_fetch_add(&n_bad, 1);
    }
    for (int i = 0; i < 20; i += 2) {
        snprintf(name, sizeof name, "f%d", i);
        if (storage_delete(&gs, user, name) != ST_OK) atomic_fetch_add(&n_bad, 1);
    }
    free(b);
    return NULL;
}

static void test_many_users(void) {
    enum { NT = 8 };
    pthread_t t[NT];
    char user[16];
    reset_counters();
    CHECK(fresh(&gs) == 0);
    for (int i = 0; i < NT; i++) CHECK(pthread_create(&t[i], NULL, user_thread, (void *)(intptr_t)i) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    CHECK(atomic_load(&n_bad) == 0);
    for (int i = 0; i < NT; i++) {
        snprintf(user, sizeof user, "user%d", i);
        CHECK(storage_used(&gs, user) == 10 * 5000);
        CHECK(consistent(&gs, user));
    }
    storage_destroy(&gs);
}

int main(int argc, char **argv) {
    only = (argc > 1) ? argv[1] : NULL;
    run("test_basic", test_basic);
    run("test_errors", test_errors);
    run("test_quota_exact", test_quota_exact);
    run("test_rebuild_after_restart", test_rebuild_after_restart);
    run("test_destroy_safety", test_destroy_safety);
    run("test_quota_race", test_quota_race);
    run("test_same_name_race", test_same_name_race);
    run("test_same_user_hammer", test_same_user_hammer);
    run("test_many_users", test_many_users);
    if (system("rm -rf " ROOT) != 0) printf("warning: cleanup failed\n");
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    printf("ALL PASSED\n");
    return 0;
}