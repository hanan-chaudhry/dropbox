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
#define SESSION_IO_TIMEOUT_S 5
#define MAX_LINE_LEN 512
#define STORAGE_DIR "./storage"
#include<stdint.h>
#include<pthread.h>

typedef enum {
    USERS_OK = 0,
    USERS_EXISTS,
    USERS_AUTH,
    USERS_INVALID,
    USERS_ERROR,
    USERS_FULL
} UsersResult;

typedef enum { 
    CMD_UPLOAD, 
    CMD_DOWNLOAD, 
    CMD_DELETE, 
    CMD_LIST 
} Command;


typedef enum { 
    PRIO_HIGH = 0, 
    PRIO_NORMAL = 1, 
    PRIO_LOW = 2 
} Priority;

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
    char user[MAX_USERNAME_LEN + 1];
    char filename[MAX_FILENAME_LEN + 1];
    char *payload;
    size_t payload_len;
    int priority;
    uint64_t timer;
    int status;
    char *result;
    size_t result_len;
    pthread_mutex_t lock;
    pthread_cond_t done_cv;
    int done;
} Task;
typedef struct {
    void **items;
    size_t head;
    size_t tail;
    size_t count;
    size_t cap;
    int closed;
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
} Queue;

typedef struct {
    void *item;
    uint64_t key;
    uint64_t seq;
} PQEntry;

typedef struct {
    PQEntry *entries;
    size_t count, cap;
    uint64_t next_seq;
    int closed;
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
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
    pthread_mutex_t lock;
    size_t used;
    size_t reserved;
    size_t nfiles;
    FileEntry files[MAX_FILES_PER_USER];
} UserStore;

typedef struct {
    char root[ROOT_SIZE + 1];
    UserStore *stores[MAX_USERS];
    size_t nstores;
    pthread_rwlock_t lock;
} Storage;

typedef struct {
    PQueue *tasks;
    Storage *storage;
} WorkerCtx;

typedef struct {
    Queue *clients;
    PQueue *tasks;
    UserTable *users;
    int stop_fd;
} SessionCtx;

typedef struct {
    Storage storage;
    UserTable users;
    Queue client_q;
    PQueue task_q;
    int listen_fd;
    int stop_pipe[2];
    WorkerCtx wctx;
    SessionCtx sctx;
    pthread_t *client_threads;  
    int n_clients;  
    int clients_started;
    pthread_t *worker_threads;  
    int n_workers;  
    int workers_started;
    int have_storage;
    int have_users;
    int have_cq;
    int have_tq;
} Server;

#endif