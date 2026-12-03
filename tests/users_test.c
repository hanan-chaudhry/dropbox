/* Build: gcc $F -o users_test tests/users_test.c src/users.c */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "users.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
                      failures++; return; } } while (0)

static void run(const char *name, void (*fn)(void)) {
    int before = failures;
    fn();
    if (failures == before) printf("PASS %s\n", name);
}

/* ---------- single-threaded ---------- */
static void test_basic(void) {
    UserTable t;
    CHECK(users_init(&t) == 0);
    CHECK(users_signup(&t, "alice", "pw1") == USERS_OK);
    CHECK(users_signup(&t, "alice", "other") == USERS_EXISTS);
    CHECK(users_login(&t, "alice", "pw1") == USERS_OK);
    CHECK(users_login(&t, "alice", "wrong") == USERS_AUTH);
    CHECK(users_login(&t, "alic", "pw1") == USERS_AUTH);      /* unknown user, same code */
    CHECK(users_login(&t, "bob", "pw1") == USERS_AUTH);
    CHECK(users_count(&t) == 1);
    users_destroy(&t);
}

static void test_validation(void) {
    UserTable t;
    char longname[64];
    CHECK(users_init(&t) == 0);
    memset(longname, 'a', 40); longname[40] = '\0';
    CHECK(users_signup(&t, "ab", "pw") == USERS_INVALID);      /* too short */
    CHECK(users_signup(&t, longname, "pw") == USERS_INVALID);  /* too long */
    CHECK(users_signup(&t, "al ice", "pw") == USERS_INVALID);
    CHECK(users_signup(&t, "al/ice", "pw") == USERS_INVALID);
    CHECK(users_signup(&t, "..", "pw") == USERS_INVALID);
    CHECK(users_signup(&t, "alice", "") == USERS_INVALID);
    CHECK(users_signup(&t, "alice", "has space") == USERS_INVALID);
    CHECK(users_signup(&t, NULL, "pw") == USERS_ERROR);
    CHECK(users_signup(&t, "alice", NULL) == USERS_ERROR);
    CHECK(users_count(&t) == 0);                               /* nothing got in */
    users_destroy(&t);
}

static void test_destroy_safety(void) {
    UserTable t;
    users_destroy(NULL);
    CHECK(users_init(&t) == 0);
    users_destroy(&t);
}

static void test_many_users_growth(void) {
    UserTable t;
    char n[32];
    CHECK(users_init(&t) == 0);
    for (int i = 0; i < 500; i++) {
        snprintf(n, sizeof n, "user%d", i);
        CHECK(users_signup(&t, n, "pw") == USERS_OK);
    }
    for (int i = 0; i < 500; i++) {
        snprintf(n, sizeof n, "user%d", i);
        CHECK(users_login(&t, n, "pw") == USERS_OK);
    }
    CHECK(users_count(&t) == 500);
    users_destroy(&t);
}

/* ---------- multi-threaded ---------- */
static UserTable ut;
static atomic_int go;
static atomic_int n_ok, n_exists, n_other, n_bad;

static void wait_go(void) { while (!atomic_load(&go)) sched_yield(); }

/* Many threads race to sign up the SAME name: exactly one may win. */
static void *signup_same(void *arg) {
    (void)arg;
    wait_go();
    UsersResult r = users_signup(&ut, "alice", "pw1");
    if (r == USERS_OK) atomic_fetch_add(&n_ok, 1);
    else if (r == USERS_EXISTS) atomic_fetch_add(&n_exists, 1);
    else atomic_fetch_add(&n_other, 1);
    return NULL;
}

static void test_concurrent_same_name(void) {
    enum { NT = 16 };
    pthread_t t[NT];
    atomic_store(&go, 0); atomic_store(&n_ok, 0);
    atomic_store(&n_exists, 0); atomic_store(&n_other, 0);
    CHECK(users_init(&ut) == 0);
    for (int i = 0; i < NT; i++) CHECK(pthread_create(&t[i], NULL, signup_same, NULL) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    CHECK(atomic_load(&n_ok) == 1);                  /* exactly one winner */
    CHECK(atomic_load(&n_exists) == NT - 1);
    CHECK(atomic_load(&n_other) == 0);
    CHECK(users_count(&ut) == 1);                    /* no duplicate rows */
    users_destroy(&ut);
}

/* Many threads sign up DIFFERENT names: nothing may be lost (realloc race). */
static void *signup_distinct(void *arg) {
    int id = (int)(intptr_t)arg;
    char n[32];
    wait_go();
    for (int i = 0; i < 100; i++) {
        snprintf(n, sizeof n, "u%dn%d", id, i);
        if (users_signup(&ut, n, "pw") != USERS_OK) atomic_fetch_add(&n_bad, 1);
    }
    return NULL;
}

static void test_concurrent_distinct(void) {
    enum { NT = 8 };
    pthread_t t[NT];
    char n[32];
    atomic_store(&go, 0); atomic_store(&n_bad, 0);
    CHECK(users_init(&ut) == 0);
    for (int i = 0; i < NT; i++)
        CHECK(pthread_create(&t[i], NULL, signup_distinct, (void *)(intptr_t)i) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    CHECK(atomic_load(&n_bad) == 0);
    CHECK(users_count(&ut) == (size_t)NT * 100);     /* no lost updates */
    for (int id = 0; id < NT; id++)
        for (int i = 0; i < 100; i++) {
            snprintf(n, sizeof n, "u%dn%d", id, i);
            CHECK(users_login(&ut, n, "pw") == USERS_OK);
        }
    users_destroy(&ut);
}

/* Readers log in while writers force realloc. A reader must NEVER fail,
 * and ASan/TSan must stay quiet (catches use-after-free of the old array). */
static void *login_loop(void *arg) {
    (void)arg;
    wait_go();
    for (int i = 0; i < 3000; i++)
        if (users_login(&ut, "alice", "pw1") != USERS_OK) atomic_fetch_add(&n_bad, 1);
    return NULL;
}

static void *signup_burst(void *arg) {
    int id = (int)(intptr_t)arg;
    char n[32];
    wait_go();
    for (int i = 0; i < 300; i++) {
        snprintf(n, sizeof n, "w%dn%d", id, i);
        if (users_signup(&ut, n, "pw") != USERS_OK) atomic_fetch_add(&n_bad, 1);
    }
    return NULL;
}

static void test_concurrent_login_during_growth(void) {
    pthread_t r[4], w[2];
    atomic_store(&go, 0); atomic_store(&n_bad, 0);
    CHECK(users_init(&ut) == 0);
    CHECK(users_signup(&ut, "alice", "pw1") == USERS_OK);
    for (int i = 0; i < 4; i++) CHECK(pthread_create(&r[i], NULL, login_loop, NULL) == 0);
    for (int i = 0; i < 2; i++)
        CHECK(pthread_create(&w[i], NULL, signup_burst, (void *)(intptr_t)i) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < 4; i++) pthread_join(r[i], NULL);
    for (int i = 0; i < 2; i++) pthread_join(w[i], NULL);
    CHECK(atomic_load(&n_bad) == 0);
    CHECK(users_count(&ut) == 601);
    users_destroy(&ut);
}

static void test_max_users(void) {
    UserTable t;
    char n[32];
    CHECK(users_init(&t) == 0);
    for (int i = 0; i < MAX_USERS; i++) {
        snprintf(n, sizeof n, "usr%d", i);
        CHECK(users_signup(&t, n, "pw") == USERS_OK);
    }
    CHECK(users_signup(&t, "usr0", "pw") == USERS_EXISTS);   /* EXISTS beats FULL */
    CHECK(users_login(&t, "usr0", "pw") == USERS_OK);        /* existing users unaffected */
    CHECK(users_count(&t) == MAX_USERS);
    users_destroy(&t);
}

/* 8 threads x 200 distinct names = 1600 attempts. Exactly MAX_USERS may win. */
static void* signup_overflow(void *arg) {
    int id = (int)(intptr_t)arg;
    char n[32];
    wait_go();
    for (int i = 0; i < 200; i++) {
        snprintf(n, sizeof n, "v%dn%d", id, i);
        UsersResult r = users_signup(&ut, n, "pw");
        if (r == USERS_OK)        atomic_fetch_add(&n_ok, 1);
        else if (r == USERS_FULL) atomic_fetch_add(&n_exists, 1);   /* "full" counter */
        else                      atomic_fetch_add(&n_other, 1);
    }
    return NULL;
}

static void test_concurrent_cap(void) {
    enum { NT = 8 };
    pthread_t t[NT];
    atomic_store(&go, 0); atomic_store(&n_ok, 0);
    atomic_store(&n_exists, 0); atomic_store(&n_other, 0);
    CHECK(users_init(&ut) == 0);
    for (int i = 0; i < NT; i++)
        CHECK(pthread_create(&t[i], NULL, signup_overflow, (void *)(intptr_t)i) == 0);
    atomic_store(&go, 1);
    for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
    printf("ok=%d full=%d other=%d lastother=%d count=%zu\n",
       atomic_load(&n_ok), atomic_load(&n_exists), atomic_load(&n_other),
       atomic_load(&n_bad), users_count(&ut));
    CHECK(atomic_load(&n_ok) == MAX_USERS);                  /* never over the cap */
    CHECK(atomic_load(&n_exists) == NT * 200 - MAX_USERS);
    CHECK(atomic_load(&n_other) == 0);
    CHECK(users_count(&ut) == MAX_USERS);
    users_destroy(&ut);
}
int main(void) {
    run("test_basic", test_basic);
    run("test_validation", test_validation);
    run("test_destroy_safety", test_destroy_safety);
    run("test_many_users_growth", test_many_users_growth);
    run("test_concurrent_same_name", test_concurrent_same_name);
    run("test_concurrent_distinct", test_concurrent_distinct);
    run("test_concurrent_login_during_growth", test_concurrent_login_during_growth);
    run("test_max_users", test_max_users);
    run("test_concurrent_cap", test_concurrent_cap);
    if (failures) { printf("%d FAILED\n", failures); return 1; }
    printf("ALL PASSED\n");
    return 0;
}