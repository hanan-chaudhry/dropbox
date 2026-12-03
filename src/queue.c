#include "../include/queue.h"
int queue_init(Queue *q, size_t cap) {
    if(q == NULL || cap < 1) {
        perror("queue_init");
        return -1;
    }
    q->items = calloc(cap, sizeof(void*));
    if (q->items == NULL) {
        perror("queue_init: calloc");
        return -1;
    }
    q->head = q->tail = q->count = 0;
    q->cap = cap;
    q->closed = 0;
    int st = pthread_mutex_init(&q->lock, NULL);
    if (st != 0) {
        perror("queue_init: pthread_mutex_init");
        free(q->items);
        return -1;
    }
    st = pthread_cond_init(&q->not_empty, NULL);
    if (st != 0) {
        perror("queue_init: pthread_cond_init(not_empty)");
        pthread_mutex_destroy(&q->lock);
        free(q->items);
        return -1;
    }
    st = pthread_cond_init(&q->not_full, NULL);
    if (st != 0) {
        perror("queue_init: pthread_cond_init(not_full)");
        pthread_cond_destroy(&q->not_empty);
        pthread_mutex_destroy(&q->lock);
        free(q->items);
        return -1;
    }
    return 0;
}
void queue_destroy(Queue *q) {
    if (q == NULL)
        return;
    pthread_cond_destroy(&q->not_full);
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->lock);
    free(q->items);
    q->items = NULL;
}
int queue_push(Queue *q, void *item) {
    if (item == NULL) {
        return -1;
    }
    pthread_mutex_lock(&q->lock);
    while (q->count == q->cap && !q->closed)
        pthread_cond_wait(&q->not_full, &q->lock);
    if (q->closed) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    q->items[q->tail] = item;
    q->tail = (q->tail + 1) % q->cap;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}
void *queue_pop(Queue *q) {
    pthread_mutex_lock(&q->lock);
    while (q->count == 0 && !q->closed)
        pthread_cond_wait(&q->not_empty, &q->lock);
    if (q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }
    void *item = q->items[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->lock);
    return item;
}
void queue_close(Queue *q) {
    pthread_mutex_lock(&q->lock);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}