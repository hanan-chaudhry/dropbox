#ifndef STORAGE_H
#define STORAGE_H

#include <pthread.h>
#include <stddef.h>
#include "../include/common.h"
#include "task.h"
int storage_init(Storage *s, const char *root);
void storage_destroy(Storage *s);
int storage_valid_filename(const char *name);
TaskStatus storage_upload(Storage *s, const char *user, const char *file, const char *data, size_t len);
TaskStatus storage_download(Storage *s, const char *user, const char *file, char **out, size_t *out_len);
TaskStatus storage_delete(Storage *s, const char *user, const char *file);
TaskStatus storage_list(Storage *s, const char *user, char **out, size_t *out_len, size_t *nfiles);
size_t storage_used(Storage *s, const char *user);

#endif