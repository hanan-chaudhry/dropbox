/* Assumptions (copy into report):
 *  - Accounts live in memory only; files persist and are rebuilt from disk.
 *  - Main thread only accept()s. It never reads the stop pipe, so the pipe
 *    stays readable for every thread (that is how session_run learns to stop).
 *  - If the client queue is full, main blocks in queue_push. It cannot see
 *    SIGINT there, but client threads leave their sessions on stop and drain
 *    the queue, which unblocks it.
 *  - Every init function (storage_init, users_init, queue_init, pqueue_init)
 *    returns 0 on success, nonzero on failure.
 */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include"../include/worker.h"
#include"../include/session.h"
#include"../include/common.h"
#include"../include/net.h"
#include"users.h"
#include"queue.h"
#include"storage.h"
#include"pqueue.h"
#define LISTEN_BACKLOG 128
#define MAX_POOL       256

static volatile sig_atomic_t g_stop_wr = -1;
static void on_signal(int sig) {
    (void)sig;
    int saved = errno;
    int fd = g_stop_wr;
    if (fd >= 0) {
        char b = 'x';
        ssize_t r = write(fd, &b, 1);
        (void)r;
    }
    errno = saved;
}
static int parse_arg(const char *text, long lo, long hi, int *out) {
    if (text == NULL || text[0] == '\0' || out == NULL) return -1;
    char *end = NULL;
    errno = 0;
    long v = strtol(text, &end, 10);
    if (errno != 0 || *end != '\0') return -1;
    if (v < lo || v > hi) return -1;
    *out = (int)v;
    return 0;
}
static int install_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
        perror("sigaction");
        return -1;
    }
    sa.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &sa, NULL) != 0) {
        perror("sigaction SIGPIPE");
        return -1;
    }
    return 0;
}
static int open_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) != 0) {
        perror("setsockopt SO_REUSEADDR");
        goto fail;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        perror("bind");
        goto fail;
    }
    if (listen(fd, LISTEN_BACKLOG) != 0) {
        perror("listen");
        goto fail;
    }
    return fd;
fail:
    if (close(fd) != 0) perror("close");
    return -1;
}
static void close_fd(int *fd) {
    if (*fd >= 0) {
        if (close(*fd) != 0) fprintf(stderr, "close: %s\n", strerror(errno));
        *fd = -1;
    }
}
static int server_init(Server *s, int port, int nclients, int nworkers) {
    memset(s, 0, sizeof *s);
    s->listen_fd    = -1;
    s->stop_pipe[0] = -1;
    s->stop_pipe[1] = -1;
    s->n_clients    = nclients;
    s->n_workers    = nworkers;
    if (storage_init(&s->storage, STORAGE_DIR) != 0) {
        fprintf(stderr, "storage_init failed\n");
        return -1;
    }
    s->have_storage = 1;
    if (users_init(&s->users) != 0) {
        fprintf(stderr, "users_init failed\n");
        return -1;
    }
    s->have_users = 1;
    if (queue_init(&s->client_q, QUEUE_CAPACITY) != 0) {
        fprintf(stderr, "queue_init failed\n");
        return -1;
    }
    s->have_cq = 1;
    if (pqueue_init(&s->task_q, QUEUE_CAPACITY) != 0) {
        fprintf(stderr, "pqueue_init failed\n");
        return -1;
    }
    s->have_tq = 1;
    if (pipe(s->stop_pipe) != 0) {
        perror("pipe");
        s->stop_pipe[0] = s->stop_pipe[1] = -1;
        return -1;
    }
    int fl = fcntl(s->stop_pipe[1], F_GETFL);
    if (fl < 0 || fcntl(s->stop_pipe[1], F_SETFL, fl | O_NONBLOCK) != 0) {
        perror("fcntl stop pipe");
        return -1;
    }
    g_stop_wr = s->stop_pipe[1];
    /* Install handlers before the listener or any thread exists: the port
     * becomes connectable inside server_init, so a SIGINT sent right after
     * startup must already reach the stop pipe. */
    if (install_signals() != 0) return -1;
    s->wctx.tasks   = &s->task_q;
    s->wctx.storage = &s->storage;
    s->sctx.clients = &s->client_q;
    s->sctx.tasks   = &s->task_q;
    s->sctx.users   = &s->users;
    s->sctx.stop_fd = s->stop_pipe[0];
    s->listen_fd = open_listener(port);
    if (s->listen_fd < 0) return -1;
    s->worker_threads = calloc((size_t)nworkers, sizeof *s->worker_threads);
    s->client_threads = calloc((size_t)nclients, sizeof *s->client_threads);
    if (s->worker_threads == NULL || s->client_threads == NULL) {
        fprintf(stderr, "calloc failed\n");
        return -1;
    }
    for (int i = 0; i < nworkers; i++) {
        int e = pthread_create(&s->worker_threads[i], NULL, worker_main, &s->wctx);
        if (e != 0) {
            fprintf(stderr, "pthread_create (worker): %s\n", strerror(e));
            return -1;
        }
        s->workers_started++;
    }
    for (int i = 0; i < nclients; i++) {
        int e = pthread_create(&s->client_threads[i], NULL, client_main, &s->sctx);
        if (e != 0) {
            fprintf(stderr, "pthread_create (client): %s\n", strerror(e));
            return -1;
        }
        s->clients_started++;
    }
    return 0;
}
static void accept_loop(Server *s) {
    struct pollfd p[2];
    while(1) {
        p[0].fd = s->listen_fd;    p[0].events = POLLIN; p[0].revents = 0;
        p[1].fd = s->stop_pipe[0]; p[1].events = POLLIN; p[1].revents = 0;
        int pr = poll(p, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (p[1].revents != 0) break;
        if (p[0].revents & (POLLERR | POLLNVAL)) {
            fprintf(stderr, "listen socket error\n");
            break;
        }
        if (!(p[0].revents & POLLIN)) continue;
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED || errno == EAGAIN ||
                errno == EWOULDBLOCK)
                continue;
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS ||
                errno == ENOMEM) {
                perror("accept (out of resources)");
                struct timespec ts = { 0, 100L * 1000000L };
                nanosleep(&ts, NULL);
                continue;
            }
            perror("accept");
            break;
        }
        if (queue_push(&s->client_q, (void *)(intptr_t)(fd + 1)) != 0) {
            if (close(fd) != 0) perror("close");
        }
    }
}
static void server_shutdown(Server *s) {
    if (s == NULL) return;
    if (s->stop_pipe[1] >= 0) {
        char b = 'x';
        ssize_t r = write(s->stop_pipe[1], &b, 1);
        (void)r;
    }
    close_fd(&s->listen_fd);
    if (s->have_cq) queue_close(&s->client_q);
    for (int i = 0; i < s->clients_started; i++) {
        int e = pthread_join(s->client_threads[i], NULL);
        if (e != 0) fprintf(stderr, "pthread_join (client): %s\n", strerror(e));
    }
    s->clients_started = 0;
    if (s->have_tq) pqueue_close(&s->task_q);
    for (int i = 0; i < s->workers_started; i++) {
        int e = pthread_join(s->worker_threads[i], NULL);
        if (e != 0) fprintf(stderr, "pthread_join (worker): %s\n", strerror(e));
    }
    s->workers_started = 0;
    if (s->have_tq) { 
        pqueue_destroy(&s->task_q);    
        s->have_tq = 0; 
    }
    if (s->have_cq) { 
        queue_destroy(&s->client_q);   
        s->have_cq = 0; 
    }
    if (s->have_users) { 
        users_destroy(&s->users);      
        s->have_users = 0; 
    }
    if (s->have_storage) { 
        storage_destroy(&s->storage);  
        s->have_storage = 0; 
    }
    g_stop_wr = -1;
    close_fd(&s->stop_pipe[0]);
    close_fd(&s->stop_pipe[1]);
    free(s->client_threads);  s->client_threads = NULL;
    free(s->worker_threads);  s->worker_threads = NULL;
}
int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s <port> <client_threads> <worker_threads>\n", argc > 0 ? argv[0] : "server");
        return 2;
    }
    int port, nclients, nworkers;
    if (parse_arg(argv[1], 1, 65535, &port) != 0 ||
        parse_arg(argv[2], 1, MAX_POOL, &nclients) != 0 ||
        parse_arg(argv[3], 1, MAX_POOL, &nworkers) != 0) {
        fprintf(stderr, "usage: %s <port 1-65535> <client_threads 1-%d> <worker_threads 1-%d>\n", argv[0], MAX_POOL, MAX_POOL);
        return 2;
    }
    Server *s = calloc(1, sizeof *s);
    if (s == NULL) {
        perror("calloc");
        return 1;
    }
    int rc = 0;
    if (server_init(s, port, nclients, nworkers) != 0) {
        rc = 1;
    } 
    else {
        printf("listening on port %d\n", port);
        fflush(stdout);
        accept_loop(s);
    }
    server_shutdown(s);
    free(s);
    return rc;
}