#ifndef SESSION_H
#define SESSION_H

#include"common.h"

/* Run one connection until QUIT, EOF, error, timeout or stop.
 * Never closes fd. Never returns an error: every failure ends the session. */
int session_run(int fd, SessionCtx *ctx);

/* Client-thread body: arg is a SessionCtx *. Loop: queue_pop a socket,
 * session_run it, close it. Returns NULL when the queue is closed and drained. */
void *client_main(void *arg);

/* The reply line (no newline) for a finished task, or NULL if the status is OK
 * for a command that has a body (DOWNLOAD, LIST). Pure function. */
const char *session_status_line(Command cmd, TaskStatus status);

#endif