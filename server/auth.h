#ifndef AUTH_H
#define AUTH_H

#include "state.h"

/* register a new user — returns 0 on success, -1 if username exists */
int  auth_register(const char *path, const char *username,
                   const char *password, const char *role,
                   char *out_wallet);

/* login — fills *out_user on success, returns 0. returns -1 on failure */
int  auth_login(const char *path, const char *username,
                const char *password, User *out_user);

/* check if a role is allowed to perform an action
   actions: "submit_tx" "view_balance" "view_mempool" */
int  auth_permitted(const char *role, const char *action);

#endif /* AUTH_H */
