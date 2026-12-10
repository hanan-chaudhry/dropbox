#include "session.h"
#include "base64.h"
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
        free(payload);
        *err = "ERR BADCMD";
        return NULL;
    }
    if(!rc) {
        free(payload);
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
    int use_base64 = 0;

    if(argc == 3) {
        use_base64 = 0;
    }
    else if(argc == 4 && strcmp(argv[3], "base64") == 0) {
        use_base64 = 1;
    }
    else {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    }

    size_t s;
    size_t max_wire = use_base64 ? MAX_WIRE_FILE_BYTES : MAX_FILE_BYTES;
    st = parse_size(argv[2], &s);
    if(st == -1 || s == 0 || s > max_wire) {
        send_line(fd, "ERR SIZE");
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
        return -1;
    }
    buf[s] = '\0';

    char* payload = buf;
    size_t payload_len = s;

    if(use_base64) {
        size_t cap = (s / 4) * 3;
        if(cap > MAX_FILE_BYTES + 2) cap = MAX_FILE_BYTES + 2;
        unsigned char* decoded = malloc(cap == 0 ? 1 : cap);
        if(decoded == NULL) {
            free(buf);
            send_line(fd, "ERR INTERNAL");
            return -1;
        }
        size_t decoded_len = 0;
        if(base64_decode(buf, s, decoded, cap, &decoded_len) != 0) {
            free(buf);
            free(decoded);
            st = send_line(fd, "ERR BADCMD");
            if(st == -1) return st;
            return 0;
        }
        if(decoded_len == 0 || decoded_len > MAX_FILE_BYTES) {
            free(buf);
            free(decoded);
            send_line(fd, "ERR SIZE");
            return -1;
        }
        free(buf);
        payload = (char*)decoded;
        payload_len = decoded_len;
    }

    const char* err = "";
    Task* t = run_task(ctx, CMD_UPLOAD, user, argv[1], payload, payload_len, &err);
    if(t == NULL) {
        st = send_line(fd, err);
        if(st == -1) return st;
        return 0;
    }
    st = send_line(fd, session_status_line(CMD_UPLOAD, t->status));
    task_destroy(t);
    if(st == -1) return st;
    return 1;
}
int do_download(SessionCtx* ctx,int fd,const char* user,int argc,char* argv[]) {
    int st;
    int use_base64 = 0;

    if(argc == 2) {
        use_base64 = 0;
    }
    else if(argc == 3 && strcmp(argv[2], "base64") == 0) {
        use_base64 = 1;
    }
    else {
        st = send_line(fd, "ERR BADCMD");
        if(st == -1) return st;
        return 0;
    }

    const char* err = "";
    Task* t = run_task(ctx, CMD_DOWNLOAD, user, argv[1], NULL, 0, &err);
    if(t && t->status == ST_OK) {
        if(t->result == NULL) {
            send_line(fd, "ERR INTERNAL");
            task_destroy(t);
            return -1;
        }

        char* encoded = NULL;
        size_t reply_len = t->result_len;

        if(use_base64) {
            reply_len = base64_encoded_len(t->result_len);
            if(reply_len == 0) {
                send_line(fd, "ERR INTERNAL");
                task_destroy(t);
                return -1;
            }
            encoded = malloc(reply_len);
            if(encoded == NULL) {
                send_line(fd, "ERR INTERNAL");
                task_destroy(t);
                return -1;
            }
            size_t encoded_len = 0;
            if(base64_encode((const unsigned char*)t->result,
                             t->result_len,
                             encoded,
                             reply_len,
                             &encoded_len) != 0 ||
               encoded_len != reply_len) {
                free(encoded);
                send_line(fd, "ERR INTERNAL");
                task_destroy(t);
                return -1;
            }
        }

        char hdr[32] = {0};
        if (snprintf(hdr, sizeof(hdr), "OK %zu", reply_len) < 1) {
            free(encoded);
            send_line(fd, "ERR INTERNAL");
            task_destroy(t);
            return -1;
        }
        st = send_line(fd, hdr);
        if(st == -1) {
            free(encoded);
            task_destroy(t);
            return -1;
        } 
        st = send_all(fd, use_base64 ? encoded : t->result, reply_len);
        free(encoded);
        task_destroy(t);
        if(st == -1) return st;
        return 1;
    }
    else if(!t) {
        send_line(fd, err);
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
    if(t) {
        st = send_line(fd, session_status_line(CMD_LIST, t->status));
        task_destroy(t);
        if(st == -1) return st;
        return 0;
    }
    send_line(fd, err);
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
        if(rc == -2) {
            send_line(fd, "ERR BADCMD");
            return -1;
        }
        if(rc == -1) return -1;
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