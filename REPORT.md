## 1. Architecture and data flow

```
 accept() ──► Client Queue ──► Client thread ──► Task Queue ──► Worker thread
 (main only)   (bounded,        (owns socket,    (bounded,       (locks, quota,
                fds)              parses, waits)   priority)       file I/O)
                                      ▲                               │
                                      └──── task_complete() ◄─────────┘
                                           (per-task mutex + condvar)
```

- **Main** only calls `accept()` and pushes the fd into the Client Queue. It never reads a socket.
- **Client threads** (N, from the command line) pop a socket and own the whole session: signup/login, read a line, validate it, build a `Task`, push it, wait for the result and reply. Only client threads touch sockets, and they do no file work.
- **Worker threads** (M, from the command line) pop a `Task`, run the file operation under `storage/<user>/<file>`, update the metadata and complete the task.
- **Encoding (bonus):** Base64 is opt-in per request at the session boundary. The exact token `base64` after the size (UPLOAD) or filename (DOWNLOAD) switches the redirected body; the worker and storage only ever see raw bytes. Files at rest, quota accounting and `LIST` sizes therefore stay raw. The wire limit is `MAX_WIRE_FILE_BYTES = 4 * ceil(MAX_FILE_BYTES / 3) = 349528`, and the decoded size is still limited to 262144.
- **Backpressure:** both queues are bounded. A full Client Queue blocks `accept()`'s producer. A full Task Queue blocks the client thread, which then stops reading its client.
- **Priority (bonus):** the Task Queue pops the entry with the smallest key `seq + priority * AGING_STEP`. LIST/DELETE are high priority and UPLOAD/DOWNLOAD are normal. A low-priority task can be overtaken by fewer than `priority * AGING_STEP` later tasks, so it cannot starve. The key uses a logical counter, not timestamps.

**Primitives used:**

| Where | Primitive |
|---|---|
| Client Queue, Task Queue | one mutex + two condvars (not-full, not-empty) |
| Task (result hand-off) | one mutex + one condvar + `done` flag |
| User table | `pthread_rwlock_t` (login = read, signup = write) |
| Storage table | `pthread_rwlock_t` over the per-user stores |
| Per-user store | `pthread_mutex_t` |
| Shutdown wake-up | self-pipe (`poll` on it), no extra lock |

Semaphores are not used. C11 atomics are used only in the tests.

## 2. P1: delivering a result to the right client

Each `Task` carries its own mutex, condvar and `done` flag. The client thread creates the task and keeps the pointer. After pushing it, the client calls `task_wait(t)`, which locks and does `while (!t->done) pthread_cond_wait(...)`. The worker calls `task_complete(t, ...)`, which locks, sets the status and result, sets `done = 1`, signals, and unlocks.

- **Why a result can't go to the wrong client:** the worker gets the pointer from the queue and the client waits on that same object. No ID is looked up, so no table can mix results up, even for several sessions of one user.
- **Why a result can't be lost:** `done` is tested under the lock. If the worker finishes before the client waits, the client sees `done == 1` and never sleeps. A signal sent before the wait is not lost.
- **Ownership:** the client creates and destroys the task, exactly once, after `task_wait`. The worker only borrows it between pop and `task_complete`, and always completes it (`ST_IOERR` on failure), so a client never waits for a task nobody will finish.
- **Trade-off:** one mutex + condvar per request costs a little memory and init time. In return there is no shared result table, no global lock and no thundering herd. A global condvar would wake every waiter on every completion.

## 3. P2: concurrency control for same-user operations

**Lock order (one comment block near the lock definitions in the code):**

```
Storage.rwlock (read)  →  UserStore.mutex        (the only nesting)
Queue/PQueue mutex, Task mutex, UserTable rwlock : leaf locks, never held while taking another lock
```

- **Storage rwlock** protects the table of per-user stores (creating a user's store takes the write lock). **UserStore mutex** protects that user's `used`, `reserved`, `nfiles` and file list.
- **Granularity:** per-user locking means workers on different users never contend. Same-user operations are serialised only for the short metadata step, and the disk write happens with no lock held.
- **Quota race:** UPLOAD works in three phases. (1) Under the user lock, check the name and `used + reserved + size <= quota`, add a PENDING entry and increase `reserved`. (2) With no lock, write `~name`, close it and `rename()` it. (3) Under the lock, mark the entry READY and move `reserved` into `used`, or roll back on failure. Two concurrent uploads therefore can't both pass the quota check on the same free space, and the same name can't be created twice. The invariant is: quota used = sum of file sizes = bytes on disk.
- **Deadlock freedom:** there is a fixed lock order and no thread waits for a lock while holding a leaf lock, so there is no cycle. Locks are never held across blocking I/O or `task_wait`.
- **DOWNLOAD vs DELETE:** a download reads the whole file into memory and relies on POSIX `unlink` semantics, so a concurrent delete can't tear a read.

## 4. P3: how threads wait (no busy-waiting)

- Queues and task completion wait on condvars.
- Client threads waiting for a command use `poll()` on the socket and the stop pipe, with no timeout and no polling loop.
- `accept()` and `poll()` block in the kernel. Socket reads and writes use `SO_RCVTIMEO`/`SO_SNDTIMEO`, so a stalled peer costs a bounded wait.
- No thread sleeps in a loop or spins on a flag. 

## 5. Shutdown and disconnects

**SIGINT:** a `sigaction` handler (no `SA_RESTART`) only writes one byte to a self-pipe. `accept_loop` polls the listener and the pipe, sees the byte and returns. `server_shutdown` then runs in this order:

1. write the stop byte, close the listening socket;
2. `queue_close(client_q)`. Queued fds are drained and closed. Clients waiting in `poll` wake on the pipe;
3. **join the client threads first**, so no client can still be waiting on a Task;
4. `pqueue_close(task_q)`. Workers drain the remaining tasks, then see "closed" and exit;
5. join the workers, destroy the queues, user table and storage, close the pipe.

Why this order: if the task queue were closed first, a client could be left in `task_wait` forever for a task that was never completed. Joining clients first guarantees every outstanding task is completed.

**Disconnects:** `send` uses `MSG_NOSIGNAL` and SIGPIPE is ignored. A mid-upload disconnect makes `recv_all` fail, and the session ends silently and frees its buffer. A reservation is only created after the whole payload is received, so a half-sent upload leaves no quota or file behind.

## 6. Validation and assumptions

- Quota 1 MB per user, files at most 256 KB, names at most 63 chars of `[A-Za-z0-9._-]`, usernames 3–31 alphanumeric. Every size, length and count from the network is checked.
- Base64 mode is opt-in and validated strictly: RFC 4648 alphabet, mandatory `=` padding, canonical final bits, no whitespace or line breaks, and a wire size of 1 to 349528. A malformed body consumes its declared wire size and replies `ERR BADCMD`; a body that decodes past 262144 bytes gives `ERR SIZE` and closes. Invalid mode words fall through to `ERR BADCMD` without consuming a payload.
- Passwords are never logged. They are stored in plaintext in memory (see limitations).
- Assumptions: `UPLOAD <filename> <size>` is the chosen syntax (not fixed by the manual). Uploads never overwrite (`ERR EXISTS`). A size of 0 gives `ERR SIZE`. A bad name after a valid size consumes the payload and replies `ERR BADCMD`. A known command before login gives `ERR NOAUTH` and an unknown word gives `ERR BADCMD`. Extensions: `ERR INTERNAL`, `ERR FULL`.
- Metadata is kept in memory and rebuilt from `storage/` at startup. Accounts are in memory only and are lost on restart.

## 7. Testing

Tests 00–07 in `tests/` cover the following: single client with `cmp`, 12 concurrent users, 6 sessions of one user, a quota race (exact success counts), bad input, SIGINT shutdown at several points, and the opt-in Base64 protocol (raw fallback, invalid input, decoded oversize, maximum 256 KB file, NUL round trip, cleanup). `tests/base64_test.c` covers the codec in isolation. `make test` runs the plain integration suite and the unit tests under plain, ASan and Valgrind.

## 8. Known limitations

- A client that stalls mid-transfer holds a client thread for up to one I/O timeout (`SESSION_IO_TIMEOUT_S`). `SO_RCVTIMEO` is per call, so a slow-drip client can hold a thread longer. Shutdown waits for it; `O6_shutdown.sh` measured 4.7 s for a stalled upload.
- With few client threads, idle logged-in clients can occupy all of them. There is no idle timeout between commands.
- The main thread can block in `queue_push` while the Client Queue is full, so SIGINT is delayed until space frees up; `O6_shutdown.sh` scenario Q1 measured 57 ms with a full queue.
- After an over-long line or bad upload size the server closes with unread bytes pending, which can send an RST that discards the final error line.
- Plaintext passwords and accounts lost on restart. Worst-case disk use is `MAX_USERS × quota`. Files skipped at startup stay on disk but are unlisted. A payload sent after a `NOAUTH` UPLOAD is not consumed.
- The largest accepted Base64 request is 349528 encoded bytes, about 4/3 of the 256 KB raw limit; decoded content is still capped at 262144 bytes.
- Blocked producers on the Task Queue are not woken in priority order.