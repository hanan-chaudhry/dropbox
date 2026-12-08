#ifndef WORKER_H
#define WORKER_H

#include"common.h"

/* Everything a worker thread needs. The struct must outlive the threads
 * (it lives inside the server struct, never on a loop's stack frame). */


/* Do the work for one task and complete it exactly once.
 * After this returns the caller must not touch t (the client may free it). */
void worker_execute(Storage *st, Task *t);

/* Thread body: arg is a WorkerCtx*. Returns NULL when the queue is closed
 * and drained. */
void *worker_main(void *arg);

#endif