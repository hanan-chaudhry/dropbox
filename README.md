# Dropbox-Clone File Storage Server

Multi-threaded file storage server in C (POSIX threads and sockets). Clients sign up, log in, then upload, download, delete and list files over a text protocol. Each user has a 1 MB quota.

## 1. Requirements

- Linux, `gcc` with `-std=c11`, ThreadSanitizer and AddressSanitizer support, GNU `make`
- `valgrind` (for `make valgrind`)
- `bash`, `cmp`, `timeout`, `head`, `tr`, `awk`, `find`. The test scripts use bash's `/dev/tcp`, so they will not run under `sh`/`dash`.
- Optional: `nc` for manual tests

## 2. Layout

```
Makefile
README.md
REPORT.md
include/   headers (common.h holds every limit and constant; base64.h is the codec API)
src/       server, session, queues, task, worker, storage, users, net, base64
client/    client.c   (builds to bin/client)
tests/     O0_smoke.sh ... O7_encoding.sh, run_all.sh
```

Build output goes to `bin/` and the `obj*/` trees (`obj/`, `obj_tsan/`, `obj_asan/`). The server writes user files to `storage/<user>/<file>` in its working directory.

## 3. Build

```
make            # builds bin/server and bin/client, with -Wall -Wextra -Werror
make tsan       # same, with -fsanitize=thread  (bin/server_tsan)
make asan       # same, with -fsanitize=address (bin/server_asan)
make clean      # removes objects, binaries and storage/
```

Compiler flags: `-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread`. The build has to produce no warnings.

The client binary is `bin/client`, because a file named `client` cannot sit next to the required `client/` directory.

## 4. Run the server

```
./bin/server <port> <client_threads> <worker_threads>
```

Example: `./bin/server 5555 4 2`

- `port`: 1-65535
- `client_threads`: 1-256, the threads that own sessions
- `worker_threads`: 1-256, the threads that do file work

The server prints `listening on port N` when it is ready. Stop it with Ctrl-C (SIGINT). It stops accepting, finishes or aborts the sessions, joins every thread, frees everything and exits with code 0.

Files are stored under `./storage/` relative to the directory the server is started in. At startup the server rebuilds its metadata and quota usage from that directory. Accounts are kept in memory only, so after a restart users must sign up again while their files remain.

## 5. Protocol

One text line per command, ending in `\n`. Commands are case-sensitive and use single spaces.

| Command | Success | Errors |
|---|---|---|
| `SIGNUP <user> <password>` | `OK signed up` | `ERR EXISTS`, `ERR FULL` |
| `LOGIN <user> <password>` | `OK logged in` | `ERR AUTH` |
| `UPLOAD <filename> <size>` + `<size>` raw bytes | `OK uploaded` | `ERR QUOTA`, `ERR EXISTS`, `ERR SIZE` |
| `UPLOAD <filename> <wire_size> base64` + `<wire_size>` Base64 bytes | `OK uploaded` | `ERR QUOTA`, `ERR EXISTS`, `ERR SIZE`, `ERR BADCMD` |
| `DOWNLOAD <filename>` | `OK <size>` + exactly `<size>` raw bytes | `ERR NOTFOUND` |
| `DOWNLOAD <filename> base64` | `OK <wire_size>` + exactly `<wire_size>` Base64 bytes | `ERR NOTFOUND` |
| `DELETE <filename>` | `OK deleted` | `ERR NOTFOUND` |
| `LIST` | `OK <n>` + `n` lines `<filename> <size>` (raw size) | |
| `QUIT` | `OK bye`, then the server closes | |

The raw protocol is the default and is unchanged. Adding the exact lowercase token `base64` makes the body Base64 (RFC 4648, with `=` padding, no whitespace or line breaks) and makes the declared size the encoded wire length. Example:

```
LOGIN bob pw12345
UPLOAD hello.txt 8 base64
aGVsbG8=
DOWNLOAD hello.txt base64
```

Other replies:
- A known command that needs login, sent before login: `ERR NOAUTH`
- An unknown command, wrong argument count, illegal filename or malformed line: `ERR BADCMD`
- An internal failure: `ERR INTERNAL`

Limits (all in `include/common.h`):
- Quota 1 MB per user, raw file size 1 to 256 KB
- Base64 wire size 1 to `MAX_WIRE_FILE_BYTES` (349528); the decoded size must still be 1 to 256 KB
- Filenames: at most 63 characters from `A-Za-z0-9._-` (no `/`, no `..`)
- Usernames: 3 to 31 letters or digits
- Request lines: at most `MAX_LINE_LEN` bytes

Behaviour worth knowing:
- Uploads never overwrite. A name that already exists gives `ERR EXISTS`.
- A bad upload size (`0`, over the limit, not a number) gives `ERR SIZE` and the server closes the connection.
- A bad Base64 payload consumes its declared wire size, replies `ERR BADCMD` and keeps the session. A payload that decodes to more than 256 KB gives `ERR SIZE` and closes.
- A bad filename after a valid size still consumes the payload, replies `ERR BADCMD` and keeps the session.
- `SIGNUP`/`LOGIN` while already logged in give `ERR BADCMD`.
- `LIST` and raw downloads always use raw byte sizes; only the redirected body is encoded in Base64 mode.

`UPLOAD <filename> <size>` is an assumed syntax (not fixed by the manual).

## 6. Client

```
./bin/client <host> <port>
```
The client reads commands from stdin and prints each reply.

- `UPLOAD`: reads the local file, Base64-encodes it, and sends the encoded size and bytes.
- `DOWNLOAD`: requests Base64, decodes the reply, and saves the original bytes to a local file (atomically via a temporary `.part.<pid>` file and `rename`).

Manual test without the client:
```
./bin/server 5555 4 2 &
printf 'SIGNUP bob pw12345\nLOGIN bob pw12345\nLIST\nQUIT\n' | nc -q1 localhost 5555
kill -INT %1; wait
```
(Use `nc -N` if your `nc` has no `-q`.)

## 7. Tests

Run everything from the project root, after `make`:

```
make test       # all tests, plain build
make tsan       # builds the TSan server; tests run against it with tests/run_all.sh tsan
make asan       # builds the ASan server; tests run against it with tests/run_all.sh asan
make valgrind   # tests against the server under Valgrind
make demo       # prints all three summaries (TSan, ASan and Valgrind)
```

Each test script starts its own server on its own port, runs checks, shuts the server down with SIGINT and prints `PASS`/`FAIL` lines and a final summary. Each exits non-zero on any failure.

On kernels where TSan aborts at startup with `FATAL: ThreadSanitizer: unexpected memory mapping`, `tests/run_all.sh` automatically runs TSan binaries with ASLR disabled via `setarch $(uname -m) -R` (falling back to a plain command if `setarch` is unavailable).

Under `make asan` and `make demo`, every server runs with `-fsanitize=address` and `ASAN_OPTIONS=halt_on_error=1:detect_leaks=1`; `tests/run_all.sh` captures the output and fails on any AddressSanitizer or LeakSanitizer report (O6 asserts the same in its own server log; O7 leaves its output on the console for the same check).

Under `make valgrind` and `make demo`, `tests/run_all.sh` starts every server with `--track-fds=yes` and fails if any scenario exits with more than the three standard descriptors open (`FILE DESCRIPTORS: 3 open (3 std)`), or without emitting that Valgrind report at all. The same assertion is made by `O6_shutdown.sh` for each of its start/stop cases.

| Script | Port | What it checks |
|---|---|---|
| `O0_smoke.sh` | 5599 | start-up, basic protocol, upload vs disk, `../x`, SIGINT with an idle client |
| `O1_single_client.sh` | 5601 | all operations by one client; every reply and download compared with `cmp`; payload that looks like commands; exactly 256 KB; disk agrees |
| `O2_many_client.sh` | 5602 | at least 10 clients at once, each with its own user and the same file names; no cross-delivery |
| `O3_same_user.sh` | 5603 | at least 5 sessions of one user hammering the same names; LIST, disk and quota must agree |
| `O4_quota_race.sh` | 5604 | uploads released at the same instant; exactly the uploads that fit succeed |
| `O5_bad_input.sh` | 5605 | `../x`, bad sizes, long lines, NUL bytes, before login, mid-upload disconnects, stalled upload |
| `O6_shutdown.sh` | 5606 | SIGINT while idle, stalled, under load, with a full client queue; restart on the same port |
| `O7_encoding.sh` | 5607 | raw fallback; Base64 upload/download; `LIST` raw size; invalid Base64 continues; decoded oversize closes; maximum 256 KB file; NUL round trip; cleanup and SIGINT |

Environment variables such as `PORT`, `SRV` (for example a Valgrind wrapper) and the timeouts are described at the top of each script. Under TSan, ASan or Valgrind, raise the timeouts, e.g. `TO=60 XT=60`.

**Warning:** the tests delete `./storage/` in the current directory at start. Do not run them in a directory whose `storage/` you want to keep.

### Sanitizer commands, by hand

```
F="-std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -g -O0 -pthread -Iinclude"
SRC="src/server.c src/session.c src/worker.c src/storage.c src/pqueue.c src/task.c src/queue.c src/users.c src/net.c src/base64.c"

gcc $F -fsanitize=thread $SRC -o bin/server_tsan
SRV="setarch $(uname -m) -R ./bin/server_tsan" TSAN_OPTIONS="exitcode=66" tests/O2_many_client.sh

gcc $F -fsanitize=address $SRC -o bin/server_asan
SRV=./bin/server_asan ASAN_OPTIONS="halt_on_error=1:detect_leaks=1" tests/O2_many_client.sh

SRV="valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=all --track-fds=yes --error-exitcode=99 --log-file=vg.log ./bin/server" tests/O2_many_client.sh
```

Expected: no TSan, ASan or LeakSanitizer reports, `All heap blocks were freed -- no leaks are possible`, and `FILE DESCRIPTORS: 3 open (3 std)` (the automated Valgrind runs assert this fd line for every scenario).

Unit tests for single modules (base64, queue, net, task, pqueue, users, storage, worker, session) are in `tests/*_test.c` and are built and run by `make test` / `tests/run_all.sh`.

## 8. Design in one paragraph

The main thread only calls `accept()` and pushes sockets into a bounded Client Queue. Client threads pop sockets, own the session, build a `Task` and push it into a bounded priority Task Queue, then wait on the task's own condvar. Worker threads take locks, check quota, do the file I/O, update metadata and complete the task. Details, the lock order and the shutdown order are in `REPORT.md`.

## 9. Assumptions and known limitations

- `UPLOAD <filename> <size>` syntax assumed. Client binary is `bin/client`.
- Passwords are stored in plaintext in memory and never logged. Accounts are lost on restart. Files persist.
- A stalled client holds a client thread for up to `SESSION_IO_TIMEOUT_S` seconds, and shutdown waits for it.
- When the Client Queue is full, `accept` blocks, so SIGINT may be delayed.
- After a bad upload size or an over-long line the server closes with unread data, which may reset the connection before the last error line arrives.
- Worst-case disk use is `MAX_USERS` x quota.
- Full list: `REPORT.md` section 8.