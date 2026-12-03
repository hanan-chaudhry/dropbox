#ifndef USERS_H
#define USERS_H

#include <pthread.h>
#include <stddef.h>
#include "common.h"

int         users_init(UserTable *t);                 /* 0 ok, -1 error */
void        users_destroy(UserTable *t);              /* NULL-safe; safe after failed init */
UsersResult users_signup(UserTable *t, const char *user, const char *pass);
UsersResult users_login(UserTable *t, const char *user, const char *pass);
size_t      users_count(UserTable *t);                /* for tests/diagnostics */

#endif