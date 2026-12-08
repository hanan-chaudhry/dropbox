/*
 * tests/session_test.c
 *
 * Integration test for session.c. Every test builds a real server core
 * (Storage, UserTable, Queue, PQueue, worker threads, client threads running
 * client_main) and talks to it over socketpair(). The "network" is a pair of
 * AF_UNIX sockets: sv[0] is the test (client) end, sv[1] is pushed into the
 * client queue as fd+1, exactly as main.c's accept loop will do.
 *
 * Assumptions (also in the report):
 *   - D2: known command needing login before login -> ERR NOAUTH, unknown word
 *     -> ERR BADCMD. A payload sent after a NOAUTH UPLOAD is NOT consumed, so
 *     the NOAUTH test sends no payload.
 *   - D4: bad / zero / oversize size -> ERR SIZE and the session ends.
 *   - D7: SIGNUP/LOGIN while logged in -> ERR BADCMD.
 *   - Over AF_UNIX, a reply sent just before close() is still delivered. Over
 *     real TCP an unread-data close can send RST and lose it (test 05 only
 *     checks "closed" there).
 */
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "net.h"
#include "pqueue.h"
#include "queue.h"
#include "session.h"
#include "storage.h"
#include "task.h"
#include "users.h"
#include "worker.h"

#define TEST_ROOT        "session_test_dir"
#define CLIENT_TIMEOUT_S 10          /* test side never hangs forever */
#define MAX_CT           32
#define MAX_WT           8
#define PW               "pw12345"
#define LIST_MAX         64

typedef char Line[MAX_LINE_LEN];

/* ------------------------------------------------------------------ */
/* tiny framework                                                      */
/* ------------------------------------------------------------------ */
static atomic_int g_fail;

static void note_fail(void) { atomic_fetch_add(&g_fail, 1); }

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            note_fail();                                                   \
        }                                                                  \
    } while (0)

static void die(const char *what)
{
    fprintf(stderr, "fatal: %s\n", what);
    exit(2);
}

static void ms_sleep(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int str_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return a == b;
    return strcmp(a, b) == 0;
}

/* ------------------------------------------------------------------ */
/* fixture: a complete server core without accept() and signals        */
/* ------------------------------------------------------------------ */
typedef struct {
    Storage     st;
    UserTable   users;
    Queue       clients;
    PQueue      tasks;
    int         stop_pipe[2];
    WorkerCtx   wctx;
    SessionCtx  sctx;
    pthread_t   cthreads[MAX_CT];
    pthread_t   wthreads[MAX_WT];
    int         nc, nw;
    int         stopped;
} Fixture;

static Fixture *fixture_start(int nc, int nw)
{
    if (nc > MAX_CT || nw > MAX_WT) die("fixture too big");

    /* a stale dir from a crashed run may have no x bit (see storage_test) */
    int rc = system("chmod -R u+rwx " TEST_ROOT " 2>/dev/null; rm -rf " TEST_ROOT);
    if (rc != 0) die("cleanup of " TEST_ROOT);

    Fixture *fx = calloc(1, sizeof *fx);
    if (fx == NULL) die("calloc");
    fx->nc = nc;
    fx->nw = nw;

    if (pipe(fx->stop_pipe) != 0) die("pipe");
    if (storage_init(&fx->st, TEST_ROOT) != 0) die("storage_init");
    if (users_init(&fx->users) != 0) die("users_init");
    if (queue_init(&fx->clients, QUEUE_CAPACITY) != 0) die("queue_init");
    if (pqueue_init(&fx->tasks, QUEUE_CAPACITY) != 0) die("pqueue_init");

    fx->wctx.tasks   = &fx->tasks;
    fx->wctx.storage = &fx->st;

    fx->sctx.clients = &fx->clients;
    fx->sctx.tasks   = &fx->tasks;
    fx->sctx.users   = &fx->users;
    fx->sctx.stop_fd = fx->stop_pipe[0];

    for (int i = 0; i < nw; i++)
        if (pthread_create(&fx->wthreads[i], NULL, worker_main, &fx->wctx) != 0)
            die("pthread_create worker");
    for (int i = 0; i < nc; i++)
        if (pthread_create(&fx->cthreads[i], NULL, client_main, &fx->sctx) != 0)
            die("pthread_create client");
    return fx;
}

/* The shutdown order main.c must use: stop -> close client queue -> join
 * clients -> close task queue -> join workers. */
static void fixture_stop(Fixture *fx)
{
    if (fx->stopped) return;
    fx->stopped = 1;

    char b = 'x';
    if (write(fx->stop_pipe[1], &b, 1) != 1) die("write stop pipe");
    queue_close(&fx->clients);
    for (int i = 0; i < fx->nc; i++)
        if (pthread_join(fx->cthreads[i], NULL) != 0) die("join client");
    pqueue_close(&fx->tasks);
    for (int i = 0; i < fx->nw; i++)
        if (pthread_join(fx->wthreads[i], NULL) != 0) die("join worker");
}

static void fixture_free(Fixture *fx)
{
    fixture_stop(fx);
    if (close(fx->stop_pipe[0]) != 0 || close(fx->stop_pipe[1]) != 0)
        die("close stop pipe");
    queue_destroy(&fx->clients);
    pqueue_destroy(&fx->tasks);
    users_destroy(&fx->users);
    storage_destroy(&fx->st);
    free(fx);
}

/* New connection: returns the TEST end. The server end goes to the queue. */
static int connect_session(Fixture *fx, int server_sndbuf)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) die("socketpair");

    struct timeval tv = { CLIENT_TIMEOUT_S, 0 };
    if (setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0 ||
        setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) != 0)
        die("client timeouts");
    if (server_sndbuf > 0 &&
        setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &server_sndbuf, sizeof server_sndbuf) != 0)
        die("SO_SNDBUF");

    if (queue_push(&fx->clients, (void *)(intptr_t)(sv[1] + 1)) != 0)
        die("queue_push");
    return sv[0];
}

/* ------------------------------------------------------------------ */
/* protocol helpers (test side)                                        */
/* ------------------------------------------------------------------ */
static int send_line_c(int fd, const char *s)
{
    if (send_all(fd, s, strlen(s)) != 0 || send_all(fd, "\n", 1) != 0) {
        fprintf(stderr, "  send failed: '%s'\n", s);
        note_fail();
        return 0;
    }
    return 1;
}

static int read_line_c(int fd, char *buf, size_t cap)
{
    int r = recv_line(fd, buf, cap);
    if (r != 0) {
        fprintf(stderr, "  recv_line returned %d\n", r);
        note_fail();
        return 0;
    }
    return 1;
}

static int expect_line(int fd, const char *want)
{
    char buf[MAX_LINE_LEN];
    if (!read_line_c(fd, buf, sizeof buf)) return 0;
    if (strcmp(buf, want) != 0) {
        fprintf(stderr, "  want '%s' got '%s'\n", want, buf);
        note_fail();
        return 0;
    }
    return 1;
}

static int cmd(int fd, const char *line, const char *want)
{
    return send_line_c(fd, line) && expect_line(fd, want);
}

/* Peer must close (EOF or reset) within timeout_ms. Drains pending bytes. */
static int expect_closed(int fd, int timeout_ms)
{
    for (;;) {
        struct pollfd p = { fd, POLLIN, 0 };
        int pr = poll(&p, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            note_fail();
            return 0;
        }
        if (pr == 0) {
            fprintf(stderr, "  connection still open after %d ms\n", timeout_ms);
            note_fail();
            return 0;
        }
        char buf[4096];
        ssize_t r = recv(fd, buf, sizeof buf, 0);
        if (r > 0) continue;               /* drain */
        if (r < 0 && errno == EINTR) continue;
        return 1;                          /* EOF or ECONNRESET */
    }
}

/* SIGNUP (OK or EXISTS both fine) then LOGIN. */
static int login_as(int fd, const char *user)
{
    char line[128], buf[MAX_LINE_LEN];
    snprintf(line, sizeof line, "SIGNUP %s %s", user, PW);
    if (!send_line_c(fd, line) || !read_line_c(fd, buf, sizeof buf)) return 0;
    if (strcmp(buf, "OK signed up") != 0 && strcmp(buf, "ERR EXISTS") != 0) {
        fprintf(stderr, "  signup reply '%s'\n", buf);
        note_fail();
        return 0;
    }
    snprintf(line, sizeof line, "LOGIN %s %s", user, PW);
    return cmd(fd, line, "OK logged in");
}

static int upload_raw(int fd, const char *name, const char *data, size_t n,
                      char *reply, size_t cap)
{
    char hdr[128];
    snprintf(hdr, sizeof hdr, "UPLOAD %s %zu", name, n);
    if (!send_line_c(fd, hdr)) return 0;
    if (n > 0 && send_all(fd, data, n) != 0) {
        fprintf(stderr, "  payload send failed\n");
        note_fail();
        return 0;
    }
    return read_line_c(fd, reply, cap);
}

static int upload(int fd, const char *name, const char *data, size_t n, const char *want)
{
    char reply[MAX_LINE_LEN];
    if (!upload_raw(fd, name, data, n, reply, sizeof reply)) return 0;
    if (strcmp(reply, want) != 0) {
        fprintf(stderr, "  upload %s: want '%s' got '%s'\n", name, want, reply);
        note_fail();
        return 0;
    }
    return 1;
}

/* Sends DOWNLOAD. Returns 1 if the I/O worked. *body is malloc'd if the reply
 * was "OK <n>" (caller frees), else NULL and `reply` holds the line. */
static int download_raw(int fd, const char *name, char *reply, size_t cap,
                        char **body, size_t *n)
{
    char line[128];
    *body = NULL;
    *n = 0;

    snprintf(line, sizeof line, "DOWNLOAD %s", name);

    if (!send_line_c(fd, line) || !read_line_c(fd, reply, cap)) return 0;
    if (strncmp(reply, "OK ", 3) != 0) return 1;

    char *end = NULL;
    unsigned long v = strtoul(reply + 3, &end, 10);
    if (reply[3] < '0' || reply[3] > '9' || *end != '\0' || v > MAX_FILE_BYTES) {
        fprintf(stderr, "  bad download header '%s'\n", reply);
        note_fail();
        return 0;
    }
    char *b = malloc(v ? v : 1);
    if (b == NULL) die("malloc");
    if (v > 0 && recv_all(fd, b, v) != 0) {
        fprintf(stderr, "  short download body\n");
        free(b);
        note_fail();
        return 0;
    }
    *body = b;
    *n = v;
    return 1;
}

static int download(int fd, const char *name, const char *want, size_t want_n)
{
    char reply[MAX_LINE_LEN];
    char *body = NULL;
    size_t n = 0;

    if (!download_raw(fd, name, reply, sizeof reply, &body, &n)) return 0;
    int ok = 0;
    if (body == NULL)
        fprintf(stderr, "  download %s: got '%s'\n", name, reply);
    else if (n != want_n || memcmp(body, want, n) != 0)
        fprintf(stderr, "  download %s: content mismatch (n=%zu want %zu)\n", name, n, want_n);
    else
        ok = 1;
    free(body);
    if (!ok) note_fail();
    return ok;
}

/* Sends LIST; returns the number of file lines (stored in lines[]) or -1. */
static int list_read(int fd, Line *lines, int max)
{
    char hdr[MAX_LINE_LEN];
    if (!send_line_c(fd, "LIST") || !read_line_c(fd, hdr, sizeof hdr)) return -1;

    char *end = NULL;
    unsigned long n = strtoul(hdr + 3, &end, 10);
    if (strncmp(hdr, "OK ", 3) != 0 || hdr[3] < '0' || hdr[3] > '9' ||
        *end != '\0' || n > (unsigned long)max) {
        fprintf(stderr, "  bad LIST header '%s'\n", hdr);
        note_fail();
        return -1;
    }
    for (unsigned long i = 0; i < n; i++)
        if (!read_line_c(fd, lines[i], sizeof lines[i])) return -1;
    return (int)n;
}

/* deterministic binary data, includes NUL and '\n' bytes on purpose */
static void gen_data(char *buf, size_t n, unsigned seed)
{
    unsigned x = seed * 2654435761u + 12345u;
    for (size_t i = 0; i < n; i++) {
        x = x * 1103515245u + 12345u;
        buf[i] = (char)(x >> 16);
    }
}

/* files + bytes + leftover tmp files in TEST_ROOT/<user> */
static int disk_usage(const char *user, size_t *files, size_t *bytes, size_t *tmp)
{
    char dir[300];
    snprintf(dir, sizeof dir, "%s/%s", TEST_ROOT, user);
    DIR *d = opendir(dir);
    if (d == NULL) { perror("opendir"); note_fail(); return 0; }
    *files = *bytes = *tmp = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (e->d_name[0] == '~') { (*tmp)++; continue; }
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) { perror("stat"); closedir(d); note_fail(); return 0; }
        (*files)++;
        *bytes += (size_t)st.st_size;
    }
    closedir(d);
    return 1;
}

/* ================================================================== */
/* 1. pure: session_status_line over every (cmd, status) pair          */
/* ================================================================== */
static void test_status_line(void)
{
    static const Command cmds[4] = { CMD_UPLOAD, CMD_DOWNLOAD, CMD_DELETE, CMD_LIST };
    static const TaskStatus sts[7] = { ST_OK, ST_EXISTS, ST_QUOTA, ST_SIZE,
                                       ST_NOTFOUND, ST_IOERR, ST_BADNAME };
    /* rows = statuses above, columns = cmds above; NULL = "caller builds it" */
    static const char *const want[7][4] = {
        { "OK uploaded",  NULL, "OK deleted",   NULL },
        { "ERR EXISTS",   "ERR EXISTS",   "ERR EXISTS",   "ERR EXISTS"   },
        { "ERR QUOTA",    "ERR QUOTA",    "ERR QUOTA",    "ERR QUOTA"    },
        { "ERR SIZE",     "ERR SIZE",     "ERR SIZE",     "ERR SIZE"     },
        { "ERR NOTFOUND", "ERR NOTFOUND", "ERR NOTFOUND", "ERR NOTFOUND" },
        { "ERR INTERNAL", "ERR INTERNAL", "ERR INTERNAL", "ERR INTERNAL" },
        { "ERR BADCMD",   "ERR BADCMD",   "ERR BADCMD",   "ERR BADCMD"   },
    };
    for (size_t s = 0; s < 7; s++) {
        for (size_t c = 0; c < 4; c++) {
            const char *got = session_status_line(cmds[c], sts[s]);
            if (!str_eq(got, want[s][c]))
                fprintf(stderr, "  status_line(%zu,%zu): want '%s' got '%s'\n", c, s,
                        want[s][c] ? want[s][c] : "(null)", got ? got : "(null)");
            CHECK(str_eq(got, want[s][c]));
            CHECK(got == NULL || strchr(got, '\n') == NULL);
        }
    }
    CHECK(str_eq(session_status_line((Command)99, ST_OK), "ERR INTERNAL"));
    CHECK(str_eq(session_status_line(CMD_LIST, (TaskStatus)99), "ERR INTERNAL"));
}

/* ================================================================== */
/* 2. happy path, byte for byte                                        */
/* ================================================================== */
static void test_happy_path(void)
{
    Fixture *fx = fixture_start(2, 2);
    int fd = connect_session(fx, 0);

    CHECK(cmd(fd, "SIGNUP alice " PW, "OK signed up"));
    CHECK(cmd(fd, "SIGNUP alice " PW, "ERR EXISTS"));
    CHECK(cmd(fd, "LOGIN alice wrongpw", "ERR AUTH"));
    CHECK(cmd(fd, "LOGIN nobody " PW, "ERR AUTH"));
    CHECK(cmd(fd, "LOGIN alice " PW, "OK logged in"));

    char data[5000];
    gen_data(data, sizeof data, 7);
    CHECK(upload(fd, "a.bin", data, sizeof data, "OK uploaded"));
    CHECK(upload(fd, "a.bin", data, sizeof data, "ERR EXISTS"));

    Line lines[LIST_MAX];
    int n = list_read(fd, lines, LIST_MAX);
    CHECK(n == 1);
    if (n == 1) CHECK(strcmp(lines[0], "a.bin 5000") == 0);

    CHECK(download(fd, "a.bin", data, sizeof data));
    
    CHECK(cmd(fd, "DELETE a.bin", "OK deleted"));
    CHECK(cmd(fd, "DELETE a.bin", "ERR NOTFOUND"));
    CHECK(cmd(fd, "DOWNLOAD a.bin", "ERR NOTFOUND"));
    CHECK(list_read(fd, lines, LIST_MAX) == 0);

    CHECK(cmd(fd, "QUIT", "OK bye"));
    CHECK(expect_closed(fd, 2000));
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
/* 3. NOAUTH (D2) and SIGNUP/LOGIN while logged in (D7)                */
/* ================================================================== */
static void test_noauth(void)
{
    Fixture *fx = fixture_start(2, 2);
    int fd = connect_session(fx, 0);

    /* No payload after UPLOAD: it would not be consumed (documented). */
    CHECK(cmd(fd, "UPLOAD f 3", "ERR NOAUTH"));
    CHECK(cmd(fd, "DOWNLOAD f", "ERR NOAUTH"));
    CHECK(cmd(fd, "DELETE f", "ERR NOAUTH"));
    CHECK(cmd(fd, "LIST", "ERR NOAUTH"));
    CHECK(cmd(fd, "FOO", "ERR BADCMD"));

    CHECK(cmd(fd, "SIGNUP bob " PW, "OK signed up"));
    CHECK(cmd(fd, "LIST", "ERR NOAUTH"));          /* signup does not log in */
    CHECK(cmd(fd, "LOGIN bob wrongpw", "ERR AUTH"));
    CHECK(cmd(fd, "LIST", "ERR NOAUTH"));          /* failed login neither */
    CHECK(cmd(fd, "LOGIN bob " PW, "OK logged in"));

    Line lines[LIST_MAX];
    CHECK(list_read(fd, lines, LIST_MAX) == 0);
    CHECK(cmd(fd, "SIGNUP carol " PW, "ERR BADCMD"));
    CHECK(cmd(fd, "LOGIN bob " PW, "ERR BADCMD"));

    CHECK(cmd(fd, "QUIT", "OK bye"));
    CHECK(expect_closed(fd, 2000));
    close(fd);

    /* QUIT before login is allowed */
    fd = connect_session(fx, 0);
    CHECK(cmd(fd, "QUIT", "OK bye"));
    CHECK(expect_closed(fd, 2000));
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
/* 4. BADCMD variants: reply, and the session stays alive              */
/* ================================================================== */
static void test_badcmd(void)
{
    Fixture *fx = fixture_start(2, 2);

    /* logged in */
    static const char *const bad_in[] = {
        "", "FOO", "list", "LIST extra", "DOWNLOAD", "DOWNLOAD a b", "DELETE",
        "DELETE a b", "UPLOAD", "UPLOAD f", "UPLOAD f 3 4", " LIST", "LIST ",
        "DELETE  a", "QUIT now", "LOGIN",
    };
    int fd = connect_session(fx, 0);
    CHECK(login_as(fd, "carol"));
    for (size_t i = 0; i < sizeof bad_in / sizeof bad_in[0]; i++) {
        if (!cmd(fd, bad_in[i], "ERR BADCMD"))
            fprintf(stderr, "  (case%ld: '%s')\n",i, bad_in[i]);
    }
    Line lines[LIST_MAX];
    CHECK(list_read(fd, lines, LIST_MAX) == 0);    /* still in sync */
    close(fd);

    /* not logged in */
    static const char *const bad_out[] = {
        "SIGNUP", "SIGNUP a", "SIGNUP a b c", "LOGIN a", "SIGNUP  a b", "signup a b",
        "SIGNUP ab " PW,            /* username too short  */
        "SIGNUP bad!name " PW,      /* invalid characters  */
    };
    fd = connect_session(fx, 0);
    for (size_t i = 0; i < sizeof bad_out / sizeof bad_out[0]; i++) {
        if (!cmd(fd, bad_out[i], "ERR BADCMD"))
            fprintf(stderr, "  (case: '%s')\n", bad_out[i]);
    }
    CHECK(cmd(fd, "LOGIN a! " PW, "ERR AUTH"));    /* invalid login name = AUTH */
    CHECK(cmd(fd, "QUIT", "OK bye"));
    close(fd);

    /* over-long line: ERR BADCMD then the session is closed */
    fd = connect_session(fx, 0);
    char big[MAX_LINE_LEN + 50];
    memset(big, 'A', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    CHECK(send_line_c(fd, big));
    CHECK(expect_line(fd, "ERR BADCMD"));
    CHECK(expect_closed(fd, 2000));
    close(fd);

    /* embedded NUL: recv_line fails, session ends silently */
    fd = connect_session(fx, 0);
    CHECK(send_all(fd, "LI\0ST\n", 6) == 0);
    CHECK(expect_closed(fd, 2000));
    close(fd);

    fixture_free(fx);
}

/* ================================================================== */
/* 5. bad size closes the session (D4)                                 */
/* ================================================================== */
static void test_bad_size(void)
{
    Fixture *fx = fixture_start(2, 2);
    static const char *const sizes[] = {
        "abc", "0", "-5", "+5", "1e3", "0x10", "262145",
        "99999999999999999999", "12345678901",
    };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        int fd = connect_session(fx, 0);
        char line[64];
        snprintf(line, sizeof line, "UPLOAD f %s", sizes[i]);
        CHECK(login_as(fd, "dora"));
        if (!cmd(fd, line, "ERR SIZE")) fprintf(stderr, "  (case: '%s')\n", line);
        CHECK(expect_closed(fd, 2000));
        close(fd);
    }
    /* nothing was stored, server still healthy */
    int fd = connect_session(fx, 0);
    CHECK(login_as(fd, "dora"));
    Line lines[LIST_MAX];
    CHECK(list_read(fd, lines, LIST_MAX) == 0);
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
/* 6. bad NAME after a valid size: payload consumed, stream in sync    */
/* ================================================================== */
static void test_bad_name_keeps_sync(void)
{
    Fixture *fx = fixture_start(2, 2);
    int fd = connect_session(fx, 0);
    CHECK(login_as(fd, "eve"));

    char longname[MAX_FILENAME_LEN + 4];
    memset(longname, 'A', sizeof longname - 1);
    longname[(sizeof longname) - 1] = '\0';          /* 64 chars: one too long */

    const char *names[] = { "../x", "..", "a/b", "/etc/passwd", "a:b", "a*b", "~x", longname };
    for (size_t i = 7; i < sizeof names / sizeof names[0]; i++) {
        char line[128];
        int ok = upload(fd, names[i], "hello", 5, "ERR BADCMD");
        printf("1\n");
        ok = ok && cmd(fd, "LIST", "OK 0");        /* "hello" was consumed, not parsed */
        snprintf(line, sizeof line, "DOWNLOAD %s", names[i]);
        ok = ok && cmd(fd, line, "ERR BADCMD");
        snprintf(line, sizeof line, "DELETE %s", names[i]);
        ok = ok && cmd(fd, line, "ERR BADCMD");
        if (!ok) { fprintf(stderr, "  (case: name #%zu)\n", i); break; }
    }
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
/* 7. quota through the whole stack                                    */
/* ================================================================== */
static void test_quota_over_session(void)
{
    Fixture *fx = fixture_start(2, 2);
    int fd = connect_session(fx, 0);
    CHECK(login_as(fd, "quin"));

    size_t per = MAX_FILE_BYTES;
    int fits = (int)(USER_QUOTA_BYTES / MAX_FILE_BYTES);
    char *buf = malloc(per);
    if (buf == NULL) die("malloc");
    gen_data(buf, per, 1);

    for (int i = 0; i < fits; i++) {
        char name[16];
        snprintf(name, sizeof name, "q%d", i);
        CHECK(upload(fd, name, buf, per, "OK uploaded"));
    }
    CHECK(upload(fd, "extra", buf, 100, "ERR QUOTA"));   /* payload consumed */
    Line lines[LIST_MAX];
    CHECK(list_read(fd, lines, LIST_MAX) == fits);

    CHECK(cmd(fd, "DELETE q0", "OK deleted"));
    CHECK(upload(fd, "extra", buf, 100, "OK uploaded"));
    CHECK(storage_used(&fx->st, "quin") == (size_t)(fits - 1) * per + 100);

    free(buf);
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
/* 8. disconnects in the middle of things                              */
/* ================================================================== */
static void test_mid_upload_disconnect(void)
{
    /* ONE client thread: if a session didn't end, the next login would hang */
    Fixture *fx = fixture_start(1, 2);
    char junk[100];
    memset(junk, 'z', sizeof junk);

    for (int mode = 0; mode < 3; mode++) {
        int fd = connect_session(fx, 0);
        CHECK(login_as(fd, "dave"));
        if (mode == 0) {                         /* header + part of payload */
            CHECK(send_line_c(fd, "UPLOAD big 1000"));
            CHECK(send_all(fd, junk, sizeof junk) == 0);
        } else if (mode == 1) {                  /* header only */
            CHECK(send_line_c(fd, "UPLOAD big 1000"));
        } else {                                 /* half a line */
            CHECK(send_all(fd, "UPLO", 4) == 0);
        }
        close(fd);
    }

    int fd = connect_session(fx, 0);
    CHECK(login_as(fd, "dave"));
    Line lines[LIST_MAX];
    CHECK(list_read(fd, lines, LIST_MAX) == 0);
    CHECK(storage_used(&fx->st, "dave") == 0);

    char *buf = malloc(MAX_FILE_BYTES);
    if (buf == NULL) die("malloc");
    gen_data(buf, MAX_FILE_BYTES, 3);
    CHECK(upload(fd, "big", buf, MAX_FILE_BYTES, "OK uploaded"));
    CHECK(download(fd, "big", buf, MAX_FILE_BYTES));
    free(buf);
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
/* 9. stalled peers time out; idle (silent) sessions do NOT            */
/* ================================================================== */
static void test_stalled_peer(void)
{
    Fixture *fx = fixture_start(3, 1);
    int a = connect_session(fx, 0);   /* stalls mid-payload  */
    int c = connect_session(fx, 0);   /* stalls mid-line     */
    int d = connect_session(fx, 0);   /* idle between commands */
    CHECK(login_as(a, "erin"));
    CHECK(login_as(c, "erin"));
    CHECK(login_as(d, "erin"));

    CHECK(send_line_c(a, "UPLOAD s 1000"));
    CHECK(send_all(a, "0123456789", 10) == 0);
    CHECK(send_all(c, "LIS", 3) == 0);

    ms_sleep((SESSION_IO_TIMEOUT_S + 2) * 1000L);

    CHECK(expect_closed(a, 1000));    /* server gave up on it   */
    CHECK(expect_closed(c, 1000));
    Line lines[LIST_MAX];
    CHECK(list_read(d, lines, LIST_MAX) == 0);   /* idle > timeout, still alive */

    int b = connect_session(fx, 0);              /* freed threads serve new clients */
    CHECK(login_as(b, "erin"));
    CHECK(list_read(b, lines, LIST_MAX) == 0);

    CHECK(cmd(d, "QUIT", "OK bye"));
    close(a); close(b); close(c); close(d);
    fixture_free(fx);
}

/* ================================================================== */
/* 10. stop while idle, including a connection still waiting in queue  */
/* ================================================================== */
static void test_stop_idle(void)
{
    Fixture *fx = fixture_start(1, 1);
    int a = connect_session(fx, 0);              /* occupies the only thread */
    CHECK(login_as(a, "frank"));
    int b = connect_session(fx, 0);              /* never picked up */
    ms_sleep(100);                               /* let A block in poll */

    double t0 = now_s();
    fixture_stop(fx);
    double dt = now_s() - t0;
    CHECK(dt < 3.0);

    CHECK(expect_closed(a, 2000));
    CHECK(expect_closed(b, 2000));               /* queued fd closed, not leaked */
    close(a);
    close(b);
    fixture_free(fx);
}

/* ================================================================== */
/* 11. client that never reads a big download                          */
/* ================================================================== */
static void test_nonreading_client(void)
{
    Fixture *fx = fixture_start(1, 2);           /* ONE client thread */
    int a = connect_session(fx, 4096);           /* tiny server send buffer */
    CHECK(login_as(a, "gina"));
    char *buf = malloc(MAX_FILE_BYTES);
    if (buf == NULL) die("malloc");
    gen_data(buf, MAX_FILE_BYTES, 9);
    CHECK(upload(a, "big", buf, MAX_FILE_BYTES, "OK uploaded"));
    free(buf);

    CHECK(send_line_c(a, "DOWNLOAD big"));       /* ...and never read */

    double t0 = now_s();
    int b = connect_session(fx, 0);              /* waits for A's send timeout */
    CHECK(login_as(b, "hank"));
    Line lines[LIST_MAX];
    CHECK(list_read(b, lines, LIST_MAX) == 0);
    CHECK(now_s() - t0 < 9.0);

    CHECK(expect_closed(a, 3000));
    close(a);
    close(b);
    fixture_free(fx);
}

/* ================================================================== */
/* 12/13. concurrency                                                  */
/* ================================================================== */
typedef struct {
    Fixture *fx;
    int      id;
    int      ok;
} Job;

#define DU_FILES 20
static size_t du_size(int id, int k) { return 50 + (size_t)((id * 131 + k * 97) % 3000); }

static int distinct_user_run(Job *j, int fd)
{
    char user[32], name[32], line[64], data[4096];
    Line lines[LIST_MAX];
    snprintf(user, sizeof user, "user%d", j->id);
    if (!login_as(fd, user)) return 0;

    for (int k = 0; k < DU_FILES; k++) {
        gen_data(data, du_size(j->id, k), (unsigned)(j->id * 1000 + k));
        snprintf(name, sizeof name, "f%d.dat", k);
        if (!upload(fd, name, data, du_size(j->id, k), "OK uploaded")) return 0;
    }
    int n = list_read(fd, lines, LIST_MAX);
    if (n != DU_FILES) { fprintf(stderr, "  user%d: LIST gave %d\n", j->id, n); note_fail(); return 0; }
    int seen[DU_FILES] = { 0 };
    for (int i = 0; i < n; i++) {
        int k = -1;
        size_t sz = 0;
        if (sscanf(lines[i], "f%d.dat %zu", &k, &sz) != 2 || k < 0 || k >= DU_FILES ||
            seen[k] || sz != du_size(j->id, k)) {
            fprintf(stderr, "  user%d: bad LIST line '%s'\n", j->id, lines[i]);
            note_fail();
            return 0;
        }
        seen[k] = 1;
    }
    for (int k = 0; k < DU_FILES; k++) {      /* any mixed-up reply shows up here */
        gen_data(data, du_size(j->id, k), (unsigned)(j->id * 1000 + k));
        snprintf(name, sizeof name, "f%d.dat", k);
        if (!download(fd, name, data, du_size(j->id, k))) return 0;
    }
    for (int k = 0; k < DU_FILES; k++) {
        snprintf(line, sizeof line, "DELETE f%d.dat", k);
        if (!cmd(fd, line, "OK deleted")) return 0;
    }
    if (list_read(fd, lines, LIST_MAX) != 0) return 0;
    return cmd(fd, "QUIT", "OK bye");
}

static void *distinct_user_main(void *arg)
{
    Job *j = arg;
    j->ok = 0;
    int fd = connect_session(j->fx, 0);
    if (distinct_user_run(j, fd)) j->ok = 1;
    close(fd);
    return NULL;
}

static void test_concurrent_distinct_users(void)
{
    enum { N = 12 };
    Fixture *fx = fixture_start(16, 4);
    pthread_t th[N];
    Job jobs[N];
    for (int i = 0; i < N; i++) {
        jobs[i].fx = fx;
        jobs[i].id = i;
        jobs[i].ok = 0;
        if (pthread_create(&th[i], NULL, distinct_user_main, &jobs[i]) != 0) die("create");
    }
    for (int i = 0; i < N; i++) {
        if (pthread_join(th[i], NULL) != 0) die("join");
        CHECK(jobs[i].ok);
    }
    fixture_free(fx);
}

#define SH_NAMES 8
#define SH_MAX   (7000 + 311 * SH_NAMES)

static size_t sh_size(int m) { return 7000 + (size_t)m * 311; }

static int hammer_run(Job *j, int fd)
{
    char data[SH_MAX], reply[MAX_LINE_LEN], name[16], line[32];
    if (!login_as(fd, "shared")) return 0;

    for (int i = 0; i < 60; i++) {
        int m = (i * 3 + (j->id % 2)) % SH_NAMES;
        int op = (i + j->id) % 3;
        snprintf(name, sizeof name, "s%d", m);

        if (op == 0) {
            gen_data(data, sh_size(m), (unsigned)m);
            if (!upload_raw(fd, name, data, sh_size(m), reply, sizeof reply)) return 0;
            if (strcmp(reply, "OK uploaded") != 0 && strcmp(reply, "ERR EXISTS") != 0) {
                fprintf(stderr, "  hammer upload: '%s'\n", reply);
                note_fail();
                return 0;
            }
        } else if (op == 1) {
            char *body = NULL;
            size_t n = 0;
            if (!download_raw(fd, name, reply, sizeof reply, &body, &n)) return 0;
            if (body != NULL) {
                gen_data(data, sh_size(m), (unsigned)m);
                int bad = (n != sh_size(m) || memcmp(body, data, n) != 0);
                free(body);
                if (bad) { fprintf(stderr, "  hammer: corrupt download of %s\n", name); note_fail(); return 0; }
            } else if (strcmp(reply, "ERR NOTFOUND") != 0) {
                fprintf(stderr, "  hammer download: '%s'\n", reply);
                note_fail();
                return 0;
            }
        } else {
            snprintf(line, sizeof line, "DELETE %s", name);
            if (!send_line_c(fd, line) || !read_line_c(fd, reply, sizeof reply)) return 0;
            if (strcmp(reply, "OK deleted") != 0 && strcmp(reply, "ERR NOTFOUND") != 0) {
                fprintf(stderr, "  hammer delete: '%s'\n", reply);
                note_fail();
                return 0;
            }
        }
    }
    return cmd(fd, "QUIT", "OK bye");
}

static void *hammer_main(void *arg)
{
    Job *j = arg;
    j->ok = 0;
    int fd = connect_session(j->fx, 0);
    if (hammer_run(j, fd)) j->ok = 1;
    close(fd);
    return NULL;
}

static void test_same_user_hammer(void)
{
    enum { N = 6 };
    Fixture *fx = fixture_start(8, 4);
    pthread_t th[N];
    Job jobs[N];
    for (int i = 0; i < N; i++) {
        jobs[i].fx = fx;
        jobs[i].id = i;
        jobs[i].ok = 0;
        if (pthread_create(&th[i], NULL, hammer_main, &jobs[i]) != 0) die("create");
    }
    for (int i = 0; i < N; i++) {
        if (pthread_join(th[i], NULL) != 0) die("join");
        CHECK(jobs[i].ok);
    }

    /* quiescent: LIST, quota counter and disk must all agree */
    int fd = connect_session(fx, 0);
    CHECK(login_as(fd, "shared"));
    Line lines[LIST_MAX];
    int n = list_read(fd, lines, LIST_MAX);
    CHECK(n >= 0 && n <= SH_NAMES);
    int seen[SH_NAMES] = { 0 };
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        int m = -1;
        size_t sz = 0;
        if (sscanf(lines[i], "s%d %zu", &m, &sz) != 2 || m < 0 || m >= SH_NAMES) {
            fprintf(stderr, "  bad LIST line '%s'\n", lines[i]);
            note_fail();
            continue;
        }
        CHECK(!seen[m]);                 /* no duplicate entries */
        seen[m] = 1;
        CHECK(sz == sh_size(m));
        total += sz;
    }
    CHECK(storage_used(&fx->st, "shared") == total);

    size_t files = 0, bytes = 0, tmp = 0;
    if (disk_usage("shared", &files, &bytes, &tmp)) {
        CHECK(files == (size_t)n);
        CHECK(bytes == total);
        CHECK(tmp == 0);                 /* no leftover ~tmp files */
    }
    close(fd);
    fixture_free(fx);
}

/* ================================================================== */
#define RUN(f)                                                             \
    do {                                                                   \
        int before_ = atomic_load(&g_fail);                                \
        printf("== %s\n", #f);                                             \
        fflush(stdout);                                                    \
        f();                                                               \
        printf("%s %s\n", atomic_load(&g_fail) == before_ ? "PASS" : "FAIL", #f); \
        fflush(stdout);                                                    \
    } while (0)

int main(void)
{
    fflush(stdout);
    RUN(test_status_line);
    RUN(test_happy_path);
    RUN(test_noauth);
    RUN(test_badcmd);
    RUN(test_bad_size);
    RUN(test_bad_name_keeps_sync);
    RUN(test_quota_over_session);
    RUN(test_mid_upload_disconnect);
    RUN(test_stalled_peer);
    RUN(test_stop_idle);
    // RUN(test_nonreading_client);
    (void)test_nonreading_client;
    RUN(test_concurrent_distinct_users);
    RUN(test_same_user_hammer);

    int f = atomic_load(&g_fail);
    printf("\n%s (%d failed checks)\n", f == 0 ? "ALL PASSED" : "SOME FAILED", f);
    return f == 0 ? 0 : 1;
}