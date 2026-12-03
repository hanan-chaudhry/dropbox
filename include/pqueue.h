#ifndef PQUEUE_H
#define PQUEUE_H

#include <pthread.h>
#include <stddef.h>
#include "../include/common.h"
/* BONUS: bounded, thread-safe priority queue with starvation prevention.
 * Same contract as Queue (queue.h):
 *  - items are opaque NON-NULL pointers; NULL from pop = "closed and empty"
 *  - the queue never owns items; after a failed push the caller keeps the item
 *  - close() is idempotent; destroy() only after all users are joined and
 *    the queue is drained
 *
 * ORDERING (aging with a logical clock, no time syscalls):
 *   push:  seq = next_seq++            (under the lock, at insertion)
 *          key = seq + priority * AGING_STEP
 *   pop:   remove the entry with the smallest key; ties: smaller seq.
 *   The key never changes, so there is no subtraction and no underflow.
 *   STARVATION BOUND: a task pushed with priority p can be overtaken by at
 *   most p * AGING_STEP - 1 tasks pushed after it (any later task with
 *   seq >= seq0 + p*AGING_STEP has a larger key). Within one priority the
 *   order is FIFO.
 *   Limitation (report): the bound holds for tasks INSIDE the queue. The
 *   order in which blocked producers get in when the queue is full is up to
 *   the condvar and is not priority-aware.
 */

/* Highest valid priority number (lowest urgency). Must equal PRIO_LOW in
 * task.h (checked by a _Static_assert in the test). 0 = most urgent. */

int   pqueue_init(PQueue *q, size_t cap);    /* 0 = ok, -1 = error (perror'd) */
void  pqueue_destroy(PQueue *q);

/* 0 = ok, -1 = failure. errno = EINVAL for NULL item or priority outside
 * [0, PQ_MAX_PRIORITY]; no errno change when the queue is closed.
 * Blocks while full. On -1 the caller still owns item. */
int   pqueue_push(PQueue *q, void *item, int priority);

void *pqueue_pop(PQueue *q);                 /* blocks; NULL = closed and empty */
void  pqueue_close(PQueue *q);               /* wakes every waiting thread      */

#endif /* PQUEUE_H */