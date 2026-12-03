/* Assumptions (copy into the report):
 *  - Exactly one thread ever waits on a given Task (its client thread) and
 *    exactly one worker completes it.
 *  - pthread_mutex_lock/unlock/cond_signal are not checked (they cannot fail
 *    on a valid default mutex); init calls ARE checked.
 */
#include "../include/task.h"
#include "../include/common.h"
#include<unistd.h>
#include <errno.h>
#include <stdlib.h>
#include<stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* task_create(cmd, user, filename, payload, payload_len)             */
/*                                                                    */
/*  Validate first, allocate after, so failure paths are trivial:     */
/*  - user == NULL                       -> errno = EINVAL, return NULL*/
/*  - payload == NULL && payload_len > 0 -> EINVAL, NULL               */
/*  - treat filename == NULL as ""                                    */
/*  - user length  >= TASK_USER_SIZE      -> EINVAL, NULL             */
/*  - filename len >= TASK_FILENAME_SIZE  -> EINVAL, NULL             */
/*    REJECT, do not truncate: silently shortening a name would change*/
/*    what the client asked for (two different names could collide).  */
/*    The session validates already; this is defence in depth.        */
/*    (strlen is fine: both inputs are NUL-terminated by the caller.) */
/*  - calloc(1, sizeof(Task)); NULL -> perror, return NULL (ENOMEM).  */
/*    calloc gives you result = NULL, result_len = 0, done = 0,       */
/*    status = ST_OK for free.                                        */
/*  - copy user and filename with memcpy of strlen+1 (already checked */
/*    to fit), set cmd, payload, payload_len.                         */
/*  - priority = PRIO_NORMAL (the session may change it BEFORE push). */
/*  - clock_gettime(CLOCK_MONOTONIC, &t->enqueued_at); check it.      */
/*  - pthread_mutex_init, then pthread_cond_init. They return the     */
/*    error CODE (errno is not set): print it with strerror, and undo */
/*    in reverse order (destroy the mutex if the condvar init fails,  */
/*    then free the Task). Return NULL.                               */
/*  - NEVER free `payload` on a failure path: it still belongs to the */
/*    caller. Only free it on success paths, via task_destroy.        */
/* ------------------------------------------------------------------ */
Task *task_create(Command cmd, const char *user, const char *filename, char *payload, size_t payload_len) {
    if (user == NULL || (payload == NULL && payload_len > 0)) {
        errno = EINVAL;
        return NULL;
    }
    if (filename == NULL)
        filename = "";
    size_t user_len = strlen(user);
    size_t file_len = strlen(filename);
    if (user_len < MIN_USERNAME_LEN || user_len >= MAX_USERNAME_LEN || file_len >= MAX_FILENAME_LEN) {
        errno = EINVAL;
        return NULL;
    }
    Task *t = calloc(1, sizeof(Task));
    if (t == NULL) {
        perror("task_create: calloc");
        return NULL;
    }
    memcpy(t->user, user, user_len + 1);
    memcpy(t->filename, filename, file_len + 1);
    t->cmd = cmd;
    t->payload = payload;
    t->payload_len = payload_len;
    t->priority = PRIO_NORMAL;
    int rc = pthread_mutex_init(&t->lock, NULL);
    if (rc != 0) {
        perror("task_create: pthread_mutex_init:");
        free(t);
        return NULL;
    }
    rc = pthread_cond_init(&t->done_cv, NULL);
    if (rc != 0) {
        perror("task_create: pthread_cond_init:");
        pthread_mutex_destroy(&t->lock);
        free(t);
        return NULL;
    }
    return t;
}

/* ------------------------------------------------------------------ */
/* task_complete(t, status, result, result_len)                       */
/*                                                                    */
/*  - lock(&t->lock)                                                  */
/*  - t->status = status; t->result = result; t->result_len = len;    */
/*  - t->done = 1;                                                    */
/*  - pthread_cond_signal(&t->done_cv)   <-- BEFORE the unlock!       */
/*  - unlock(&t->lock)                                                */
/*                                                                    */
/*  WHY signal while holding the lock: as soon as the client sees     */
/*  done == 1 it may task_destroy (destroying the condvar and freeing */
/*  the Task). If you unlocked first and signalled afterwards, the    */
/*  client could free the condvar between your unlock and your signal:*/
/*  a use-after-free that only shows up under load (ASan/TSan do).    */
/*  The client cannot leave task_wait until it re-acquires the mutex, */
/*  so signal-then-unlock is safe. After unlock, touch nothing.       */
/*  signal (not broadcast) is enough: exactly one waiter exists.      */
/*  Calling it twice for one task is a bug in the caller.             */
/* ------------------------------------------------------------------ */
void task_complete(Task *t, int status, char *result, size_t result_len) {
    pthread_mutex_lock(&t->lock);
    t->status = status;
    t->result = result;
    t->result_len = result_len;
    t->done = 1;
    pthread_cond_signal(&t->done_cv);
    pthread_mutex_unlock(&t->lock);
}

/* ------------------------------------------------------------------ */
/* task_wait(t)                                                       */
/*                                                                    */
/*  - lock(&t->lock)                                                  */
/*  - while (!t->done) pthread_cond_wait(&t->done_cv, &t->lock);      */
/*  - unlock(&t->lock)                                                */
/*                                                                    */
/*  This is what makes a "lost wakeup" impossible: if the worker      */
/*  finished first, done is already 1 and we never wait; if we wait   */
/*  first, the signal wakes us. `while`, never `if` (spurious wakeups)*/
/*  and never a sleep/poll loop (that would be busy waiting).         */
/* ------------------------------------------------------------------ */
void task_wait(Task *t) {
    pthread_mutex_lock(&t->lock);
    while(!t->done) {
        pthread_cond_wait(&t->done_cv, &t->lock);
    }
    pthread_mutex_unlock(&t->lock);
}

/* ------------------------------------------------------------------ */
/* task_destroy(t)                                                    */
/*                                                                    */
/*  - t == NULL -> return (so cleanup paths can call it blindly).     */
/*  - free(t->payload); free(t->result);   (free(NULL) is fine)       */
/*  - pthread_cond_destroy, pthread_mutex_destroy, free(t).           */
/*  - The caller guarantees nobody else uses the task any more: it is */
/*    either completed-and-waited, or it was never visible to a       */
/*    worker.                                                         */
/* ------------------------------------------------------------------ */
void task_destroy(Task *t) {
    if(t == NULL) return;
    pthread_mutex_destroy(&t->lock);
    pthread_cond_destroy(&t->done_cv);
    free(t->payload);
    free(t->result);
    free(t);
}