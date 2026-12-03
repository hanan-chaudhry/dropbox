/* Assumptions (copy into report):
 *  - Accounts live in memory only; they are lost on restart, while files in
 *    storage/ persist. (Limitation. Say so in the report.)
 *  - Passwords are stored and compared as given (no hashing). Limitation.
 *  - Usernames: 3..31 letters/digits. Passwords: 1..63 chars, no whitespace
 *    (the protocol is space-separated).
 *  - choosed fix sized array of users
 *  - username should be unique
 * LOCK: UserTable.lock (rwlock) protects items, count, cap.
 *  - LOGIN: rdlock. SIGNUP: wrlock (it may realloc items).
 *  - Leaf lock: never call into storage/queues/other locks while holding it.
 */
#include "../include/users.h"
#include<ctype.h>
#include<string.h>
#include<stdlib.h>
#include<errno.h>
/* users_init: t == NULL -> -1. items = NULL, count = cap = 0 FIRST, so
 *   users_destroy is safe even if init fails. Then rwlock_init (returns the
 *   error CODE: print with strerror, return -1). */
int users_init(UserTable *t) {
    if(t == NULL) return -1;
    t->count = 0;
    t->items = calloc(MAX_USERS, sizeof(User));
    if(t->items == NULL) return -1;
    pthread_rwlock_init(&t->lock, NULL);
    return 0;
}

/* users_destroy: NULL-safe. free(items), items = NULL, rwlock_destroy.
 *   (Same lesson as pqueue: leave the struct in a safe state.) */
void users_destroy(UserTable *t) {
    if(t == NULL) return;
    free(t->items);
    pthread_rwlock_destroy(&t->lock);
}
/* static valid_username(const char*): length 3..31, every char isalnum.
 *   Cast to unsigned char before isalnum. Don't use strcpy on unvalidated input. */
static int valid_username(const char* username) {
    size_t s = strlen(username);
    if(s < MIN_USERNAME_LEN || s > MAX_USERNAME_LEN) return 0;
    for(size_t i = 0; username[i] != '\0';i++) {
        if(!isalnum((unsigned char)username[i])) return 0;
    }
    return 1;
}
/* static valid_password(const char*): length 1..63, no chars <= ' ' or 127. */
static int valid_password(const char* password) {
    size_t s = strlen(password);
    if(s < MIN_PASSWORD_LEN || s > MAX_PASSWORD_LEN) return 0;
    for(size_t i = 0;password[i] != '\0';i++) {
        unsigned char c = (unsigned char)password[i];
        if(c <= ' ' || c > 128) return 0;
    }
    return 1;
}
/* static find(t, user): linear scan, returns index or -1.
 *   CALLER HOLDS THE LOCK; say so in a comment. */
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
/* static pass_equal(a, b): compare in a way that does not exit at the first
 *   differing byte (loop over the whole length, OR the xors). */

/* users_signup:
 *   - validate BOTH args before locking -> USERS_INVALID
 *   - wrlock (check the return code)
 *   - find() >= 0 -> unlock, USERS_EXISTS
 *   - count == cap -> grow: newcap = cap ? cap*2 : 16. Use a TEMP pointer for
 *     realloc, so the old array is not lost on failure -> unlock, USERS_ERROR
 *   - copy name and pass with bounded copies (they are already validated),
 *     count++, unlock, USERS_OK
 *   - NEVER print the password, even on error paths. */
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
/* users_login:
 *   - validate format; an invalid name/pass can just return USERS_AUTH
 *     (or INVALID, your choice; document it)
 *   - rdlock; find; unknown OR wrong password -> USERS_AUTH
 *     (same result, so an attacker cannot tell which usernames exist)
 *   - unlock on EVERY path */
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
/* users_count: rdlock, read count, unlock. */
size_t users_count(UserTable *t) {
    pthread_rwlock_rdlock(&t->lock);
    size_t s = t->count;
    pthread_rwlock_unlock(&t->lock);
    return s;
}