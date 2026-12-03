#ifndef TASK_H
#define TASK_H

#include <pthread.h>
#include <stddef.h>
#include"../include/common.h"
/* Problem 1, option A: per-task mutex + condvar + done flag.
 *
 * LIFECYCLE
 *   client thread: task_create -> (set priority) -> queue_push -> task_wait
 *                  -> read status/result -> reply on socket -> task_destroy
 *   worker:        queue_pop -> do the work -> task_complete   (LAST touch)
 *
 * OWNERSHIP (write this in the report)
 *   - The client thread owns the Task from task_create to task_destroy.
 *   - On success task_create takes ownership of `payload`; on failure it
 *     returns NULL and the CALLER still owns (and must free) `payload`.
 *   - task_complete takes ownership of `result`.
 *   - task_destroy frees payload, result and the Task. Nobody else frees.
 *   - If queue_push fails (queue closed) the client thread still owns the
 *     Task: it calls task_destroy and replies with an error.
 *   - After task_complete returns, the worker must NEVER touch the Task:
 *     the client may free it at that instant.
 *
 * FIELD ACCESS RULES
 *   - cmd/user/filename/payload/payload_len/priority/enqueued_at are set
 *     before the push and read-only afterwards (the queue's mutex gives
 *     the worker a happens-before edge).
 *   - status/result/result_len are written by the worker inside
 *     task_complete and read by the client only after task_wait returned
 *     (the task mutex gives that edge). No extra locking needed.
 */

/* Returns NULL on failure (errno set: EINVAL bad args, ENOMEM malloc).
 * On failure `payload` is NOT consumed. filename may be NULL (LIST) and is
 * then stored as "". payload may be NULL only if payload_len == 0. */
Task *task_create(Command cmd, const char *user, const char *filename,
                  char *payload, size_t payload_len);

/* Called by the worker exactly once per task. Takes ownership of result
 * (may be NULL). Do not touch `t` after this returns. */
void task_complete(Task *t, int status, char *result, size_t result_len);

/* Blocks (no spinning) until task_complete has run. Returns immediately if
 * it already ran. May be called more than once. */
void task_wait(Task *t);

/* Frees payload, result, the sync objects and the Task. NULL-safe. Only the
 * owning client thread calls it, and only after task_wait (or if the task
 * was never pushed / the push failed). */
void task_destroy(Task *t);

#endif /* TASK_H */