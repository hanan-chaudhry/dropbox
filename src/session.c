/* Assumptions (copy into report):
 *  - Commands are case-sensitive, tokens are separated by exactly one space.
 *  - A known command that needs login gives ERR NOAUTH before login; an
 *    unknown word gives ERR BADCMD.
 *  - A bad UPLOAD size closes the session (the framing can't be trusted).
 *    A bad filename after a valid size consumes the payload and continues.
 *  - SIGNUP or LOGIN while logged in gives ERR BADCMD.
 *  - A peer silent for SESSION_IO_TIMEOUT_S seconds mid-line, mid-payload or
 *    while not reading our reply is dropped. Idle time BETWEEN commands has no
 *    timeout, it ends only when the peer closes or the server stops.
 *  - Lines end with a bare \n. A \r stays in the token and the validators
 *    reject it, so telnet-style clients get errors. Our own client sends \n.
 *
 * RULES (also for the report):
 *  - Only this file touches client sockets. No file I/O here.
 *  - The Task's user is the logged-in name, never text from the line.
 *  - Every Task created here is destroyed here, on every path, exactly once.
 *  - Never log passwords or whole lines.
 * "a slow-drip or non-reading client can hold a client thread for up to N seconds"
 */

#include "session.h"
#include"pqueue.h"
#include<ctype.h>
#include<errno.h>
#include"users.h"
#include<stdio.h>
#include<unistd.h>
#include"net.h"
#include"queue.h"
#include<string.h>
#include<stdint.h>
#include"task.h"
#include <sys/socket.h>
/* needs: <errno.h> <stdio.h> <stdlib.h> <string.h> <sys/socket.h> <sys/time.h>
 *        <unistd.h> plus net.h, storage.h (storage_valid_filename), common.h */

/* ---- small helpers (all static, except session_status_line) ----
 *
 * set_timeouts(fd): setsockopt SO_RCVTIMEO and SO_SNDTIMEO with a struct
 *   timeval of SESSION_IO_TIMEOUT_S seconds. Check both returns. 0 / -1.
 *   (net.c's recv_line may perror on EAGAIN. Optionally make it silent there.)
 *
 * send_line(fd, text): send_all(text) then send_all("\n"). 0 / -1.
 *
 * split(line, argv, max): split IN PLACE on ' ', writing NULs. Returns the
 *   token count, or -1 if a token is empty (leading, trailing or double
 *   space) or there are more than max tokens. An empty line gives -1.
 *   Note: max is 4 is enough (UPLOAD f n is 3). Never call strtok.
 *
 * parse_size(text, &out): digits only (no sign, no space, not empty), at most
 *   10 digits, no overflow. Return 0 / -1. Do it by hand or strtoull with
 *   ALL of these checks: first char is a digit, errno == 0, *end == '\0'.
 *
 * session_status_line(cmd, status): the table above. Return NULL for ST_OK
 *   with CMD_DOWNLOAD or CMD_LIST. Unknown values give the INTERNAL line.
 *
 * run_task(ctx, cmd, user, filename, payload, payload_len, &t):
 *   1. t = task_create(...). On NULL: return "ERR BADCMD" if it was EINVAL
 *      (overlong name), else INTERNAL. In both cases the CALLER still owns the payload.
 *      On success the Task owns it.
 *   2. t->priority = LIST/DELETE: PRIO_HIGH, UPLOAD/DOWNLOAD: PRIO_NORMAL.
 *   3. pqueue_push(ctx->tasks, t, t->priority). On -1: task_destroy(t), t = NULL,
 *      INTERNAL.
 *      (Careful: after a SUCCESSFUL push, never touch t except through task_wait.)
 *   4. task_wait(t). Return 0 and hand the Task to the caller.
 *   The caller sends the reply and then task_destroy(t).
 *
 * ---- one function per command; each returns 0 = keep going, -1 = end session ----
 *
 * do_signup(ctx, fd, argc, argv)
 *   argc != 3 -> ERR BADCMD. users_signup(...):
 *     OK -> "OK signed up", EXISTS -> "ERR EXISTS", FULL -> "ERR FULL",
 *     INVALID -> "ERR BADCMD", ERROR -> "ERR INTERNAL".
 *   Signup does NOT log in. (Check your protocol table: it says only "OK signed up".)
 *
 * do_login(ctx, fd, argc, argv, char *user_out, int *logged_in)
 *   argc != 3 -> BADCMD. users_login(...): OK -> copy the name into user_out
 *   (check the length, user_out is char[MAX_USERNAME_LEN + 1]), *logged_in = 1,
 *   "OK logged in". Everything else -> "ERR AUTH" (INVALID and AUTH both).
 *   ERROR -> "ERR INTERNAL".
 *
 * do_upload(ctx, fd, user, argc, argv)
 *   1. argc != 3 -> BADCMD (nothing to drain: the framing is unknown).
 *   2. parse_size fails, or size == 0, or size > MAX_FILE_BYTES -> "ERR SIZE",
 *      return -1 (close).
 *   3. payload = malloc(size). NULL -> INTERNAL and return -1 (can't keep sync).
 *   4. recv_all(fd, payload, size). Failure -> free, return -1, no reply
 *      (the peer is gone or timed out; a mid-upload disconnect is NORMAL).
 *   5. run_task(CMD_UPLOAD, user, argv[1], payload, size). If the Task was not
 *      created, free the payload yourself. A bad name gives ST_BADNAME or an
 *      EINVAL from task_create -> "ERR BADCMD".
 *   6. reply session_status_line, task_destroy, return 0 (or -1 if send failed).
 *
 * do_download(ctx, fd, user, argc, argv)
 *   argc != 2 -> BADCMD. run_task(CMD_DOWNLOAD, ...). On ST_OK: guard that
 *   result != NULL, send "OK <result_len>\n" (snprintf into a char[32], check
 *   the return) then send_all(result, result_len). Any other status: its line.
 *   task_destroy once at the bottom.
 *
 * do_delete(...)   argc != 2 -> BADCMD. run_task(CMD_DELETE...). Reply by status.
 *
 * do_list(...)     argc != 1 -> BADCMD. run_task(CMD_LIST, user, NULL, NULL, 0).
 *   On ST_OK: n = number of '\n' in result. Send "OK <n>\n" then the body.
 *   (worker.c returns only the lines. This is where the count is made.)
 *
 * ---- session_run(fd, ctx) ----
 *   char user[MAX_USERNAME_LEN + 1] = ""; int logged_in = 0;
 *   if (set_timeouts(fd) != 0) return;
 *   for (;;) {
 *     1. w = wait_readable(fd, ctx->stop_fd). 0 -> stop, return. -1 -> return.
 *        (Readable can also mean EOF, which recv_line reports next.)
 *     2. char line[MAX_LINE_LEN]; r = recv_line(fd, line, sizeof line).
 *        r == -1 -> return (EOF, error, timeout, NUL byte).
 *        r == -2 -> send "ERR BADCMD" and return (the rest of the line is unread).
 *     3. argc = split(line, argv, 4). argc < 0 -> "ERR BADCMD", continue.
 *     4. Dispatch on argv[0] with strcmp:
 *          QUIT  (argc == 1)   -> "OK bye", return. (argc != 1: BADCMD.)
 *          SIGNUP / LOGIN      -> if logged_in: BADCMD, else the handlers.
 *          UPLOAD DOWNLOAD DELETE LIST -> if !logged_in: "ERR NOAUTH", else handler.
 *          anything else       -> "ERR BADCMD".
 *     5. A handler returning -1 ends the loop. A failed reply send also ends it.
 *   }
 *   Only one exit path that matters: return. The caller closes the fd.
 *
 * ---- client_main(arg) ----
 *   ctx = arg. while ((item = queue_pop(ctx->clients)) != NULL):
 *     fd = (int)(intptr_t)item - 1;  (match how main pushes: fd + 1)
 *     session_run(fd, ctx); if (close(fd) != 0) report with strerror/perror.
 *   return NULL. Do not close the queue here. Shutdown is main's job. */
static int set_timeout(int fd) {
    struct timeval timeout;
    timeout.tv_sec = SESSION_IO_TIMEOUT_S;
    timeout.tv_usec = 0;
    int rc = setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (rc == -1) return -1;
    rc = setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)); 
    if (rc == -1) return -1;
    return 0;
}
static int send_line(int fd, const char* text) {
    int rc = send_all(fd, text, strlen(text));
    if(rc == -1) return rc;
    rc = send_all(fd, "\n", 1);
    return rc;
}
static int split(char *line, char *argv[], int max) {
    if (line == NULL || line[0] == ' ' || argv == NULL || max <= 0 || line[0] == '\0') return -1;
    int count = 0;
    argv[count++] = line;
    for (int i = 0; line[i] != '\0'; i++) {
        if (line[i] == ' ') {
            if (line[i + 1] == ' ' || line[i + 1] == '\0') return -1;
            line[i] = '\0';
            if (count >= max) return -1;
            argv[count++] = &line[i + 1];
        }
    }
    return count;
}
static int parse_size(char* text, size_t* out) {
    if(text == NULL || !isdigit((unsigned char)text[0])) return -1;
    size_t len = strlen(text);
    if (len > 10) return -1;
    char* end = NULL;
    unsigned long val = strtoul(text, &end, 10);
    if(*end != '\0') return -1;
    *out = (size_t)val;
    return 0;
}
static ssize_t count_lines(const char* result, size_t res_len) {
    if(result == NULL) return -1;
    ssize_t ct = 0;
    for(size_t i = 0;i < res_len;i++) {
        if(result[i] == '\n') ct++;
    }
    return ct;
}
const char *session_status_line(Command cmd, TaskStatus status) {
    switch(status) {
        case ST_EXISTS:
        return "ERR EXISTS";
        case ST_QUOTA:
        return "ERR QUOTA";
        case ST_SIZE:
        return "ERR SIZE";
        case ST_NOTFOUND:
        return 	"ERR NOTFOUND";
        case ST_BADNAME:
        return "ERR BADCMD";
        case ST_IOERR:
        return "ERR INTERNAL";
        case ST_OK:
        switch(cmd) {
            case CMD_UPLOAD:
            return "OK uploaded";
            case CMD_DELETE:
            return "OK deleted";
            case CMD_DOWNLOAD:
            return NULL;
            case CMD_LIST:
            return NULL;
            default:
            return "ERR INTERNAL";
        }
        default:
        return "ERR INTERNAL";
    }
}
static Task* run_task(SessionCtx *ctx, Command cmd, const char *user,const char *filename, char *payload, size_t payload_len,const char **err) {
    Task* rc = task_create(cmd, user, filename, payload, payload_len);
    if(!rc && errno == EINVAL) {
        *err = "ERR BADCMD";
        return NULL;
    }
    if(!rc) {
        *err = "ERR INTERNAL";
        return NULL;
    }
    int pri = PRIO_HIGH;
    if(cmd == CMD_UPLOAD || cmd == CMD_DOWNLOAD) pri = PRIO_NORMAL;
    rc->priority = pri;
    int st = pqueue_push(ctx->tasks, rc, pri);
    if(st == -1) {
        *err = "ERR INTERNAL";
        free(rc->payload);
        task_destroy(rc);
        rc = NULL;
        return NULL;
    }
    task_wait(rc);
    return rc;
}
int do_signup(SessionCtx* ctx, int fd, int argc,char* argv[]) {
    int st;
    if(ctx == NULL || argc != 3) {
        st = send_line(fd,"ERR BADCMD");
        if(st == -1) return st;
        return 0;
    }
    UsersResult rc = users_signup(ctx->users, argv[1], argv[2]);
    switch(rc) {
        case USERS_OK:
        st = send_line(fd, "OK signed up");
        if(st == -1) return st;
        return 1;
        case USERS_EXISTS:
        st = send_line(fd, "ERR EXISTS");
        if(st == -1) return st;
        return 0;
        case USERS_FULL:
        st = send_line(fd, "ERR FULL");
        if(st == -1) return st;
        return 0;
        case USERS_INVALID:
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
        default:
        st = send_line(fd, "ERR INTERNAL");
        return -1;
    }
}
int do_login(SessionCtx* ctx,int fd,int argc,char* argv[],char* user_out,int* logged_in) {
    int st;
    if(ctx == NULL || argc != 3) {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    } 
    UsersResult rc = users_login(ctx->users, argv[1], argv[2]);
    if(rc == USERS_OK) {
        strcpy(user_out, argv[1]);
        *logged_in = 1;
        st = send_line(fd, "OK logged in");
        if(st == -1) return st;
        return 1;
    }
    if(rc == USERS_AUTH || rc == USERS_INVALID) {
        st = send_line(fd, "ERR AUTH");
        if(st == -1) return st;
        return 0;
    }
    send_line(fd, "ERR INTERNAL");
    return -1;
}
int do_upload(SessionCtx* ctx,int fd,const char* user,int argc,char* argv[]) {
    int st;
    if(argc != 3) {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    } 
    size_t s;
    st = parse_size(argv[2], &s);
    if(st == -1 || s == 0 || s > MAX_FILE_BYTES) {
        st = send_line(fd, "ERR SIZE");
        return -1;
    } 
    char* buf = malloc(s + 1);
    if(buf == NULL) {
        send_line(fd, "ERR INTERNAL");
        return -1;
    }
    st = recv_all(fd, buf, s);
    if(st == -1) {
        free(buf);
        send_line(fd, "ERR INTERNAL");
        return -1;
    }
    buf[s] = '\0';
    char* err = "";
    Task* t = run_task(ctx, CMD_UPLOAD, user, argv[1],buf, s,(const char**) &err);
    if(t == NULL) {
        st = send_line(fd, err);
        free(buf);
        return 0;
    }
    send_line(fd, session_status_line(CMD_UPLOAD, t->status));
    task_destroy(t);
    return 1;
}
int do_download(SessionCtx* ctx,int fd,const char* user,int argc,char* argv[]) {
    int st;
    if(argc != 2) {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    }
    char* err = "";
    Task* t = run_task(ctx, CMD_DOWNLOAD, user, argv[1], NULL, 0, (const char**)&err);
    if(t && t->status == ST_OK) {
        if(t->result == NULL) {
            st = send_line(fd, "ERR INTERNAL");
            task_destroy(t);
            return -1;
        }
        char hdr[32] = {0};
        if (snprintf(hdr, sizeof(hdr), "OK %zu", t->result_len) < 1) {
            st = send_line(fd, "ERR INTERNAL");
            task_destroy(t);
            return -1;
        }
        st = send_line(fd, hdr);
        if(st == -1) {
            send_line(fd, "ERR INTERNAL");
            task_destroy(t);
            return -1;
        } 
        st = send_all(fd, t->result, t->result_len);
        task_destroy(t);
        if(st == -1)  return st;
        return 1;
    }
    else if(!t) {
        send_line(fd, err);
        task_destroy(t);
        return 0;
    }
    st = send_line(fd, session_status_line(CMD_DOWNLOAD, t->status));
    task_destroy(t);
    if(st == -1) return st;
    return 0;
}
int do_delete(SessionCtx* ctx, int fd, int argc, char* argv[], const char* user) {
    int st;
    if(argc != 2) {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    }
    char* err = "";
    Task* t = run_task(ctx, CMD_DELETE, user, argv[1], NULL, 0, (const char**)&err);
    if(t) {
        st = send_line(fd, session_status_line(CMD_DELETE, t->status));
        task_destroy(t);
        if(st == -1) return st;
        return 1;
    }
    send_line(fd, err);
    return 0;
}
int do_list(SessionCtx* ctx, int fd, int argc, const char* user) {
    int st;
    if(argc != 1) {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    }
    char* err= "";
    Task* t = run_task(ctx, CMD_LIST, user, NULL, NULL, 0, (const char**)&err);
    if(t && t->status == ST_OK) {
        ssize_t lines = count_lines(t->result, t->result_len);
        char buf[32] = {0};
        if(snprintf(buf, sizeof(buf), "OK %zu", lines) < 1) {
            send_line(fd, "ERR INTERNAL");
            task_destroy(t);
            return -1;
        }
        st = send_line(fd, buf);
        if(st == -1) {
            task_destroy(t);
            return st;
        } 
        if(lines != 0) {
            st = send_all(fd, t->result, t->result_len);
            if(st == -1) {
                task_destroy(t);
                return st;
            } 
        }
        task_destroy(t);
        return 1;
    }
    send_line(fd, err);
    task_destroy(t);
    return 0;
}
int session_run(int fd, SessionCtx* ctx) {
    char user[MAX_USERNAME_LEN + 1] = {0};
    int logged_in = 0;
    int rc;
    if (set_timeout(fd) != 0) return -1;
    while(1) {
        rc = wait_readable(fd, ctx->stop_fd);
        if(rc < 1) return rc;
        char line[MAX_LINE_LEN + 1] = {0};
        rc = recv_line(fd, line, MAX_LINE_LEN);
        if(rc == -1) return -1;
        else if(rc == -2) {
            send_line(fd, "ERR BADCMD");
            return -1;
        }
        char* argv[MAX_ARGS];
        int argc = split(line, argv, MAX_ARGS);
        if(argc == -1) {
            send_line(fd, "ERR BADCMD");
            continue;   
        }
        if(!strcmp(argv[0], "QUIT")) {
            if(argc == 1) {
                send_line(fd, "OK bye");
                return 0;
            }
            else {
                send_line(fd, "ERR BADCMD");
            }
        }
        else if (!strcmp(argv[0], "SIGNUP")) {
            if(!logged_in) {
                rc = do_signup(ctx, fd, argc, argv);
                if (rc == -1) return -1;
            }
            else {
                send_line(fd, "ERR BADCMD");
            }
        }
        else if (!strcmp(argv[0], "LOGIN")) {
            if(!logged_in) {
                rc = do_login(ctx, fd, argc, argv,user, &logged_in);
                if(rc == -1) return -1;
            }
            else {
                send_line(fd, "ERR BADCMD");
            }
        }
        else if (!strcmp(argv[0], "UPLOAD")) {
            if(!logged_in) {
                send_line(fd, "ERR NOAUTH");
            }
            else {
                rc = do_upload(ctx, fd, (const char*)  user, argc, argv);
                if(rc == -1) return -1;
            }
        }
        else if (!strcmp(argv[0], "DOWNLOAD")) {
            if(!logged_in) {
                send_line(fd, "ERR NOAUTH");
            }
            else {
                rc = do_download(ctx, fd, (const char*)user, argc, argv);
                if(rc == -1) return -1;
            }
        }
        else if (!strcmp(argv[0], "DELETE")) {
            if(!logged_in) {
                send_line(fd, "ERR NOAUTH");
            }
            else {
                rc = do_delete(ctx, fd, argc, argv, (const char*)user);
                if(rc == -1) return -1;
            }
        }
        else if (!strcmp(argv[0], "LIST")) {
            if(!logged_in) {
                send_line(fd, "ERR NOAUTH");
            }
            else {
                rc = do_list(ctx, fd, argc, (const char*) user);
                if(rc == -1) return -1;
            }
        }
        else {
            send_line(fd, "ERR BADCMD");
        }
    }
} 
void* client_main(void* arg) {
    SessionCtx* ctx = (SessionCtx*)arg;
    void* item;
    while((item = queue_pop(ctx->clients)) != NULL) {
        int fd = (int)((intptr_t)item - 1);
        session_run(fd, ctx);
        if(close(fd) != 0) {
            fprintf(stderr, "Session run\n");
            continue;
        }
    }
    return NULL;
}