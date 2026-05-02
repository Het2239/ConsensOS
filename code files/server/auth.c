#include "auth.h"
#include "hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

/* ── file-level lock on users.dat ────────────────────── */
static void lock_users(int fd, short type)
{
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = type;
    fl.l_whence = SEEK_SET;
    fl.l_start  = 0;
    fl.l_len    = 0;
    fcntl(fd, F_SETLKW, &fl);
}

static void unlock_users(int fd)
{
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_len    = 0;
    fcntl(fd, F_SETLK, &fl);
}

/* ── parse one line → User ────────────────────────────
   Format: username|password_hash|wallet_addr|role\n      */
static int parse_user_line(char *line, User *u)
{
    line[strcspn(line, "\n")] = '\0';

    char *name   = strtok(line, "|");
    char *pw     = strtok(NULL, "|");
    char *wallet = strtok(NULL, "|");
    char *role   = strtok(NULL, "|");

    if (!name || !pw || !wallet || !role) return 0;

    strncpy(u->username,      name,   sizeof(u->username)      - 1);
    strncpy(u->password_hash, pw,     sizeof(u->password_hash) - 1);
    strncpy(u->wallet_addr,   wallet, sizeof(u->wallet_addr)   - 1);
    strncpy(u->role,          role,   sizeof(u->role)          - 1);
    return 1;
}

/* ── check if username already exists (caller holds WRLCK) ── */
static int user_exists(FILE *fp, const char *username)
{
    char line[512];
    rewind(fp);
    while (fgets(line, sizeof(line), fp)) {
        char tmp[512];
        strncpy(tmp, line, sizeof(tmp) - 1);
        User u;
        memset(&u, 0, sizeof(u));
        if (parse_user_line(tmp, &u) &&
            strcmp(u.username, username) == 0)
            return 1;
    }
    return 0;
}

/* ══════════════════════════════════════════════════════
   Public API
   ══════════════════════════════════════════════════════ */

int auth_register(const char *path, const char *username,
                  const char *password, const char *role,
                  char *out_wallet)
{
    /* validate role */
    if (strcmp(role, "guest") != 0 &&
        strcmp(role, "user")  != 0 &&
        strcmp(role, "miner") != 0)
        return -1;

    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return -1;

    lock_users(fd, F_WRLCK);

    FILE *fp = fdopen(dup(fd), "r+");
    if (!fp) { unlock_users(fd); close(fd); return -1; }

    if (user_exists(fp, username)) {
        fclose(fp);
        unlock_users(fd);
        close(fd);
        return -1;   /* username taken */
    }

    /* generate wallet and hash password */
    char wallet[WALLET_LEN] = "none";
    if (strcmp(role, "guest") != 0)
        hash_wallet(username, wallet);

    char pw_hash[HASH_LEN];
    hash_string(password, pw_hash);

    /* append to file */
    fseek(fp, 0, SEEK_END);
    fprintf(fp, "%s|%s|%s|%s\n", username, pw_hash, wallet, role);
    fflush(fp);

    fclose(fp);
    unlock_users(fd);
    close(fd);

    if (out_wallet) strncpy(out_wallet, wallet, WALLET_LEN - 1);
    return 0;
}

int auth_login(const char *path, const char *username,
               const char *password, User *out_user)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    lock_users(fd, F_RDLCK);

    FILE *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_users(fd); close(fd); return -1; }

    char pw_hash[HASH_LEN];
    hash_string(password, pw_hash);

    char line[512];
    int  found = 0;

    while (!found && fgets(line, sizeof(line), fp)) {
        char tmp[512];
        strncpy(tmp, line, sizeof(tmp) - 1);
        User u;
        memset(&u, 0, sizeof(u));
        if (!parse_user_line(tmp, &u)) continue;

        if (strcmp(u.username, username) == 0 &&
            strcmp(u.password_hash, pw_hash) == 0) {
            *out_user = u;
            found = 1;
        }
    }

    fclose(fp);
    unlock_users(fd);
    close(fd);
    return found ? 0 : -1;
}

int auth_permitted(const char *role, const char *action)
{
    /* view_chain and verify_tx — everyone can do */
    if (strcmp(action, "view_chain")  == 0) return 1;
    if (strcmp(action, "verify_tx")   == 0) return 1;

    /* guests can do nothing else */
    if (strcmp(role, "guest") == 0) return 0;

    /* user and miner can submit, view balance, and claim faucet */
    if (strcmp(action, "submit_tx")    == 0) return 1;
    if (strcmp(action, "view_balance") == 0) return 1;
    if (strcmp(action, "faucet")       == 0) return 1;

    /* only miner can see mempool stats */
    if (strcmp(action, "view_mempool") == 0)
        return (strcmp(role, "miner") == 0) ? 1 : 0;

    return 0;
}
