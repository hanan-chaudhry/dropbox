#ifndef SESSION_H
#define SESSION_H

#include"common.h"
int session_run(int fd, SessionCtx *ctx);
void *client_main(void *arg);
const char *session_status_line(Command cmd, TaskStatus status);

#endif