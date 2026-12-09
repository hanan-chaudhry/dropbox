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
static int valid_username(const char* username) {
    if (username == NULL) {
        errno = EINVAL;
        return 0;
    }
    size_t s = strlen(username);
    if(s < MIN_USERNAME_LEN || s >= MAX_USERNAME_LEN) return 0;
    for(size_t i = 0; username[i] != '\0';i++) {
        if(!isalnum((unsigned char)username[i])) return 0;
    }
    return 1;
}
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
void storage_destroy(Storage* s) {
    if(s == NULL) return;
    for(size_t i = 0;i < s->nstores;i++) {
        pthread_mutex_destroy(&s->stores[i]->lock);
        free(s->stores[i]);
    }
    pthread_rwlock_destroy(&s->lock);
}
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
    if(us == NULL) {
        return ST_IOERR;
    }
    pthread_mutex_lock(&us->lock);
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
    rc = unlink(path);
    if(rc == -1 && errno != ENOENT) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    us->used -= us->files[idx].size;
    rc = remove_entry(us, idx);
    if (rc == -1) {
        pthread_mutex_unlock(&us->lock);
        return ST_IOERR;
    }
    pthread_mutex_unlock(&us->lock);
    return ST_OK;
}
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