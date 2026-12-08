#ifndef COMMON_H
#define COMMON_H

#define AGING_STEP 16
#define ROOT_SIZE 256
#define PQ_MAX_PRIORITY 2
#define MAX_PASSWORD_LEN 64
#define MAX_USERNAME_LEN 32
#define MIN_USERNAME_LEN 3
#define QUEUE_CAPACITY 32
#define MIN_PASSWORD_LEN 2
#define MAX_FILENAME_LEN 63
#define MIN_FILENAME_LEN 1
#define MAX_ARGS 5
#define USER_QUOTA_BYTES (1024 * 1024)
#define MAX_FILE_BYTES (256 * 1024)
#define MAX_USERS 1024
#define MAX_FILES_PER_USER 256
#define SESSION_IO_TIMEOUT_S 30
#define MAX_LINE_LEN 256
#include<stdint.h>
#include<pthread.h>

typedef enum {
    USERS_OK = 0,
    USERS_EXISTS,     /* signup: name taken */
    USERS_AUTH,       /* login: unknown user OR wrong password (same answer) */
    USERS_INVALID,    /* bad username/password format */
    USERS_ERROR,       /* internal failure (malloc, lock) */
    USERS_FULL
} UsersResult;

typedef enum { 
    CMD_UPLOAD, 
    CMD_DOWNLOAD, 
    CMD_DELETE, 
    CMD_LIST 
} Command;

/* BONUS (priorities): lower number = served first. */
typedef enum { 
    PRIO_HIGH = 0, 
    PRIO_NORMAL = 1, 
    PRIO_LOW = 2 
} Priority;

/* Worker -> client status. The client thread maps these to ERR_* strings.
 * A worker must ALWAYS complete the task, even on failure (ST_IOERR),
 * otherwise the client waits forever. */
typedef enum { 
    ST_OK = 0, 
    ST_EXISTS, 
    ST_QUOTA, 
    ST_SIZE,
    ST_NOTFOUND, 
    ST_IOERR,
    ST_BADNAME
} TaskStatus;

typedef enum { 
    FILE_PENDING = 0, 
    FILE_READY 
} FileState;

typedef struct {
    Command cmd;
    char    user[MAX_USERNAME_LEN + 1];
    char    filename[MAX_FILENAME_LEN + 1];
    char   *payload;            /* UPLOAD: bytes read from the socket      */
    size_t  payload_len;
    /* ---- bonus: priority queue ---- */
    int             priority;
    uint64_t timer;
    /* ---- filled in by the worker (inside task_complete) ---- */
    int     status;             /* a TaskStatus                            */
    char   *result;             /* DOWNLOAD bytes / LIST text (malloc'd)   */
    size_t  result_len;
    /* ---- completion signalling ---- */
    pthread_mutex_t lock;       /* protects done (and publishes the result) */
    pthread_cond_t  done_cv;    /* client waits here                        */
    int             done;       /* STATE, not an event: wait with while     */
} Task;
typedef struct {
    void **items;
    size_t head, tail, count, cap;
    int closed;
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
} Queue;
typedef struct {
    void     *item;
    uint64_t  key;      /* seq + priority * AGING_STEP, fixed at push */
    uint64_t  seq;      /* tie-break: smaller = pushed earlier        */
} PQEntry;/* defined in pqueue.c */

typedef struct {
    PQEntry  *entries;            /* unordered array, `count` used */
    size_t           count, cap;
    uint64_t         next_seq;           /* logical clock, under lock     */
    int             closed;
    pthread_mutex_t  lock;
    pthread_cond_t   not_empty;
    pthread_cond_t   not_full;
} PQueue;

typedef struct {
    char name[MAX_USERNAME_LEN + 1];
    char pass[MAX_PASSWORD_LEN + 1];
} User;

typedef struct {
    User *items;
    size_t count;
    pthread_rwlock_t lock;
} UserTable;
typedef struct {
    char name[MAX_FILENAME_LEN + 1];
    size_t size;
    FileState state;
} FileEntry;

typedef struct {
    char name[MAX_USERNAME_LEN + 1];
    pthread_mutex_t lock;         /* protects everything below */
    size_t used;                  /* sum of READY sizes */
    size_t reserved;              /* sum of PENDING sizes */
    size_t nfiles;
    FileEntry files[MAX_FILES_PER_USER];
} UserStore;

typedef struct {
    char root[ROOT_SIZE + 1];
    UserStore *stores[MAX_USERS];
    size_t nstores;
    pthread_rwlock_t lock;        /* protects stores[], nstores */
} Storage;

typedef struct {
    PQueue  *tasks;
    Storage *storage;
} WorkerCtx;

typedef struct {
    Queue  *clients;    /* accepted sockets, stored as fd + 1 */
    PQueue *tasks;
    UserTable  *users;      /* rename to whatever your users.h calls it */
    int     stop_fd;    /* READ end of the stop pipe. Never read from it. */
} SessionCtx;

typedef struct {
    Storage     storage;
    UserTable   users;
    Queue       client_q;
    PQueue      task_q;
    int         listen_fd;          /* -1 until opened */
    int         stop_pipe[2];       /* [0] polled by everyone, [1] written by the handler; -1 until opened */
    WorkerCtx   wctx;
    SessionCtx  sctx;
    pthread_t  *client_threads;  int n_clients;  int clients_started;
    pthread_t  *worker_threads;  int n_workers;  int workers_started;

    /* which pieces exist, so cleanup destroys only those */
    int have_storage, have_users, have_cq, have_tq;
} Server;

#endif