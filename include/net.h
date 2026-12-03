#ifndef NET_H
#define NET_H
#include<stdlib.h>
int recv_all(int fd, void *buf, size_t len);
int send_all(int fd, const void *buf, size_t len);
int recv_line(int fd, char *buf, size_t cap);
int wait_readable(int fd, int stop_fd);
#endif