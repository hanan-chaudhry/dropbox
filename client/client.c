#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#include "common.h"
#include "base64.h"
#include "net.h"

#define CLIENT_TIMEOUT_S 30
#define CLIENT_IO_CHUNK 4096

enum { H_CONTINUE = 0, H_QUIT = 1, H_FATAL = -1 };

static int parse_num(const char *s, unsigned long max, size_t *out) {
    if (!isdigit((unsigned char)s[0]))
        return -1;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || v > max)
        return -1;
    *out = (size_t)v;
    return 0;
}
static int split(char *s, char **argv, int max) {
    int argc = 0;
    while(1) {
        if (*s == '\0' || *s == ' ' || argc == max) return -1;
        argv[argc++] = s;
        char *sp = strchr(s, ' ');
        if (sp == NULL) return argc;
        *sp = '\0';
        s = sp + 1;
    }
}
static int is_cmd(const char *line, const char *cmd) {
    size_t n = strlen(cmd);
    return strncmp(line, cmd, n) == 0 && (line[n] == '\0' || line[n] == ' ');
}
static void print_reply(const char *s) {
    puts(s);
    fflush(stdout);
}
static int read_reply(int fd, char *buf, size_t cap) {
    int r = recv_line(fd, buf, cap);
    if (r == 0) return 0;
    if (r == -2)
        fprintf(stderr, "client: protocol error: reply line too long\n");
    else
        fprintf(stderr, "client: connection closed, reset or timed out\n");
    return -1;
}
static int connect_to(const char *host, const char *port) {
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "client: %s: %s\n", host, gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    int saved = 0;
    for (struct addrinfo *p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            saved = errno;
            continue;
        }
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
        saved = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "client: cannot connect to %s:%s: %s\n", host, port, strerror(saved));
        return -1;
    }
    struct timeval tv = { .tv_sec = CLIENT_TIMEOUT_S, .tv_usec = 0 };
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0 || setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) != 0) {
        perror("client: setsockopt");
        close(fd);
        return -1;
    }
    return fd;
}
static int do_plain(int fd, const char *line, size_t len) {
    char out[MAX_LINE_LEN + 1] = {0};
    memcpy(out, line, len);
    out[len] = '\n';
    if (send_all(fd, out, len + 1) != 0) {
        fprintf(stderr, "client: connection lost while sending\n");
        return H_FATAL;
    }
    char resp[MAX_LINE_LEN] = {0};
    if (read_reply(fd, resp, sizeof resp) != 0) return H_FATAL;
    print_reply(resp);
    if (strcmp(line, "LIST") == 0 && strncmp(resp, "OK ", 3) == 0) {
        size_t n = 0;
        if (parse_num(resp + 3, MAX_FILES_PER_USER, &n) != 0) {
            fprintf(stderr, "client: protocol error: bad LIST count\n");
            return H_FATAL;
        }
        for (size_t i = 0; i < n; i++) {
            char entry[MAX_LINE_LEN];
            if (read_reply(fd, entry, sizeof entry) != 0) return H_FATAL;
            print_reply(entry);
        }
    }
    return strcmp(line, "QUIT") == 0 ? H_QUIT : H_CONTINUE;
}
static int do_upload(int fd, const char *local, const char *remote) {
    if (remote[0] == '\0' || strlen(remote) > MAX_FILENAME_LEN) {
        fprintf(stderr, "client: remote name must be 1..%d characters\n", MAX_FILENAME_LEN);
        return H_CONTINUE;
    }
    FILE *fp = fopen(local, "rb");
    if (fp == NULL) {
        fprintf(stderr, "client: cannot open '%s': %s\n", local, strerror(errno));
        return H_CONTINUE;
    }
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "client: '%s' is not a regular file\n", local);
        fclose(fp);
        return H_CONTINUE;
    }
    if (st.st_size <= 0 || (unsigned long long)st.st_size > MAX_FILE_BYTES) {
        fprintf(stderr, "client: '%s' is %lld bytes; allowed 1..%lu\n", local, (long long)st.st_size, (unsigned long)MAX_FILE_BYTES);
        fclose(fp);
        return H_CONTINUE;
    }
    size_t size = (size_t)st.st_size;
    size_t wire_len = base64_encoded_len(size);
    unsigned char *raw = malloc(size);
    char *encoded = malloc(wire_len);
    if (raw == NULL || encoded == NULL) {
        fprintf(stderr, "client: out of memory preparing '%s'\n", local);
        free(raw);
        free(encoded);
        fclose(fp);
        return H_CONTINUE;
    }
    if (fread(raw, 1, size, fp) != size) {
        fprintf(stderr, "client: '%s' changed while reading; dropping the connection\n", local);
        free(raw);
        free(encoded);
        fclose(fp);
        return H_FATAL;
    }
    fclose(fp);
    size_t encoded_len = 0;
    if (wire_len == 0 ||
        base64_encode(raw, size, encoded, wire_len, &encoded_len) != 0 ||
        encoded_len != wire_len) {
        fprintf(stderr, "client: failed to encode '%s'\n", local);
        free(raw);
        free(encoded);
        return H_CONTINUE;
    }
    free(raw);
    char hdr[MAX_LINE_LEN + 32] = {0};
    int hl = snprintf(hdr, sizeof hdr, "UPLOAD %s %zu base64\n", remote, wire_len);
    if (hl < 0 || (size_t)hl >= sizeof hdr) {
        fprintf(stderr, "client: UPLOAD header too long\n");
        free(encoded);
        return H_CONTINUE;
    }
    if (send_all(fd, hdr, (size_t)hl) != 0) {
        fprintf(stderr, "client: connection lost while sending\n");
        free(encoded);
        return H_FATAL;
    }
    if (send_all(fd, encoded, wire_len) != 0) {
        fprintf(stderr, "client: connection lost during upload\n");
        free(encoded);
        return H_FATAL;
    }
    free(encoded);
    char resp[MAX_LINE_LEN] = {0};
    if (read_reply(fd, resp, sizeof(resp)) != 0) return H_FATAL;
    print_reply(resp);
    return H_CONTINUE;
}
static int do_download(int fd, const char *remote, const char *local) {
    char tmp[1024] = {0};
    int tl = snprintf(tmp, sizeof tmp, "%s.part.%ld", local, (long)getpid());
    if (tl < 0 || (size_t)tl >= sizeof tmp) {
        fprintf(stderr, "client: local path too long\n");
        return H_CONTINUE;
    }
    char hdr[MAX_LINE_LEN + 16] = {0};
    int hl = snprintf(hdr, sizeof hdr, "DOWNLOAD %s\n", remote);
    if (hl < 0 || (size_t)hl >= sizeof hdr) {
        fprintf(stderr, "client: DOWNLOAD header too long\n");
        return H_CONTINUE;
    }
    if (send_all(fd, hdr, (size_t)hl) != 0) {
        fprintf(stderr, "client: connection lost while sending\n");
        return H_FATAL;
    }
    char resp[MAX_LINE_LEN] = {0};
    if (read_reply(fd, resp, sizeof resp) != 0) return H_FATAL;
    print_reply(resp);
    if (strncmp(resp, "OK ", 3) != 0) return H_CONTINUE;
    size_t size = 0;
    if (parse_num(resp + 3, MAX_FILE_BYTES, &size) != 0) {
        fprintf(stderr, "client: protocol error: bad size in reply\n");
        return H_FATAL;
    }
    FILE *fp = fopen(tmp, "wb");
    int failed = 0;
    if (fp == NULL) {
        fprintf(stderr, "client: cannot create '%s': %s\n", tmp, strerror(errno));
        failed = 1;
    }
    char buf[CLIENT_IO_CHUNK] = {0};
    size_t left = size;
    while (left > 0) {
        size_t want = left < sizeof buf ? left : sizeof buf;
        if (recv_all(fd, buf, want) != 0) {
            fprintf(stderr, "client: connection lost during download\n");
            if (fp != NULL) {
                fclose(fp);
                unlink(tmp);
            }
            return H_FATAL;
        }
        if (!failed && fwrite(buf, 1, want, fp) != want) {
            fprintf(stderr, "client: write error on '%s': %s\n", tmp, strerror(errno));
            failed = 1;
        }
        left -= want;
    }
    if (fp != NULL) {
        if (fclose(fp) != 0) {
            fprintf(stderr, "client: close error on '%s': %s\n", tmp, strerror(errno));
            failed = 1;
        }
        if (!failed && rename(tmp, local) != 0) {
            fprintf(stderr, "client: cannot rename to '%s': %s\n", local, strerror(errno));
            failed = 1;
        }
        if (failed) unlink(tmp);
    }
    if (!failed)
        fprintf(stderr, "client: saved %zu bytes to '%s'\n", size, local);
    return H_CONTINUE;
}
static int handle_line(int fd, const char *line, size_t len) {
    int is_up = is_cmd(line, "UPLOAD");
    int is_down = is_cmd(line, "DOWNLOAD");
    if (!is_up && !is_down) return do_plain(fd, line, len);
    char work[MAX_LINE_LEN];
    memcpy(work, line, len + 1);
    char *av[3] = { NULL, NULL, NULL };
    int ac = split(work, av, 3);
    if (ac < 2) {
        fprintf(stderr, is_up ? "client: usage: UPLOAD <local_path> [remote_name]\n" : "client: usage: DOWNLOAD <remote_name> [local_path]\n");
        return H_CONTINUE;
    }
    if (is_up) {
        const char *local = av[1];
        const char *remote = (ac == 3) ? av[2] : NULL;
        if (remote == NULL) {
            const char *slash = strrchr(local, '/');
            remote = (slash != NULL) ? slash + 1 : local;
        }
        return do_upload(fd, local, remote);
    }
    const char *remote = av[1];
    const char *local = (ac == 3) ? av[2] : av[1];
    return do_download(fd, remote, local);
}
int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <host> <port>\n", argv[0]);
        return 2;
    }
    char *end = NULL;
    errno = 0;
    long port = strtol(argv[2], &end, 10);
    if (errno != 0 || end == argv[2] || *end != '\0' || port < 1 || port > 65535) {
        fprintf(stderr, "client: port must be 1..65535\n");
        return 2;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPIPE, &sa, NULL) != 0) {
        perror("client: sigaction");
        return 1;
    }
    int fd = connect_to(argv[1], argv[2]);
    if (fd < 0) return 1;
    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    int rc = 0;
    while ((nread = getline(&line, &cap, stdin)) != -1) {
        size_t len = (size_t)nread;
        if (len > 0 && line[len - 1] == '\n') line[--len] = '\0';
        if (strlen(line) != len) {
            fprintf(stderr, "client: line contains a NUL byte, skipped\n");
            continue;
        }
        if (len == 0) continue;
        if (len >= MAX_LINE_LEN) {
            fprintf(stderr, "client: line longer than %d bytes, skipped\n", MAX_LINE_LEN - 1);
            continue;
        }
        int r = handle_line(fd, line, len);
        if (r == H_QUIT) break;
        if (r == H_FATAL) {
            rc = 1;
            break;
        }
    }
    if (rc == 0 && ferror(stdin)) {
        fprintf(stderr, "client: error reading stdin\n");
        rc = 1;
    }
    free(line);
    if (close(fd) != 0) {
        perror("client: close");
        rc = 1;
    }
    return rc;
}