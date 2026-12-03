#ifndef QUEUE_H
#define QUEUE_H
#include <pthread.h>
#include<stdlib.h>
#include<stdio.h>

typedef struct {
    void **items;
    size_t head, tail, count, cap;
    int closed;
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
} Queue;
int queue_init(Queue *q, size_t cap);
void queue_destroy(Queue *q);
int queue_push(Queue *q, void *item);
void *queue_pop(Queue *q);
void queue_close(Queue *q);
#endif