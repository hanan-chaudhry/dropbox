#ifndef COMMON_H
#define COMMON_H

#define AGING_STEP 16
#define PQ_MAX_PRIORITY 2
#define MAX_PASSWORD_LEN 64
#define MAX_USERNAME_LEN 32
#define MIN_USERNAME_LEN 3
#define MIN_PASSWORD_LEN 2
#define MAX_FILENAME_LEN 64
#define MIN_FILENAME_LEN 3
#define USER_QUOTA_BYTES (1024 * 1024)
#define MAX_FILE_BYTES (256 * 1024)
#define MAX_USERS 1024
#define MAX_FILES_PER_USER 256
#define ERR_FULL "ERR FULL" 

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

typedef struct {
    Command cmd;
    char    user[MAX_USERNAME_LEN];
    char    filename[MAX_FILENAME_LEN];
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

#endif