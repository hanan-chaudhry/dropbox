#include "../include/net.h"
#include "../include/common.h"
#include <sys/socket.h>
#include<poll.h>
#include<errno.h>
#include<stdio.h>
#include <sys/types.h>
int recv_all(int fd, void *buf, size_t len) {
    if(buf == NULL) {
        return -1;
    }
    char* b = (char*)buf;
    size_t got = 0;
    while(got < len) {
        ssize_t st = recv(fd, b + got, len - got, 0);
        if(st == -1 && errno == EINTR) continue;
        else if (st == -1 && errno != EPIPE && errno != ECONNRESET && errno != EAGAIN && errno != EWOULDBLOCK) {
            perror("recv_all");
            return -1;
        }
        else if (st == 0) {
            return -1;
        }
        got += st;
    }
    return 0;
}
int send_all(int fd, const void *buf, size_t len) {
    if(buf == NULL) {
        return -1;
    }
    const char* b = (char*)buf;
    size_t sent = 0;
    while(sent < len) {
        ssize_t st = send(fd, b + sent, len - sent, MSG_NOSIGNAL);
        if (st < 0) {
            if (errno == EINTR) continue;
            if (st == -1 && errno != EPIPE && errno != ECONNRESET && errno != EAGAIN && errno != EWOULDBLOCK) perror("recv_line");
            return -1;
        }
        else if (st == 0) return -1;
        sent += st;
    }
    return 0;
}
int recv_line(int fd, char *buf, size_t cap) {
    if(buf == NULL || cap < 1) {
        return -1;
    }
    char c;
    size_t i = 0;
    size_t got = 0;
    while (got < cap) {
        ssize_t st = recv(fd, &c, 1, 0);
        // if(st == -1 && errno == EAGAIN) continue;
        if (st < 0) {
            if (errno == EINTR) continue;
            if (st == -1 && errno != EPIPE && errno != ECONNRESET && errno != EAGAIN && errno != EWOULDBLOCK) perror("recv_line");
            buf[i] = '\0';
            return -1;
        }
        if(st == 0) {
            buf[i] = '\0';
            return -1;
        }
        if(st >= 0) got += st;
        if(c == '\n') {
            buf[i] = '\0';
            return 0;
        } 
        else if (c == '\0') {
            buf[i] = c;
            return -1;
        }
        buf[i++] = c;
    }
    return -1;
}
int wait_readable(int fd, int stop_fd) {
    int nfds = 2;
    if(stop_fd < 0) nfds--;
    struct pollfd fds[2];
    fds[0].fd = fd;
    fds[0].events = POLLIN;
    fds[1].fd = stop_fd;
    fds[1].events = POLLIN;
    int st;
    do {
        st = poll(fds, nfds, -1);
    } while (st == -1 && errno == EINTR);
    if(st == -1) {
        perror("wait_readable");
        return -1;
    }
    if (nfds  == 2 && fds[1].revents & POLLIN)
        return 0;
    if (fds[0].revents != 0)
        return 1;
    return -1;
}