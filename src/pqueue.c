#include "pqueue.h"
#include <errno.h>
#include<unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int pqueue_init(PQueue *q, size_t cap) {
    if(q == NULL || cap == 0) {
        errno = EINVAL;
        return -1;
    } 
    q->entries = calloc(cap, sizeof(PQEntry));
    if(q->entries == NULL) return -1;
    q->cap = cap;
    q->closed = 0;
    q->count = 0;
    q->next_seq = 0;
    int rc = pthread_mutex_init(&q->lock, NULL);
    if(rc != 0) {
        free(q->entries);
        q->entries = NULL;
        errno = rc;
        return -1;
    }
    rc = pthread_cond_init(&q->not_empty, NULL);
    if(rc != 0) {
        pthread_mutex_destroy(&q->lock);
        free(q->entries);
        q->entries = NULL;
        errno = rc;
        return -1;
    }
    rc = pthread_cond_init(&q->not_full, NULL);
    if(rc != 0) {
        pthread_cond_destroy(&q->not_empty);
        pthread_mutex_destroy(&q->lock);
        free(q->entries);
        q->entries = NULL;
        errno = rc;
        return -1;
    }
    return 0;
}
void pqueue_destroy(PQueue *q) {
    if(q == NULL) return;
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->not_empty);
    pthread_cond_destroy(&q->not_full);
    free(q->entries);
    q->entries = NULL;
}
int pqueue_push(PQueue *q, void *item, int priority) {
    if(item == NULL || priority < 0 || priority > PQ_MAX_PRIORITY) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&q->lock);
    while(q->count == q->cap && !q->closed) {
        pthread_cond_wait(&q->not_full, &q->lock);
    }
    if (q->closed) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    PQEntry *e = &q->entries[q->count++];
    e->item = item;
    e->seq = q->next_seq++;
    e->key = e->seq + (uint64_t)priority * AGING_STEP;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}
void* pqueue_pop(PQueue *q) {
    pthread_mutex_lock(&q->lock);
    while(q->count == 0 && !q->closed)
        pthread_cond_wait(&q->not_empty, &q->lock);
    if (q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }
    ssize_t idx = -1;
    uint64_t maxx = UINT64_MAX;
    for(size_t i = 0;i < q->count;i++) {
        if(q->entries[i].key < maxx || (idx >= 0 && q->entries[i].key == maxx && q->entries[i].seq < q->entries[idx].seq)) {
            maxx = q->entries[i].key;
            idx = i;
        }
    }
    if(idx == -1) {
        pthread_cond_signal(&q->not_full);
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }
    void* item = q->entries[idx].item;
    q->entries[idx].key = q->entries[--q->count].key;
    q->entries[idx].seq = q->entries[q->count].seq;
    q->entries[idx].item = q->entries[q->count].item;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->lock);
    return item;
}
void pqueue_close(PQueue *q) {
    if(q == NULL) return;
    pthread_mutex_lock(&q->lock);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}