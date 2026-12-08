#ifndef USERS_H
#define USERS_H

#include <pthread.h>
#include <stddef.h>
#include "common.h"
int users_init(UserTable *t);
void users_destroy(UserTable *t);
UsersResult users_signup(UserTable *t, const char *user, const char *pass);
UsersResult users_login(UserTable *t, const char *user, const char *pass);
size_t users_count(UserTable *t);
#endif