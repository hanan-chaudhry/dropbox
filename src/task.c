#include "../include/task.h"
#include "../include/common.h"
#include<unistd.h>
#include <errno.h>
#include <stdlib.h>
#include<stdio.h>
#include <string.h>
Task *task_create(Command cmd, const char *user, const char *filename, char *payload, size_t payload_len) {
    if (user == NULL || (payload == NULL && payload_len > 0)) {
        errno = EINVAL;
        return NULL;
    }
    if (filename == NULL)
        filename = "";
    size_t user_len = strlen(user);
    size_t file_len = strlen(filename);
    if (user_len < MIN_USERNAME_LEN || user_len >= MAX_USERNAME_LEN || file_len > MAX_FILENAME_LEN) {
        errno = EINVAL;
        return NULL;
    }
    Task *t = calloc(1, sizeof(Task));
    if (t == NULL) {
        perror("task_create: calloc");
        return NULL;
    }
    memcpy(t->user, user, user_len + 1);
    memcpy(t->filename, filename, file_len + 1);
    t->cmd = cmd;
    t->payload = payload;
    t->payload_len = payload_len;
    t->priority = PRIO_NORMAL;
    int rc = pthread_mutex_init(&t->lock, NULL);
    if (rc != 0) {
        perror("task_create: pthread_mutex_init:");
        free(t);
        return NULL;
    }
    rc = pthread_cond_init(&t->done_cv, NULL);
    if (rc != 0) {
        perror("task_create: pthread_cond_init:");
        pthread_mutex_destroy(&t->lock);
        free(t);
        return NULL;
    }
    return t;
}
void task_complete(Task *t, int status, char *result, size_t result_len) {
    pthread_mutex_lock(&t->lock);
    t->status = status;
    t->result = result;
    t->result_len = result_len;
    t->done = 1;
    pthread_cond_signal(&t->done_cv);
    pthread_mutex_unlock(&t->lock);
}
void task_wait(Task *t) {
    pthread_mutex_lock(&t->lock);
    while(!t->done) {
        pthread_cond_wait(&t->done_cv, &t->lock);
    }
    pthread_mutex_unlock(&t->lock);
}
void task_destroy(Task *t) {
    if(t == NULL) return;
    pthread_mutex_destroy(&t->lock);
    pthread_cond_destroy(&t->done_cv);
    free(t->payload);
    free(t->result);
    free(t);
}