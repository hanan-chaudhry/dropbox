#include "worker.h"
#include<stdio.h>
#include"storage.h"
#include"pqueue.h"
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