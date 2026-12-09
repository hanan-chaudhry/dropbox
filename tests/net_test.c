/* Standalone test for net.c. Not part of the server build.
 * Expected stderr noise: perror lines from the deliberate error cases. */
#include "net.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    exit(1); } } while (0)

#define RUN(fn) do { fn(); puts("PASS " #fn); } while (0)

#define BIG (1024 * 1024)

static void make_pair(int sv[2]) {
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
}

static void fill(unsigned char *p, size_t n) {
    for (size_t i = 0; i < n; i++) p[i] = (unsigned char)(i * 7 + 3);
}

static void feed(int fd, const char *s, size_t n) {
    CHECK(send(fd, s, n, MSG_NOSIGNAL) == (ssize_t)n);
}

/* ---- helper threads ---- */

/* Sends data in 1..chunk_max byte pieces with a delay in between. */
typedef struct {
    int fd; const unsigned char *data; size_t len;
    size_t chunk_max; int delay_us; int close_after;
} Feeder;

static void *feeder(void *arg) {
    Feeder *f = arg;
    size_t off = 0, step = 1;
    while (off < f->len) {
        size_t n = step < f->len - off ? step : f->len - off;
        CHECK(send(f->fd, f->data + off, n, MSG_NOSIGNAL) == (ssize_t)n);
        off += n;
        step = step % f->chunk_max + 1;
        if (f->delay_us) usleep((useconds_t)f->delay_us);
    }
    if (f->close_after) close(f->fd);
    return NULL;
}

/* Drains len bytes slowly (forces send_all to see partial sends). */
typedef struct { int fd; unsigned char *buf; size_t len; int ok; } Reader;

static void *slow_reader(void *arg) {
    Reader *r = arg;
    size_t got = 0;
    r->ok = 0;
    while (got < r->len) {
        size_t want = r->len - got < 4096 ? r->len - got : 4096;
        ssize_t n = recv(r->fd, r->buf + got, want, 0);
        if (n <= 0) return NULL;
        got += (size_t)n;
        usleep(200);
    }
    r->ok = 1;
    return NULL;
}

typedef struct { int fd; void *buf; size_t len; int rc; } RecvJob;

static void *recv_all_thread(void *arg) {
    RecvJob *j = arg;
    j->rc = recv_all(j->fd, j->buf, j->len);
    return NULL;
}

typedef struct { int fd, stop, res; double cpu_ms; } WaitJob;

static double cpu_ms(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void *wait_thread(void *arg) {
    WaitJob *w = arg;
    double t0 = cpu_ms();
    w->res = wait_readable(w->fd, w->stop);
    w->cpu_ms = cpu_ms() - t0;
    return NULL;
}

static void on_usr1(int s) { (void)s; }

/* ================= recv_all ================= */

static void test_recv_all_fragmented(void) {
    int sv[2]; pthread_t t;
    unsigned char src[3000], dst[3000];
    fill(src, sizeof src);
    make_pair(sv);
    Feeder f = { sv[1], src, sizeof src, 3, 50, 0 };
    CHECK(pthread_create(&t, NULL, feeder, &f) == 0);
    CHECK(recv_all(sv[0], dst, sizeof dst) == 0);
    pthread_join(t, NULL);
    CHECK(memcmp(src, dst, sizeof src) == 0);
    close(sv[0]); close(sv[1]);
}

static void test_recv_all_len_zero(void) {
    int sv[2]; char c = 'x';
    make_pair(sv);
    CHECK(recv_all(sv[0], &c, 0) == 0);          /* must not block */
    close(sv[0]); close(sv[1]);
}

static void test_recv_all_early_close(void) {
    int sv[2]; char buf[10];
    make_pair(sv);
    feed(sv[1], "12345", 5);
    close(sv[1]);                                /* only 5 of 10 arrive */
    CHECK(recv_all(sv[0], buf, sizeof buf) == -1);   /* must not spin */
    close(sv[0]);
}

static void test_recv_all_no_overread(void) {
    int sv[2];
    char area[4 + 8];                            /* 4 bytes + guard */
    char rest[6];
    make_pair(sv);
    memset(area, 0x55, sizeof area);
    feed(sv[1], "ABCDEFGHIJ", 10);
    CHECK(recv_all(sv[0], area, 4) == 0);
    CHECK(memcmp(area, "ABCD", 4) == 0);
    for (int i = 4; i < 12; i++) CHECK(area[i] == 0x55);  /* no overflow */
    CHECK(recv_all(sv[0], rest, 6) == 0);        /* nothing was swallowed */
    CHECK(memcmp(rest, "EFGHIJ", 6) == 0);
    close(sv[0]); close(sv[1]);
}

static void test_recv_all_eintr(void) {
    int sv[2]; pthread_t t;
    char buf[100], src[100];
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;                     /* no SA_RESTART on purpose */
    sigemptyset(&sa.sa_mask);
    CHECK(sigaction(SIGUSR1, &sa, NULL) == 0);
    for (int i = 0; i < 100; i++) src[i] = (char)i;
    make_pair(sv);
    RecvJob j = { sv[0], buf, sizeof buf, 99 };
    CHECK(pthread_create(&t, NULL, recv_all_thread, &j) == 0);
    usleep(50 * 1000);                           /* thread now blocked in recv */
    for (int i = 0; i < 5; i++) {
        pthread_kill(t, SIGUSR1);                /* interrupts recv with EINTR */
        usleep(10 * 1000);
    }
    feed(sv[1], src, sizeof src);
    pthread_join(t, NULL);
    CHECK(j.rc == 0);                            /* EINTR must be retried */
    CHECK(memcmp(buf, src, sizeof buf) == 0);
    close(sv[0]); close(sv[1]);
}

static void test_recv_all_null(void) {
    int sv[2];
    make_pair(sv);
    CHECK(recv_all(sv[0], NULL, 5) < 0);
    close(sv[0]); close(sv[1]);
}

/* ================= send_all ================= */

static void test_send_all_big_slow_reader(void) {
    int sv[2]; pthread_t t;
    unsigned char *src = malloc(BIG), *dst = malloc(BIG);
    CHECK(src && dst);
    fill(src, BIG);
    make_pair(sv);
    Reader r = { sv[1], dst, BIG, 0 };
    CHECK(pthread_create(&t, NULL, slow_reader, &r) == 0);
    CHECK(send_all(sv[0], src, BIG) == 0);       /* returns 0 on SUCCESS */
    pthread_join(t, NULL);
    CHECK(r.ok);
    CHECK(memcmp(src, dst, BIG) == 0);           /* exact bytes, no over-send */
    free(src); free(dst);
    close(sv[0]); close(sv[1]);
}

static void test_send_all_len_zero(void) {
    int sv[2];
    make_pair(sv);
    CHECK(send_all(sv[0], "x", 0) == 0);
    close(sv[0]); close(sv[1]);
}

static void test_send_all_closed_peer_no_sigpipe(void) {
    int sv[2];
    make_pair(sv);
    close(sv[1]);
    /* SIGPIPE is deliberately NOT ignored here: without MSG_NOSIGNAL
     * this test process would be killed. */
    CHECK(send_all(sv[0], "hello", 5) == -1);
    close(sv[0]);
}

/* ================= recv_line ================= */

static void expect_line(int fd, const char *want) {
    char buf[64];
    CHECK(recv_line(fd, buf, sizeof buf) == 0);
    if (strcmp(buf, want) != 0) {
        fprintf(stderr, "expected \"%s\" (len %zu), got \"%s\" (len %zu)\n",
                want, strlen(want), buf, strlen(buf));
        CHECK(0);
    }
}

static void test_recv_line_basic(void) {
    int sv[2];
    make_pair(sv);
    feed(sv[1], "hello\n", 6);
    expect_line(sv[0], "hello");
    /* Only '\n' terminates; a CR is ordinary data and stays in the line.
     * The strict command parser therefore rejects "LIST\r" as ERR BADCMD. */
    feed(sv[1], "hi\r\n", 4);
    expect_line(sv[0], "hi\r");
    feed(sv[1], "\n", 1);                        /* empty line */
    expect_line(sv[0], "");
    close(sv[0]); close(sv[1]);
}

static void test_recv_line_two_lines_one_send(void) {
    int sv[2];
    make_pair(sv);
    feed(sv[1], "LIST\nQUIT\n", 10);
    expect_line(sv[0], "LIST");
    expect_line(sv[0], "QUIT");
    close(sv[0]); close(sv[1]);
}

static void test_recv_line_then_binary(void) {   /* the UPLOAD case */
    int sv[2]; char data[4];
    make_pair(sv);
    feed(sv[1], "UPLOAD a.txt 4\nDATA", 19);
    expect_line(sv[0], "UPLOAD a.txt 4");
    CHECK(recv_all(sv[0], data, 4) == 0);        /* line reader took no extra */
    CHECK(memcmp(data, "DATA", 4) == 0);
    close(sv[0]); close(sv[1]);
}

static void test_recv_line_fragmented(void) {
    int sv[2]; pthread_t t;
    const char *line = "LOGIN alice secret\n";
    make_pair(sv);
    Feeder f = { sv[1], (const unsigned char *)line, strlen(line), 2, 500, 0 };
    CHECK(pthread_create(&t, NULL, feeder, &f) == 0);
    expect_line(sv[0], "LOGIN alice secret");
    pthread_join(t, NULL);
    close(sv[0]); close(sv[1]);
}

static void test_recv_line_too_long(void) {
    int sv[2];
    char area[8 + 16];                           /* buf of 8 + guard bytes */
    char big[1000];
    make_pair(sv);
    memset(area, 0x55, sizeof area);
    feed(sv[1], "1234567\n", 8);                 /* exactly cap-1 chars: ok */
    CHECK(recv_line(sv[0], area, 8) == 0);
    CHECK(strcmp(area, "1234567") == 0);
    feed(sv[1], "12345678\n", 9);                /* cap chars: too long */
    CHECK(recv_line(sv[0], area, 8) == -2);
    close(sv[1]); close(sv[0]);

    make_pair(sv);
    memset(area, 0x55, sizeof area);
    memset(big, 'A', sizeof big - 1);
    big[sizeof big - 1] = '\n';
    feed(sv[1], big, sizeof big);
    CHECK(recv_line(sv[0], area, 8) == -2);
    for (int i = 8; i < 24; i++) CHECK(area[i] == 0x55);   /* no overflow */
    close(sv[0]); close(sv[1]);
}

static void test_recv_line_eof(void) {
    int sv[2]; char buf[16];
    make_pair(sv);
    feed(sv[1], "abc", 3);                       /* no newline, then EOF */
    close(sv[1]);
    CHECK(recv_line(sv[0], buf, sizeof buf) == -1);
    close(sv[0]);

    make_pair(sv);
    close(sv[1]);                                /* immediate EOF */
    CHECK(recv_line(sv[0], buf, sizeof buf) == -1);
    close(sv[0]);
}

static void test_recv_line_embedded_nul(void) {
    int sv[2]; char buf[16];
    make_pair(sv);
    feed(sv[1], "ab\0cd\n", 6);                  /* hostile client */
    CHECK(recv_line(sv[0], buf, sizeof buf) == -1);
    close(sv[0]); close(sv[1]);
}

/* ================= wait_readable ================= */

static void test_wait_readable_data_no_stop_fd(void) {
    int sv[2]; pthread_t t; char c;
    make_pair(sv);
    WaitJob w = { sv[0], -1, -9, 0 };            /* stop_fd = -1: client case */
    CHECK(pthread_create(&t, NULL, wait_thread, &w) == 0);
    usleep(100 * 1000);
    feed(sv[1], "x", 1);
    pthread_join(t, NULL);
    CHECK(w.res == 1);
    CHECK(w.cpu_ms < 20.0);                      /* it slept, it did not spin */
    CHECK(recv(sv[0], &c, 1, 0) == 1);           /* byte still there: not consumed */
    close(sv[0]); close(sv[1]);
}

static void test_wait_readable_stop(void) {
    int sv[2], p[2]; pthread_t t;
    make_pair(sv);
    CHECK(pipe(p) == 0);
    WaitJob w = { sv[0], p[0], -9, 0 };
    CHECK(pthread_create(&t, NULL, wait_thread, &w) == 0);
    usleep(100 * 1000);
    CHECK(write(p[1], "x", 1) == 1);             /* "SIGINT" */
    pthread_join(t, NULL);
    CHECK(w.res == 0);
    CHECK(w.cpu_ms < 20.0);                      /* no busy waiting */
    /* the byte is never drained: EVERY later waiter must wake too */
    CHECK(wait_readable(sv[0], p[0]) == 0);
    CHECK(wait_readable(sv[0], p[0]) == 0);
    close(sv[0]); close(sv[1]); close(p[0]); close(p[1]);
}

static void test_wait_readable_stop_has_priority(void) {
    int sv[2], p[2];
    make_pair(sv);
    CHECK(pipe(p) == 0);
    feed(sv[1], "x", 1);                         /* data AND stop ready */
    CHECK(write(p[1], "x", 1) == 1);
    CHECK(wait_readable(sv[0], p[0]) == 0);      /* shutdown wins */
    close(sv[0]); close(sv[1]); close(p[0]); close(p[1]);
}

static void test_wait_readable_data_with_idle_stop(void) {
    int sv[2], p[2];
    make_pair(sv);
    CHECK(pipe(p) == 0);
    feed(sv[1], "x", 1);
    CHECK(wait_readable(sv[0], p[0]) == 1);      /* stop pipe empty */
    close(sv[0]); close(sv[1]); close(p[0]); close(p[1]);
}

static void test_wait_readable_peer_closed(void) {
    int sv[2]; char c;
    make_pair(sv);
    close(sv[1]);
    CHECK(wait_readable(sv[0], -1) == 1);        /* HUP/EOF counts as readable */
    CHECK(recv(sv[0], &c, 1, 0) == 0);           /* recv tells the story */
    close(sv[0]);
}

int main(void) {
    alarm(60);                                   /* a hang = failure */

    RUN(test_recv_all_fragmented);
    RUN(test_recv_all_len_zero);
    RUN(test_recv_all_early_close);
    RUN(test_recv_all_no_overread);
    RUN(test_recv_all_eintr);
    RUN(test_recv_all_null);

    RUN(test_send_all_big_slow_reader);
    RUN(test_send_all_len_zero);
    RUN(test_send_all_closed_peer_no_sigpipe);

    RUN(test_recv_line_basic);
    RUN(test_recv_line_two_lines_one_send);
    RUN(test_recv_line_then_binary);
    RUN(test_recv_line_fragmented);
    RUN(test_recv_line_too_long);
    RUN(test_recv_line_eof);
    RUN(test_recv_line_embedded_nul);

    RUN(test_wait_readable_data_no_stop_fd);
    RUN(test_wait_readable_stop);
    RUN(test_wait_readable_stop_has_priority);
    RUN(test_wait_readable_data_with_idle_stop);
    RUN(test_wait_readable_peer_closed);

    puts("ALL net tests passed");
    return 0;
}