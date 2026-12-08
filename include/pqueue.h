#ifndef PQUEUE_H
#define PQUEUE_H
#include <pthread.h>
#include <stddef.h>
#include "../include/common.h"
int pqueue_init(PQueue *q, size_t cap);
void pqueue_destroy(PQueue *q);
int pqueue_push(PQueue *q, void *item, int priority);
void *pqueue_pop(PQueue *q);
void pqueue_close(PQueue *q);
#endif