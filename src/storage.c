/* Assumptions (copy into report):
 *  - Metadata is in memory, rebuilt from storage/<user>/ at startup.
 *  - Uploads never overwrite: an existing (or pending) name -> ST_EXISTS.
 *  - Size 0 or > MAX_FILE_BYTES -> ST_SIZE. > MAX_FILES_PER_USER files -> ST_QUOTA.
 *  - Temp file for an upload is "<dir>/~<name>". '~' is not a legal filename
 *    char, and the PENDING reservation makes the temp name unique.
 *  - Downloads rely on POSIX: an open fd stays valid after unlink().
 *
 * LOCKS (put a version of this comment above the definitions):
 *  - Storage.lock (rwlock): protects stores[] / nstores. rdlock to look up,
 *    wrlock to add. Held ONLY while looking up/adding. Never held with another lock.
 *  - UserStore.lock (mutex): protects used, reserved, nfiles, files[].
 *    Held for metadata and for short syscalls (open, unlink), NEVER across
 *    the data write of an upload or the data read of a download.
 *  - Order: no nesting at all. Lookup returns the UserStore*, the table lock is
 *    released, then the user lock is taken. Stores are freed only in
 *    storage_destroy, after all threads have stopped.
 *  - INVARIANTS (under the user lock):
 *      I1 used     = sum of READY sizes
 *      I2 reserved = sum of PENDING sizes
 *      I3 used + reserved <= USER_QUOTA_BYTES, always
 *      I4 when idle: READY entries == files on disk, no temp files
 */

#include "storage.h"
#include<ctype.h>
#include<stdio.h>
#include<memory.h>
#include<stdlib.h>
#include<errno.h>
#include<fcntl.h>
#include<unistd.h>
#include<sys/stat.h>
#include<dirent.h>
/* needs: <ctype.h> <dirent.h> <errno.h> <fcntl.h> <stdio.h> <stdlib.h>
 *        <string.h> <sys/stat.h> <sys/types.h> <unistd.h> */

/* static write_all(fd, buf, len): loop write(); retry on EINTR; handle partial
 *   writes; a return of 0 is an error (do not spin). 0 ok / -1.
 * static read_all(fd, buf, len): same for read(); EOF before len bytes -> -1. */
static int write_all(int fd,const char* buf, size_t len) {
    size_t sent = 0;
    while(sent < len) {
        ssize_t st = write(fd, buf + sent, len - sent);
        if (st == -1 && errno != EINTR) {
            perror("recv_all");
            return -1;
        }
        else if (st == 0) return -1;
        else if(st > 0) sent += st; 
    }
    return 0;
}
static int read_all(int fd, char* buf, size_t len) {
    if(buf == NULL) {
        errno = EINVAL;
        return -1;
    }
    size_t got = 0;
    while(got < len) {
        ssize_t st = read(fd, buf + got, len - got);
        if (st == -1 && errno != EINTR) {
            perror("recv_all");
            return -1;
        }
        else if (st == 0) return -1;
        else if(st > 0) got += st;
    }
    return 0;
}
/* static valid_username(s): 3..31 alnum (same rule as users.c). Check the length
 *   BEFORE anything else. Cast to unsigned char for isalnum. */
static int valid_username(const char* username) {
    if (username == NULL) {
        errno = EINVAL;
        return 0;
    }
    size_t s = strlen(username);
    if(s < MIN_USERNAME_LEN || s > MAX_USERNAME_LEN) return 0;
    for(size_t i = 0; username[i] != '\0';i++) {
        if(!isalnum((unsigned char)username[i])) return 0;
    }
    return 1;
}
/* storage_valid_filename: 1..63 chars of [A-Za-z0-9._-]; reject "." and "..".
 *   NULL -> 0. Names containing '/' or '~' fail the charset check anyway. */
int storage_valid_filename(const char *filename) {
    if (filename == NULL) {
        errno = EINVAL;
        return 0;
    }
    size_t s = strlen(filename);
    if (s < MIN_FILENAME_LEN || s > MAX_FILENAME_LEN) return 0;
    if (strcmp(filename, ".") == 0 || strcmp(filename, "..") == 0) return 0;
    for (size_t i = 0; filename[i] != '\0'; i++) {
        unsigned char c = (unsigned char)filename[i];
        if (!((c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') ||
              c == '.' ||
              c == '_' ||
              c == '-')) {
            return 0;
        }
    }
    return 1;
}
/* static path_for(s, user, file may be NULL, tmp, buf, cap):
   snprintf "<root>/<user>" or "<root>/<user>/<file>" or "<root>/<user>/~<file>".
   CHECK snprintf's return for truncation (return -1 if it didn't fit). */
static int path_for(const Storage *s, const char *user, const char *file,
                    int tmp, char *buf, size_t cap) {
    if(user == NULL) {
        errno = EINVAL;
        return -1;
    }
    int rc;
    if (file == NULL)
        rc = snprintf(buf, cap, "%s/%s", s->root, user);
    else if (tmp)
        rc = snprintf(buf, cap, "%s/%s/~%s", s->root, user, file);
    else
        rc = snprintf(buf, cap, "%s/%s/%s",  s->root, user, file);
    if (rc < 0 || (size_t)rc >= cap) { 
        return -1; 
    }
    return 0;
}
/* static get_store(s, user, create):
 *   rdlock; scan stores[] by name; found -> unlock, return it.
 *   Not found and !create -> unlock, NULL.
 *   Else unlock, wrlock, RE-CHECK (another thread may have added it meanwhile),
 *   then: table full -> NULL; calloc a UserStore; copy name; mutex_init;
 *   mkdir(root/user, 0700) (EEXIST is fine); append to stores[]; nstores++; unlock.
 *   EVERY failure path: undo what you did (destroy mutex, free), UNLOCK, return NULL.
 *   Check pthread return codes (they return the code; use strerror, not perror). */
static UserStore* get_store(Storage* s, const char* user, int create) {
    if(s == NULL || user == NULL || !valid_username(user))  {
        errno = EINTR;
        return NULL;
    }
    if(!create)
        pthread_rwlock_rdlock(&s->lock);
    else 
        pthread_rwlock_wrlock(&s->lock);
    for(size_t i =0;i < s->nstores;i++) {
        if(strcmp(s->stores[i]->name, user) == 0) {
            pthread_rwlock_unlock(&s->lock);
            return s->stores[i];
        }
    }
    if(!create) {
        errno = ST_NOTFOUND;
        pthread_rwlock_unlock(&s->lock);
        return NULL;
    }
    if (s->nstores == MAX_USERS) {
        errno = ST_QUOTA;
        pthread_rwlock_unlock(&s->lock);
        return NULL;
    }
    s->stores[s->nstores] = calloc(1, sizeof(UserStore));
    strcpy(s->stores[s->nstores]->name, user);
    pthread_mutex_init(&s->stores[s->nstores]->lock, NULL);
    UserStore* us = s->stores[s->nstores++];
    size_t cap = strlen(s->root) + 1 + MAX_USERNAME_LEN + 1 + MAX_FILENAME_LEN + 2;
    char u_path[cap];
    path_for(s, user, NULL, 0, u_path, cap);
    mkdir(u_path, 0700);
    pthread_rwlock_unlock(&s->lock);
    return us;
}
/* static find_file(us, name): linear scan, returns index or -1.
 *   CALLER HOLDS us->lock. Say so in a comment.
 * static remove_entry(us, i): swap-remove (copy the LAST entry into slot i),
 *   nfiles--. CALLER HOLDS the lock. */
static int remove_entry(UserStore* us, size_t i) {
    if(us == NULL) return -1;
    us->files[i] = us->files[us->nfiles - 1];
    us->nfiles--;
    return 0;
}
static ssize_t find_file(UserStore* us, const char* filename) {
    for(size_t i = 0;i < us->nfiles;i++) {
        if(strcmp(us->files[i].name, filename) == 0) {
            return i;
        }
    }
    return -1;
}

/* storage_init:
 *   - s == NULL or root == NULL -> EINVAL, -1.
 *   - memset the whole struct to 0 FIRST (so destroy is safe after a failure).
 *   - copy root (check it fits), rwlock_init (strerror on failure).
 *   - mkdir(root, 0700) (EEXIST ok), opendir(root).
 *   - for each entry that is a valid username: get_store(create=1), then opendir its dir.
 *       * name starts with '~'            -> unlink it (stale temp)
 *       * not a valid filename            -> warn, skip
 *       * not a regular file, size 0, or size > MAX_FILE_BYTES -> warn, skip
 *       * adding it would break I3 (used + size > USER_QUOTA_BYTES) or exceed
 *         MAX_FILES_PER_USER             -> warn, skip (never let used exceed
 *                                           the quota: the upload check subtracts)
 *       * otherwise add a READY entry, used += size.
 *   - check readdir (errno), stat, closedir. On any hard failure call
 *     storage_destroy and return -1. */
int storage_init(Storage* s, const char* root) {
    if(s == NULL || root == NULL) {
        errno = EINTR;
        return -1;
    }
    memset(s, 0, sizeof(Storage));
    int rc = pthread_rwlock_init(&s->lock, NULL);
    if(rc != 0) {
        perror("storage_init");
        return -1;
    }
    size_t size = strlen(root);
    if(size > ROOT_SIZE) {
        errno = EINTR;
        storage_destroy(s);
        return -1;
    }
    strcpy(s->root, root);
    rc = mkdir(root, 0700);
    if (rc == -1 && errno != EEXIST) {
        storage_destroy(s);
        return -1;
    }
    DIR* dr = opendir(root);
    if(dr == NULL) {
        storage_destroy(s);
        return -1;
    } 
    struct dirent *e;
    size_t cap = size + 1 + MAX_USERNAME_LEN + 1 + MAX_FILENAME_LEN + 2;
    char u_path[cap];
    while ((e = readdir(dr)) != NULL) {
        if(valid_username(e->d_name)) {
            path_for(s, e->d_name, NULL, 0, u_path, cap);
            DIR* u_dr = opendir(u_path);
            if(u_dr == NULL) {
                fprintf(stderr, "cant open %s\n", e->d_name);
                continue;
            }
            struct dirent* u_e;
            struct stat st;
            while((u_e = readdir(u_dr)) != NULL) {
                if(u_e->d_name[0] == '~') {
                    path_for(s, e->d_name, u_e->d_name, 0, u_path, cap);
                    unlink(u_path);
                    continue;
                }
                if (!storage_valid_filename(u_e->d_name)) {
                    fprintf(stderr, "not a valid filename %s\n", u_e->d_name);
                    continue;
                }
                path_for(s, e->d_name, u_e->d_name, 0, u_path, cap);
                if(lstat(u_path, &st) == -1) {
                    fprintf(stderr, "lstat failed\n");
                    continue;
                }
                if(st.st_size == 0 || st.st_size > MAX_FILE_BYTES) {
                    fprintf(stderr, "File size exceeded\n");
                    continue;
                }
                UserStore* us = get_store(s, e->d_name, 1);
                if(us == NULL) {
                    perror("getting store");
                    continue;
                }
                if(us->nfiles == MAX_FILES_PER_USER || (size_t)st.st_size > USER_QUOTA_BYTES - us->used) {
                    errno = ST_QUOTA;
                    storage_destroy(s);
                    closedir(dr);
                    closedir(u_dr);
                    return -1;
                }
                strcpy(us->files[us->nfiles].name, u_e->d_name);
                us->files[us->nfiles].size = (size_t)st.st_size;
                us->files[us->nfiles].state = FILE_READY;
                us->nfiles++;
                us->used += (size_t)st.st_size;
            }
            closedir(u_dr);
        }
    }
    closedir(dr);
    return 0;
}
/* storage_destroy: NULL-safe. For each store: mutex_destroy, free.
 *   Then rwlock_destroy. Leave the struct safe for a second call
 *   (e.g. nstores = 0 and a flag, or memset). Safe after a failed init. */
void storage_destroy(Storage* s) {
    if(s == NULL) return;
    for(size_t i = 0;i < s->nstores;i++) {
        pthread_mutex_destroy(&s->stores[i]->lock);
        free(s->stores[i]);
    }
    pthread_rwlock_destroy(&s->lock);
}
/* storage_upload:
 *   1. validate user and file (ST_BADNAME), then len (ST_SIZE: 0 or > MAX_FILE_BYTES),
 *      BEFORE locking. data == NULL -> ST_BADNAME or ST_IOERR (document it).
 *   2. us = get_store(create=1), else ST_IOERR. Build the paths. lock us.
 *   3. find_file >= 0 (READY or PENDING) -> ST_EXISTS.
 *      nfiles == MAX_FILES_PER_USER -> ST_QUOTA.
 *      len > USER_QUOTA_BYTES - used - reserved -> ST_QUOTA (a subtraction, so it
 *      cannot wrap; safe because of I3).
 *      Otherwise add a PENDING entry, reserved += len. unlock.
 *      A rejection must leave NO entry behind.
 *   4. (no lock) open tmp with O_WRONLY|O_CREAT|O_EXCL, 0600. write_all. close
 *      (CHECK it). rename(tmp, final). Use one `int ok = 0;` set to 1 only after
 *      rename succeeds. (fsync is optional; if you add it, say so in the report.)
 *   5. lock us. FIND THE ENTRY AGAIN BY NAME (its index may have moved, because
 *      other threads swap-remove entries).
 *      ok:   state = READY, used += len, reserved -= len.
 *      fail: unlink(tmp) (ignore ENOENT), remove_entry, reserved -= len.
 *      unlock. Return ST_OK or ST_IOERR. */
TaskStatus storage_upload(Storage *s, const char *user, const char *file,
                          const char *data, size_t len) {
    if(s == NULL || user == NULL || file == NULL) {
        return ST_BADNAME;
    }
    if (len == 0 || len > MAX_FILE_BYTES || data == NULL) {
        return ST_SIZE;
    }
    if (!valid_username(user) || !storage_valid_filename(file)) {
        return ST_BADNAME;
    }
    ssize_t idx;
    size_t size = strlen(s->root);
    size_t cap = size + 1 + MAX_USERNAME_LEN + 1 + MAX_FILENAME_LEN + 2;
    char path[cap];
    char tmp_path[cap];
    int rc = path_for(s, user, file, 0, path, cap);
    if(rc == -1) {
        return ST_IOERR;
    } 
    rc = path_for(s, user, file, 1, tmp_path, cap);
    if(rc == -1){
        return ST_IOERR;
    }
    UserStore* us = get_store(s, user, 1);
    if(us == NULL) {
        return ST_NOTFOUND;
    } 
    pthread_mutex_lock(&us->lock);
    if(find_file(us, file) >= 0) {
        pthread_mutex_unlock(&us->lock);
        return ST_EXISTS;
    }
    if(us->nfiles == MAX_FILES_PER_USER || len > USER_QUOTA_BYTES - us->used - us->reserved) {
        pthread_mutex_unlock(&us->lock);
        return ST_QUOTA;
    }
    strcpy(us->files[us->nfiles].name, file);
    us->files[us->nfiles].size = len;
    us->files[us->nfiles].state = FILE_PENDING;
    us->nfiles++;
    us->reserved += len;
    pthread_mutex_unlock(&us->lock);
    int t_fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if(t_fd < 0) {
        goto jump;
    }
    rc = write_all(t_fd, data, len);
    if(rc == -1) {
        close(t_fd);
        goto jump;
    }
    close(t_fd);
    rc = rename(tmp_path, path);
    if(rc == -1) {
        goto jump;
    }
    us = get_store(s, user, 0);
    pthread_mutex_lock(&us->lock);
    if(us == NULL) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    idx = find_file(us, file);
    if(idx == -1) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    us->files[idx].state = FILE_READY;
    us->used += len;
    us->reserved -= len;
    pthread_mutex_unlock(&us->lock);
    return ST_OK;
    jump:
    pthread_mutex_lock(&us->lock);
    idx = find_file(us, file);
    if(idx == -1) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    unlink(tmp_path);
    remove_entry(us, idx);
    us->reserved -= len;
    pthread_mutex_unlock(&us->lock);
    return ST_IOERR;
}
/* storage_download:
 *   validate (ST_BADNAME); us = get_store(create=0), NULL -> ST_NOTFOUND.
 *   lock; find a READY entry, else unlock + ST_NOTFOUND (PENDING counts as not found);
 *   copy the size; open(final, O_RDONLY) UNDER the lock (fail -> unlock, ST_IOERR);
 *   unlock. malloc(size) (check it); read_all; close the fd (always).
 *   Short read or failure -> free buf, ST_IOERR. On success *out, *out_len = size. */
TaskStatus storage_download(Storage *s, const char *user, const char *file,
                            char **out, size_t *out_len) {
    if(s == NULL || user == NULL || file == NULL || !valid_username(user) || !storage_valid_filename(file)) {
        return ST_BADNAME;
    }
    UserStore* us = get_store(s, user, 0);
    if(us == NULL) {
        return ST_NOTFOUND;
    }
    pthread_mutex_lock(&us->lock);
    ssize_t idx = find_file(us, file);
    if(idx == -1 || us->files[idx].state == FILE_PENDING) {
        pthread_mutex_unlock(&us->lock);
        return ST_NOTFOUND;
    }
    *out_len = us->files[idx].size;
    size_t cap = strlen(s->root) + 1 + MAX_USERNAME_LEN + 1 + MAX_FILENAME_LEN + 2;
    char path[cap];
    path_for(s, user, file, 0, path, cap);
    int fd = open(path, O_RDONLY, 0600);
    if(fd == -1) {
        *out_len = 0;
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    pthread_mutex_unlock(&us->lock);
    *out = calloc(1, *out_len);
    if(*out == NULL) {
        *out_len = 0;
        return ST_IOERR;
    }
    int rc = read_all(fd, *out, *out_len);
    if(rc == -1) {
        free(*out);
        *out = 0;
        return ST_IOERR;
    }
    close(fd);
    return ST_OK;
}
/* storage_delete:
 *   validate; us = get_store(create=0), NULL -> ST_NOTFOUND. lock; find a READY entry
 *   (else unlock + ST_NOTFOUND); unlink(final) WHILE THE ENTRY STILL EXISTS
 *   (ENOENT ok; any other error -> keep the entry, unlock, ST_IOERR);
 *   used -= size; remove_entry; unlock; ST_OK. */
TaskStatus storage_delete(Storage *s, const char *user, const char *file) {
    if (s == NULL || user == NULL || file == NULL || !valid_username(user) || !storage_valid_filename(file)) {
        return ST_BADNAME;
    }
    UserStore* us = get_store(s, user, 0);
    if (us == NULL) {
        return ST_NOTFOUND;
    }
    pthread_mutex_lock(&us->lock);
    ssize_t idx = find_file(us, file);
    if(idx == -1 || us->files[idx].state != FILE_READY) {
        pthread_mutex_unlock(&us->lock);
        return ST_NOTFOUND;
    }
    size_t cap = strlen(s->root) + 1 + MAX_USERNAME_LEN + 1 + MAX_FILENAME_LEN + 2;
    char path[cap];
    int rc = path_for(s, user, file, 0, path, cap);
    if (rc == -1) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    unlink(path);
    us->used -= us->files[idx].size;
    rc = remove_entry(us, idx);
    if (rc == -1) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    pthread_mutex_unlock(&us->lock);
    return ST_OK;
}
/* storage_list: validate user (ST_BADNAME). Unknown user -> "" with ST_OK, *nfiles = 0
 *   (still malloc a 1-byte "" so *out is valid). Otherwise lock; size a buffer
 *   (worst case: nfiles * (MAX_FILENAME_LEN + 1 + 20 + 1) + 1) or do two passes;
 *   append "<name> <size>\n" for READY entries only, checking snprintf's return;
 *   NUL-terminate; unlock. *out_len excludes the NUL. */
TaskStatus storage_list(Storage *s, const char *user,
                        char **out, size_t *out_len, size_t *nfiles) {
    if (s == NULL || user == NULL || !valid_username(user)) {
        return ST_BADNAME;
    }
    UserStore* us = get_store(s, user, 0);
    if(us == NULL) {
        *nfiles = 0;
        *out = calloc(1, 1);
        *out_len = 0;
        return ST_OK;
    }
    pthread_mutex_lock(&us->lock);
    ssize_t cap = MAX_FILENAME_LEN + 1 + 20 + 1;
    *out = calloc(1, (cap * us->nfiles) + 1);
    size_t wrote = 0;
    size_t lines = 0;
    for (size_t i = 0;i < us->nfiles;i++) {
        if(us->files[i].state == FILE_READY) {
            ssize_t st;
            if((st = snprintf(*out + wrote, (cap * us->nfiles) - wrote, "%s %lu\n", us->files[i].name, us->files[i].size)) > cap) {
                fprintf(stderr, "snprintf\n");
            }
            if(st > 0) {
                lines++;
                wrote += st;
            } 
        }
    }
    *out_len = wrote;
    *nfiles = lines;
    pthread_mutex_unlock(&us->lock);
    return ST_OK;
}
/* storage_used: get_store(create=0), NULL -> 0; lock; read used; unlock. */
size_t storage_used(Storage *s, const char *user) {
    if(s == NULL || user == NULL) return 0;
    UserStore* us = get_store(s, user, 0);
    if(us == NULL) {
        return 0;
    }
    pthread_mutex_lock(&us->lock);
    size_t rd = us->used;
    pthread_mutex_unlock(&us->lock);
    return rd;
}