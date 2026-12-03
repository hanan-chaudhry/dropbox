/* Assumptions (copy into the report):
 *  - Capacity is small (QUEUE_CAPACITY = 64), so a linear scan for the
 *    minimum key is cheaper and much simpler than a heap. O(cap) per pop.
 *  - next_seq is uint64_t and only touched under q->lock: no atomics, and
 *    wraparound (2^64 pushes) is not a practical concern.
 */
#include "pqueue.h"

#include <errno.h>
#include<unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* pqueue_init(q, cap)                                                */
/*  Same shape as queue_init:                                         */
/*  - q == NULL or cap == 0 -> errno = EINVAL, perror, return -1.     */
/*  - entries = calloc(cap, sizeof(struct PQEntry)); check it.        */
/*  - count = 0, cap, next_seq = 0, closed = false.                   */
/*  - mutex_init, then each cond_init. They return the error CODE:    */
/*    print with strerror, undo in REVERSE order, free entries,       */
/*    return -1.                                                      */
/* ------------------------------------------------------------------ */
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
    pthread_mutex_init(&q->lock, NULL);
    pthread_cond_init(&q->not_empty, NULL);
    pthread_cond_init(&q->not_full, NULL);
    return 0;
}

/* ------------------------------------------------------------------ */
/* pqueue_destroy(q)                                                  */
/*  - NULL-safe. Destroy both condvars and the mutex, free(entries),  */
/*    set entries = NULL. Does NOT free items (not owned).            */
/* ------------------------------------------------------------------ */
void pqueue_destroy(PQueue *q) {
    if(q == NULL) return;
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->not_empty);
    pthread_cond_destroy(&q->not_full);
    free(q->entries);
    q->entries = NULL;
}

/* ------------------------------------------------------------------ */
/* pqueue_push(q, item, priority)                                     */
/*  - VALIDATE BEFORE LOCKING: item == NULL, priority < 0 or          */
/*    priority > PQ_MAX_PRIORITY -> errno = EINVAL, return -1.        */
/*    (A negative int cast to uint64_t would give a gigantic key and  */
/*    starve the task forever: that is why the range check matters.)  */
/*  - lock; while (count == cap && !closed) wait on not_full.         */
/*  - if closed: unlock, return -1 (caller keeps item).               */
/*  - Assign seq AT INSERTION, inside the lock, after the wait:       */
/*        e->seq = q->next_seq++;                                     */
/*        e->key = e->seq + (uint64_t)priority * AGING_STEP;          */
/*        e->item = item;   q->entries[q->count++] = *e               */
/*    No ring buffer needed: entries is unordered, count is the end.  */
/*  - cond_signal(not_empty) while holding the lock; unlock; return 0.*/
/* ------------------------------------------------------------------ */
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
    e->item = item;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

/* ------------------------------------------------------------------ */
/* pqueue_pop(q)                                                      */
/*  - lock; while (count == 0 && !closed) wait on not_empty.          */
/*  - count == 0 here means closed and drained: unlock, return NULL.  */
/*    (After close, remaining items are still handed out, in order.)  */
/*  - Scan i = 0..count-1 for the best entry: smaller key wins; equal */
/*    key -> smaller seq wins. (Equal keys DO happen: seq 0 / HIGH-   */
/*    -less ties like seq 0 + 2*STEP == seq 2*STEP + 0.)              */
/*  - Save its item. Remove it in O(1): copy the LAST entry into its  */
/*    slot, count--. Array order is irrelevant because key/seq are    */
/*    stored in each entry.                                           */
/*  - cond_signal(not_full) while holding the lock; unlock; return.   */
/* ------------------------------------------------------------------ */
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
        if(q->entries[i].key < maxx || (q->entries[i].key == maxx && q->entries[i].seq < q->entries[idx].seq)) {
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

/* ------------------------------------------------------------------ */
/* pqueue_close(q)                                                    */
/*  - lock; closed = true; cond_BROADCAST both not_empty and not_full;*/
/*    unlock. Idempotent. Same reasoning as queue_close: every waiter */
/*    must wake, signal would strand the rest.                        */
/* ------------------------------------------------------------------ */
void pqueue_close(PQueue *q) {
    if(q == NULL) return;
    pthread_mutex_lock(&q->lock);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}