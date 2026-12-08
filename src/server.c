/* Assumptions (copy into report):
 *  - Accounts live in memory only; files persist and are rebuilt from disk.
 *  - Main thread only accept()s. It never reads the stop pipe, so the pipe
 *    stays readable for every thread (that is how session_run learns to stop).
 *  - If the client queue is full, main blocks in queue_push. It cannot see
 *    SIGINT there, but client threads leave their sessions on stop and drain
 *    the queue, which unblocks it.
 */

static int g_stop_wr = -1;       /* write end of the stop pipe, set BEFORE sigaction */

/* on_signal(sig): async-signal-safe only.
 *   save errno; write(g_stop_wr, "x", 1) once, ignore the result; restore errno.
 *   No printf, no malloc, no locks, no exit(). */

/* parse_arg(text, lo, hi, &out): strtol with errno = 0, *end == '\0', non-empty,
 *   lo <= v <= hi. 0 / -1. Never atoi. */

/* install_signals(): sigaction for SIGINT and SIGTERM (sa_flags = 0 so poll
 *   returns EINTR; sigemptyset the mask). SIGPIPE -> SIG_IGN. Check every return. */

/* open_listener(port): socket, SO_REUSEADDR, bind INADDR_ANY, listen(backlog 128).
 *   Returns the fd or -1. Close the fd on every failure path.
 *   If net.c already has this, use it and delete this stub. */

/* server_init(Server*, port, nclients, nworkers): in this order
 *   zero the struct and set every fd to -1;
 *   storage_init(STORAGE_DIR) -> have_storage; users_init -> have_users;
 *   queue_init(client_q) -> have_cq; pqueue_init(task_q) -> have_tq;
 *   pipe(stop_pipe) and set g_stop_wr = stop_pipe[1];
 *   fill wctx {&task_q,&storage} and sctx {&client_q,&task_q,&users,stop_pipe[0]};
 *   open_listener;
 *   calloc both thread arrays;
 *   start WORKERS first (so a task always has a consumer), then clients,
 *   incrementing *_started after each successful pthread_create.
 *   On any failure return -1; the caller runs server_shutdown. */

/* accept_loop(Server*): until stop
 *   struct pollfd p[2] = {{listen_fd, POLLIN}, {stop_pipe[0], POLLIN}};
 *   poll(p, 2, -1): EINTR -> continue; other error -> break.
 *   p[1].revents & POLLIN -> break.
 *   p[0].revents & POLLIN -> accept(); EINTR/ECONNABORTED -> continue;
 *     EMFILE/ENFILE -> short sleep (100 ms) then continue (don't spin);
 *     queue_push(&client_q, (void*)(intptr_t)(fd + 1)); on -1 close(fd).
 *   No timeouts here: the session sets them. */

/* server_shutdown(Server*): safe to call after a partial init. The order IS the
 *   design (state it in the report):
 *   1. (accept loop already ended)
 *   2. if have_cq: queue_close(&client_q)
 *      Idle sessions see stop and return. Sockets still in the queue are popped
 *      by client threads, session_run sees stop at once, client_main closes them.
 *   3. join client_threads[0..clients_started)   -- workers still run
 *   4. if have_tq: pqueue_close(&task_q)         -- pop drains first
 *   5. join worker_threads[0..workers_started)
 *   6. destroy in reverse: pqueue_destroy, queue_destroy, users_destroy,
 *      storage_destroy (only those with have_*)
 *   7. close listen_fd and both pipe ends if >= 0; free both arrays.
 *   If startup failed, write the stop byte yourself before step 2 so threads
 *   that did start can exit. */

/* main(argc, argv):
 *   argc != 3 (after the program name) -> usage on stderr, return 2.
 *   port 1..65535, clients 1..256, workers 1..256.
 *   Server *s = calloc(1, sizeof *s) (heap, so a huge struct never hits the stack).
 *   install_signals only AFTER server_init created the pipe, or the handler
 *   writes to fd -1 (harmless, but it loses the signal).
 *   if (server_init(...) == 0) { print "listening on port N" ; accept_loop(s); }
 *   server_shutdown(s); free(s); return rc;   -- a normal return, never exit() */