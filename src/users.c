#include "../include/users.h"
#include<ctype.h>
#include<string.h>
#include<stdlib.h>
#include<errno.h>
int users_init(UserTable *t) {
    if(t == NULL) return -1;
    t->count = 0;
    t->items = calloc(MAX_USERS, sizeof(User));
    if(t->items == NULL) return -1;
    int rc = pthread_rwlock_init(&t->lock, NULL);
    if(rc != 0) {
        free(t->items);
        t->items = NULL;
        errno = rc;
        return -1;
    }
    return 0;
}
void users_destroy(UserTable *t) {
    if(t == NULL) return;
    free(t->items);
    pthread_rwlock_destroy(&t->lock);
}
static int valid_username(const char* username) {
    size_t s = strlen(username);
    if(s < MIN_USERNAME_LEN || s >= MAX_USERNAME_LEN) return 0;
    for(size_t i = 0; username[i] != '\0';i++) {
        if(!isalnum((unsigned char)username[i])) return 0;
    }
    return 1;
}
static int valid_password(const char* password) {
    size_t s = strlen(password);
    if(s < MIN_PASSWORD_LEN || s > MAX_PASSWORD_LEN) return 0;
    for(size_t i = 0;password[i] != '\0';i++) {
        unsigned char c = (unsigned char)password[i];
        if(c <= ' ' || c > 128) return 0;
    }
    return 1;
}
static ssize_t find(UserTable *t, const char *user) {
    if(t == NULL || user == NULL) {
        errno = EINVAL;
        return -1;
    }
    for (size_t i = 0;i < t->count;i++) {
        if(!strcmp(t->items[i].name, user)) {
            return i;
        }
    }
    return -1;
}
UsersResult users_signup(UserTable *t, const char *user, const char *pass) {
    if(t == NULL || user == NULL || pass == NULL) {
        errno = EINVAL;
        return USERS_ERROR;
    }
    if(!valid_username(user) || !valid_password(pass)) {
        return USERS_INVALID;
    }
    pthread_rwlock_wrlock(&t->lock);
    if(find(t, user) != -1) {
        pthread_rwlock_unlock(&t->lock);
        return USERS_EXISTS;
    }
    if(t->count == MAX_USERS) {
        pthread_rwlock_unlock(&t->lock);
        return USERS_FULL;
    }
    strcpy(t->items[t->count].name, user);
    strcpy(t->items[t->count++].pass, pass);
    pthread_rwlock_unlock(&t->lock);
    return USERS_OK;
}
UsersResult users_login(UserTable *t, const char *user, const char *pass) {
    if(t == NULL || user == NULL || pass == NULL) {
        errno = EINVAL;
        return USERS_ERROR;
    }
    pthread_rwlock_rdlock(&t->lock);
    int pass_match;
    if((pass_match = find(t, user)) != -1 && !strcmp(pass, t->items[pass_match].pass)) {
        pthread_rwlock_unlock(&t->lock);
        return USERS_OK;
    }
    pthread_rwlock_unlock(&t->lock);
    return USERS_AUTH;
}
size_t users_count(UserTable *t) {
    pthread_rwlock_rdlock(&t->lock);
    size_t s = t->count;
    pthread_rwlock_unlock(&t->lock);
    return s;
}