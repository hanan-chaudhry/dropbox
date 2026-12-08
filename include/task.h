#ifndef TASK_H
#define TASK_H

#include <pthread.h>
#include <stddef.h>
#include"../include/common.h"
Task *task_create(Command cmd, const char *user, const char *filename, char *payload, size_t payload_len);
void task_complete(Task *t, int status, char *result, size_t result_len);
void task_wait(Task *t);
void task_destroy(Task *t);

#endif