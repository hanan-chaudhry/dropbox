/* Assumptions (copy into report):
 *  - Tasks arrive already parsed and size-checked by the session, but the
 *    storage layer validates again, so a bad name still comes back as
 *    ST_BADNAME. The worker trusts neither side.
 *  - LIST: the worker returns only the "<name> <size>\n" lines. The session
 *    counts the '\n' characters to build the "OK <n>" header, so Task needs
 *    no extra field.
 *
 * OWNERSHIP RULE (put a version of this in the report):
 *  - The client thread owns a Task from task_create to task_destroy.
 *  - A worker only BORROWS it between pqueue_pop and task_complete.
 *  - The payload belongs to the Task: the worker READS it and never frees it.
 *    (Check task_destroy in task.c: it should free payload and result.)
 *  - task_complete TAKES the result buffer. The worker must not use or free
 *    it afterwards.
 *  - After task_complete the worker must not read or write the Task AT ALL:
 *    the client wakes up and may destroy it immediately.
 *  - A worker ALWAYS completes every task it pops, with ST_IOERR if nothing
 *    better applies. A task that is popped but never completed leaves a
 *    client thread blocked forever.
 */

#include "worker.h"
#include<stdio.h>
#include"storage.h"
#include"pqueue.h"
/* needs: <errno.h> <stdio.h> <stdlib.h> <string.h> */

/* worker_execute(st, t):
 *   1. Locals first:  TaskStatus rc;  char *out = NULL;
 *                     size_t out_len = 0;  size_t nfiles = 0;
 *      (nfiles is only there because storage_list wants somewhere to put it)
 *   2. switch (t->cmd):
 *        CMD_UPLOAD:   rc = storage_upload(st, t->user, t->filename,
 *                                          t->payload, t->payload_len);
 *        CMD_DOWNLOAD: rc = storage_download(st, t->user, t->filename,
 *                                            &out, &out_len);
 *        CMD_DELETE:   rc = storage_delete(st, t->user, t->filename);
 *        CMD_LIST:     rc = storage_list(st, t->user, &out, &out_len, &nfiles);
 *        default:      rc = ST_IOERR;   (a command we don't know)
 *   3. If rc != ST_OK, out must be NULL. The storage functions promise this.
 *      If you want a belt-and-braces check, put it in the test, not here.
 *   4. task_complete(t, rc, out, out_len).
 *      That is the LAST line that touches t. If task_complete can fail,
 *      check its return and print to stderr; there is nothing else to do.
 *   Exactly one task_complete per call, on every path. Count them.
 *
 * worker_main(arg):
 *   - Cast arg to WorkerCtx *.
 *   - while ((t = pqueue_pop(ctx->tasks)) != NULL) worker_execute(ctx->storage, t);
 *     (pqueue_pop returns void *, so cast it to Task *.)
 *   - NULL means "queue closed AND empty", which is the only way out of the
 *     loop. Do not call pqueue_close here. Shutdown is main's job.
 *   - return NULL. */

void worker_execute(Storage *st, Task *t) {
    if(st == NULL || t == NULL) return;
    TaskStatus rc;  
    char *out = NULL;
    size_t out_len = 0;  size_t nfiles = 0;
    switch(t->cmd) {
        case CMD_UPLOAD:
        rc = storage_upload(st, t->user, t->filename, t->payload, t->payload_len);
        break;
        case CMD_DOWNLOAD:
        rc = storage_download(st, t->user, t->filename, &out, &out_len);
        break;
        case CMD_DELETE:
        rc = storage_delete(st, t->user, t->filename);
        break;
        case CMD_LIST:
        rc = storage_list(st, t->user, &out, &out_len, &nfiles);
        break;
        default:
        rc = ST_IOERR;
        break;
    }
    if(rc != ST_OK) {
        fprintf(stderr, "[Error] worker_execute %d : %d\n", t->cmd, rc);
    }
    task_complete(t, rc, out, out_len);
}
void *worker_main(void *arg) {
    WorkerCtx* ctx = (WorkerCtx*)arg;
    Task* t;
    while((t = (Task*)pqueue_pop(ctx->tasks)) != NULL) {
        worker_execute(ctx->storage, t);
    }
    return NULL;
}