#ifndef STORAGE_H
#define STORAGE_H

#include <pthread.h>
#include <stddef.h>
#include "../include/common.h"
#include "task.h"                 /* TaskStatus */

typedef enum { FILE_PENDING = 0, FILE_READY } FileState;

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
    char root[256];
    UserStore *stores[MAX_USERS];
    size_t nstores;
    pthread_rwlock_t lock;        /* protects stores[], nstores */
} Storage;

/* 0 ok, -1 error. Creates root if missing, rebuilds metadata from disk,
 * deletes leftover "~" temp files. Single-threaded. */
int  storage_init(Storage *s, const char *root);
void storage_destroy(Storage *s);             /* NULL-safe, safe after failed init */

int  storage_valid_filename(const char *name);   /* 1 valid. Session uses this too. */

/* All return a TaskStatus. Invalid user/filename -> ST_BADNAME. */
TaskStatus storage_upload(Storage *s, const char *user, const char *file,
                          const char *data, size_t len);
/* On ST_OK: *out is malloc'd (caller frees), *out_len >= 1. */
TaskStatus storage_download(Storage *s, const char *user, const char *file,
                            char **out, size_t *out_len);
TaskStatus storage_delete(Storage *s, const char *user, const char *file);
/* On ST_OK: *out is malloc'd, NUL-terminated (even if empty), lines
 * "<name> <size>\n" for READY files only; *out_len excludes the NUL;
 * *nfiles is the line count. Unknown user -> empty list, ST_OK. */
TaskStatus storage_list(Storage *s, const char *user,
                        char **out, size_t *out_len, size_t *nfiles);

size_t storage_used(Storage *s, const char *user);   /* READY bytes, 0 if unknown user */

#endif