#include "../include/net.h"
#include "../include/common.h"
#include <sys/socket.h>
#include<poll.h>
#include<errno.h>
#include<stdio.h>
#include <sys/types.h>
/* ------------------------------------------------------------------ */
/* recv_all(fd, buf, len)                                             */
/*                                                                    */
/*  - Keep a counter of how many bytes you have received so far.      */
/*  - Loop while got < len: call recv(fd, buf + got, len - got, 0).   */
/*  - recv returns:                                                   */
/*       > 0  -> add it to the counter and continue                   */
/*       == 0 -> the peer closed the connection early: return -1      */
/*               (do NOT perror, there is no errno for this case)     */
/*       < 0  -> if errno == EINTR, just retry                        */
/*               otherwise perror and return -1                       */
/*  - Cast buf to char * before doing pointer arithmetic.             */
/*  - len == 0 should return 0 immediately.                           */
/*  - A client vanishing mid-upload is NORMAL: the caller handles the */
/*    -1, it must not crash. Consider whether perror here would spam  */
/*    the log under many disconnects; ECONNRESET might not deserve it.*/
/* ------------------------------------------------------------------ */
int recv_all(int fd, void *buf, size_t len) {
    if(buf == NULL) {
        return -2;
    }
    char* b = (char*)buf;
    size_t got = 0;
    while(got < len) {
        ssize_t st = recv(fd, b + got, len - got, 0);
        if (st == -1 && errno != EINTR) {
            perror("recv_all");
            return -1;
        }
        else if (st == 0) {
            return -1;
        }
        else if(st > 0)
            got += st;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* send_all(fd, buf, len)                                             */
/*                                                                    */
/*  - Same loop shape as recv_all, using send(fd, p, remaining, flags)*/
/*  - flags MUST include MSG_NOSIGNAL (works because the Makefile     */
/*    defines _DEFAULT_SOURCE). Without it, writing to a closed       */
/*    socket delivers SIGPIPE and kills the whole server.             */
/*  - send returns the number of bytes actually sent (maybe fewer).   */
/*       < 0 -> EINTR: retry; anything else (EPIPE, ECONNRESET...):   */
/*              return -1                                             */
/*       == 0 should not happen for len > 0; treat it as an error     */
/*            so the loop can never spin.                             */
/*  - len == 0 returns 0.                                             */
/* ------------------------------------------------------------------ */
int send_all(int fd, const void *buf, size_t len) {
    if(buf == NULL) {
        return -2;
    }
    const char* b = (char*)buf;
    size_t sent = 0;
    while(sent < len) {
        ssize_t st = send(fd, b + sent, len - sent, MSG_NOSIGNAL);
        if(st == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if(st == -1 && errno != EINTR) {
            perror("send_all");
            return -1;
        }
        else if (st == 0) return -1;
        else if(st >= 0) sent += st;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* recv_line(fd, buf, cap)                                            */
/*                                                                    */
/*  KEY DESIGN POINT: read ONE BYTE at a time (recv(fd, &c, 1, 0)).   */
/*  Why: after a command line like "UPLOAD a.txt 2048\n" the socket   */
/*  holds the raw file bytes. If you recv a big chunk to find the '\n'*/
/*  you swallow part of the file and the next recv_all comes up short.*/
/*  Alternative: a per-connection buffered reader struct, which is    */
/*  faster but more code. Lines are <= MAX_LINE_LEN, so byte-at-a-time*/
/*  is acceptable; say so in the report.                              */
/*                                                                    */
/*  - Validate arguments: buf != NULL, cap >= 2.                      */
/*  - Loop: read one byte (retry on EINTR).                           */
/*       recv == 0 -> EOF: return -1 (even if some bytes were read:   */
/*                   an unterminated line is not a command)           */
/*       recv < 0  -> return -1                                       */
/*       c == '\n' -> stop                                            */
/*       otherwise -> if len == cap-1 the line is too long: return -2 */
/*                    (never write past buf!), else store the byte    */
/*  - NUL-terminate. If the last stored byte is '\r', drop it so      */
/*    telnet/nc clients work.                                         */
/*  - On -2 the rest of the oversized line is still in the socket.    */
/*    Decide in the CALLER (session.c) what to do. The simplest safe  */
/*    choice is to reply ERR BADCMD and close the connection.         */
/*  - The line may contain NUL bytes sent by a hostile client; the    */
/*    caller will use strtok/sscanf on it, so consider rejecting a    */
/*    line with embedded '\0' here.                                   */
/* ------------------------------------------------------------------ */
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
            if (errno != EAGAIN && errno != EWOULDBLOCK) perror("recv_line");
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
    return -2;
}

/* ------------------------------------------------------------------ */
/* wait_readable(fd, stop_fd)                                         */
/*                                                                    */
/*  Purpose: a client thread idling between commands must (a) not spin*/
/*  (bonus: no busy waiting) and (b) still wake up on Ctrl+C, even    */
/*  though the client sends nothing. A plain blocking recv can't do   */
/*  (b); poll() on two descriptors can.                               */
/*                                                                    */
/*  - Build struct pollfd fds[2]:                                     */
/*       fds[0] = { .fd = fd,      .events = POLLIN }                 */
/*       fds[1] = { .fd = stop_fd, .events = POLLIN }                 */
/*    If stop_fd < 0, pass only 1 entry (nfds = 1).                   */
/*  - Call poll(fds, nfds, -1)  (-1 = wait forever, no CPU use).      */
/*    On EINTR retry. Any other error: perror, return -1.             */
/*  - Check stop_fd FIRST: if fds[1].revents & POLLIN, return 0.      */
/*    (Shutdown has priority over serving one more command.)          */
/*  - Else if fds[0].revents is nonzero (POLLIN, POLLHUP or POLLERR)  */
/*    return 1. Do not try to interpret HUP/ERR here: the following   */
/*    recv() will return 0 or -1 and the session handles it.          */
/*  - The shutdown code writes ONE byte to the pipe and never reads   */
/*    it, so the pipe stays readable and EVERY waiting thread wakes.  */
/*    Do not read from stop_fd here.                                  */
/* ------------------------------------------------------------------ */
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