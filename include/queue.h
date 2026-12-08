#ifndef QUEUE_H
#define QUEUE_H
#include <pthread.h>
#include<stdlib.h>
#include<stdio.h>
#include"common.h"

int queue_init(Queue *q, size_t cap);
void queue_destroy(Queue *q);
int queue_push(Queue *q, void *item);
void *queue_pop(Queue *q);
void queue_close(Queue *q);
#endif