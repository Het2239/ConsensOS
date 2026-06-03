#include "handler.h"
#include "state.h"
#include "auth.h"
#include "ledger.h"
#include "hash.h"
#include "mempool.h"
#include "miner.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

#define RBUF 1024

/* ── send a line to client ────────────────────────────── */
static void send_line(int fd, const char *msg)
{
    write(fd, msg, strlen(msg));
}

/* ── read one newline-terminated line from socket ─────── */
static int read_line(int fd, char *buf, int bufsz)
{
    int i = 0;
    char c;
    while (i < bufsz - 1) {
        ssize_t n = read(fd, &c, 1);
        if (n <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r') buf[i++] = c;
    }
    buf[i] = '\0';
    return i;
}

/* ── write tx to FIFO (IPC to mempool manager) ────────── */
static int send_to_fifo(const Transaction *tx)
{
    /* Retry a few times — mempool manager may still be initialising */
    int fd = -1;
    for (int i = 0; i < 5 && fd < 0; i++) {
        fd = open(g_state.fifo_path, O_WRONLY | O_NONBLOCK);
        if (fd < 0) usleep(200000);
    }
    if (fd < 0) return -1;
    ssize_t n = write(fd, tx, sizeof(Transaction));
    close(fd);
    return (n == (ssize_t)sizeof(Transaction)) ? 0 : -1;
}

/* ══════════════════════════════════════════════════════
   Command handlers
   ══════════════════════════════════════════════════════ */

static void cmd_register(int fd, const char *args)
{
    char username[64] = {0}, password[64] = {0}, role[16] = {0};
    if (sscanf(args, "%63s %63s %15s", username, password, role) != 3) {
        send_line(fd, "ERR usage: REGISTER <username> <password> <role>\n");
        return;
    }

    char wallet[WALLET_LEN] = {0};
    if (auth_register(g_state.users_path, username, password, role, wallet) < 0) {
        send_line(fd, "ERR username already exists or invalid role\n");
        return;
    }

    char resp[256];
    if (strcmp(role, "guest") == 0)
        snprintf(resp, sizeof(resp), "OK registered as guest (no wallet)\n");
    else
        snprintf(resp, sizeof(resp), "OK registered  wallet=%s\n", wallet);

    send_line(fd, resp);
}

static void cmd_login(int fd, const char *args,
                      User *session, int *logged_in, int *miner_slot)
{
    char username[64] = {0}, password[64] = {0};
    if (sscanf(args, "%63s %63s", username, password) != 2) {
        send_line(fd, "ERR usage: LOGIN <username> <password>\n");
        return;
    }

    User u;
    memset(&u, 0, sizeof(u));
    if (auth_login(g_state.users_path, username, password, &u) < 0) {
        send_line(fd, "ERR invalid credentials\n");
        return;
    }

    *session   = u;
    *logged_in = 1;

    /* If miner role: claim a slot and spawn a miner thread */
    if (strcmp(u.role, "miner") == 0) {
        pthread_mutex_lock(&g_state.miner_slot_lock);
        int slot = -1;
        for (int i = 0; i < MAX_MINER_SLOTS; i++) {
            if (!g_state.miners[i].active) { slot = i; break; }
        }
        if (slot >= 0) {
            g_state.miners[slot].active      = 1;
            g_state.miners[slot].should_stop = 0;
            strncpy(g_state.miners[slot].wallet_addr,
                    u.wallet_addr, WALLET_LEN - 1);
            *miner_slot = slot;
        }
        pthread_mutex_unlock(&g_state.miner_slot_lock);

        if (slot >= 0) {
            pthread_create(&g_state.miners[slot].tid, NULL,
                           miner_thread, &g_state.miners[slot]);
            pthread_detach(g_state.miners[slot].tid);
            printf("[handler] miner user '%s' → slot %d  wallet=%.16s\n",
                   u.username, slot, u.wallet_addr);
        } else {
            printf("[handler] WARNING: no free miner slots for '%s'\n",
                   u.username);
        }
    }

    char resp[256];
    snprintf(resp, sizeof(resp), "OK logged in  role=%s  wallet=%s\n",
             u.role, u.wallet_addr);
    send_line(fd, resp);
}

static void cmd_submit(int fd, const char *args, const User *u)
{
    if (!auth_permitted(u->role, "submit_tx")) {
        send_line(fd, "ERR not permitted for your role\n");
        return;
    }

    char to_wallet[WALLET_LEN] = {0};
    double amount = 0.0;
    if (sscanf(args, "%64s %lf", to_wallet, &amount) != 2 || amount <= 0) {
        send_line(fd, "ERR usage: SUBMIT <to_wallet> <amount>\n");
        return;
    }

    /* check sender balance */
    double balance = ledger_balance(g_state.ledger_path, u->wallet_addr);
    if (balance < amount) {
        char resp[128];
        snprintf(resp, sizeof(resp),
                 "ERR insufficient balance (%.4f available)\n", balance);
        send_line(fd, resp);
        return;
    }

    /* build transaction */
    Transaction tx;
    memset(&tx, 0, sizeof(tx));
    tx.timestamp = time(NULL);
    tx.amount    = amount;
    strncpy(tx.from_wallet, u->wallet_addr, WALLET_LEN - 1);
    strncpy(tx.to_wallet,   to_wallet,      WALLET_LEN - 1);
    hash_tx_id(tx.from_wallet, tx.to_wallet, tx.amount, tx.timestamp, tx.tx_id);

    /* send to mempool via FIFO */
    if (send_to_fifo(&tx) < 0) {
        send_line(fd, "ERR could not reach mempool (server error)\n");
        return;
    }

    /* register push-notification so miner can confirm to this client */
    pthread_mutex_lock(&g_state.tx_notif_lock);
    for (int i = 0; i < MAX_TX_NOTIFS; i++) {
        if (g_state.tx_notifs[i].client_fd == -1) {
            strncpy(g_state.tx_notifs[i].tx_id, tx.tx_id, HASH_LEN - 1);
            g_state.tx_notifs[i].client_fd = fd;
            clock_gettime(CLOCK_MONOTONIC, &g_state.tx_notifs[i].submit_time);
            break;
        }
    }
    pthread_mutex_unlock(&g_state.tx_notif_lock);

    char resp[256];
    snprintf(resp, sizeof(resp),
             "OK tx submitted  tx_id=%s\n"
             "  [you will be notified when it is mined]\n",
             tx.tx_id);
    send_line(fd, resp);
}

static void cmd_balance(int fd, const User *u)
{
    if (!auth_permitted(u->role, "view_balance")) {
        send_line(fd, "ERR not permitted for your role\n");
        return;
    }

    double bal = ledger_balance(g_state.ledger_path, u->wallet_addr);
    char resp[256];
    snprintf(resp, sizeof(resp), "OK balance=%.4f  wallet=%s\n",
             bal, u->wallet_addr);
    send_line(fd, resp);
}

/* ── LOOKUP <username> — return full wallet address ────────
   Public command (no login required).  Lets clients discover
   the exact 32-char wallet of any registered user before
   submitting a transaction.                                 */
static void cmd_lookup(int fd, const char *args)
{
    char username[64] = {0};
    if (sscanf(args, "%63s", username) != 1) {
        send_line(fd, "ERR usage: LOOKUP <username>\n");
        return;
    }

    int ufd = open(g_state.users_path, O_RDONLY);
    if (ufd < 0) { send_line(fd, "ERR cannot open user db\n"); return; }

    FILE *fp = fdopen(dup(ufd), "r");
    close(ufd);
    if (!fp) { send_line(fd, "ERR internal error\n"); return; }

    char line[512];
    int  found = 0;
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\n")] = '\0';
        /* format: username|pw_hash|wallet|role */
        char *name   = strtok(line, "|");
        char *pw     = strtok(NULL, "|");   (void)pw;
        char *wallet = strtok(NULL, "|");
        char *role   = strtok(NULL, "|");
        if (!name || !wallet || !role) continue;
        if (strcmp(name, username) == 0) {
            char resp[256];
            if (strcmp(wallet, "none") == 0) {
                snprintf(resp, sizeof(resp),
                         "ERR user '%s' is a guest and has no wallet\n",
                         username);
            } else {
                snprintf(resp, sizeof(resp),
                         "OK wallet=%s  user=%s  role=%s\n",
                         wallet, name, role);
            }
            send_line(fd, resp);
            found = 1;
            break;
        }
    }
    fclose(fp);

    if (!found) {
        char resp[128];
        snprintf(resp, sizeof(resp), "ERR user '%s' not found\n", username);
        send_line(fd, resp);
    }
}

static void cmd_view_chain(int fd)
{
    send_line(fd, "OK chain follows\n");
    ledger_print_chain(g_state.ledger_path, fd);
    send_line(fd, "END\n");
}

static void cmd_verify(int fd, const char *args)
{
    char tx_id[HASH_LEN] = {0};
    if (sscanf(args, "%64s", tx_id) != 1) {
        send_line(fd, "ERR usage: VERIFY <tx_id>\n");
        return;
    }

    Transaction tx;
    int block_index = -1;
    memset(&tx, 0, sizeof(tx));

    if (!ledger_find_tx(g_state.ledger_path, tx_id, &tx, &block_index)) {
        send_line(fd, "ERR transaction not found in ledger\n");
        return;
    }

    char resp[512];
    snprintf(resp, sizeof(resp),
             "OK tx verified\n"
             "  block     : #%d\n"
             "  tx_id     : %s\n"
             "  from      : %s\n"
             "  to        : %s\n"
             "  amount    : %.4f\n"
             "  timestamp : %s",
             block_index, tx.tx_id,
             tx.from_wallet, tx.to_wallet,
             tx.amount, ctime(&tx.timestamp));
    send_line(fd, resp);
}

static void cmd_mempool_stats(int fd, const User *u)
{
    if (!auth_permitted(u->role, "view_mempool")) {
        send_line(fd, "ERR not permitted for your role\n");
        return;
    }

    int sz = mempool_size(&g_state.mempool);
    char resp[128];
    snprintf(resp, sizeof(resp),
             "OK mempool  pending=%d  threshold=%d  active_miner=%d\n",
             sz, g_state.block_threshold, g_state.active_miner);
    send_line(fd, resp);
}

/* ──────────────────────────────────────────────────────
   FAUCET — testnet-style coinbase drip
   Rules (mirrors real testnets):
     • user and miner roles only (not guest)
     • fixed FAUCET_AMOUNT per drip
     • per-user cooldown of FAUCET_COOLDOWN_SECS
     • coinbase tx goes through the normal FIFO → mempool → miner pipeline
       (coins appear in balance only after a block is mined)
   ────────────────────────────────────────────────────── */
static void cmd_faucet(int fd, const User *u)
{
    if (!auth_permitted(u->role, "faucet")) {
        send_line(fd, "ERR not permitted for your role (guest cannot use faucet)\n");
        return;
    }

    /* ── cooldown check ──────────────────────────────────── */
    time_t now  = time(NULL);
    pthread_mutex_lock(&g_state.faucet_lock);

    time_t last = 0;
    int    slot = -1;
    for (int i = 0; i < g_state.faucet_log_size; i++) {
        if (strcmp(g_state.faucet_log[i].username, u->username) == 0) {
            last = g_state.faucet_log[i].last_claim;
            slot = i;
            break;
        }
    }

    if (last > 0 && (now - last) < (time_t)FAUCET_COOLDOWN_SECS) {
        long wait = (long)(FAUCET_COOLDOWN_SECS - (now - last));
        pthread_mutex_unlock(&g_state.faucet_lock);
        char resp[128];
        snprintf(resp, sizeof(resp),
                 "ERR faucet cooldown  retry in %lds\n", wait);
        send_line(fd, resp);
        return;
    }

    /* record this claim */
    if (slot >= 0) {
        g_state.faucet_log[slot].last_claim = now;
    } else if (g_state.faucet_log_size < FAUCET_MAX_USERS) {
        int n = g_state.faucet_log_size++;
        strncpy(g_state.faucet_log[n].username, u->username,
                sizeof(g_state.faucet_log[n].username) - 1);
        g_state.faucet_log[n].last_claim = now;
    }
    pthread_mutex_unlock(&g_state.faucet_lock);

    /* ── build coinbase transaction ─────────────────────────── */
    Transaction tx;
    memset(&tx, 0, sizeof(tx));
    tx.timestamp = now;
    tx.amount    = FAUCET_AMOUNT;
    strncpy(tx.from_wallet, "system",       WALLET_LEN - 1);
    strncpy(tx.to_wallet,   u->wallet_addr, WALLET_LEN - 1);
    hash_tx_id(tx.from_wallet, tx.to_wallet,
               tx.amount, tx.timestamp, tx.tx_id);

    if (send_to_fifo(&tx) < 0) {
        send_line(fd, "ERR faucet unreachable (mempool error)\n");
        return;
    }

    char resp[300];
    snprintf(resp, sizeof(resp),
             "OK faucet drip  amount=%.4f  tx_id=%s\n"
             "  coins appear after mining  cooldown=%ds\n",
             (double)FAUCET_AMOUNT, tx.tx_id, FAUCET_COOLDOWN_SECS);
    send_line(fd, resp);
    printf("[faucet] %s claimed %.0f coins  tx=%.16s\n",
           u->username, (double)FAUCET_AMOUNT, tx.tx_id);
}

/* ══════════════════════════════════════════════════════
   VERIFY_MERKLE <tx_id>
   Finds the block containing tx_id, rebuilds the Merkle
   tree, and prints the inclusion proof path.
   ══════════════════════════════════════════════════════ */
static void cmd_verify_merkle(int fd, const char *args)
{
    char tx_id[HASH_LEN] = {0};
    if (sscanf(args, "%64s", tx_id) != 1) {
        send_line(fd, "ERR usage: VERIFY_MERKLE <tx_id>\n");
        return;
    }

    Block b;
    memset(&b, 0, sizeof(b));
    if (ledger_find_block_for_tx(g_state.ledger_path, tx_id, &b) < 0) {
        send_line(fd, "ERR transaction not found in ledger\n");
        return;
    }

    /* Find the leaf index */
    int leaf_idx = -1;
    for (int i = 0; i < b.tx_count; i++) {
        if (strcmp(b.txs[i].tx_id, tx_id) == 0) {
            leaf_idx = i;
            break;
        }
    }
    if (leaf_idx < 0) {
        send_line(fd, "ERR internal: tx found in block but index lost\n");
        return;
    }

    MerkleProof proof;
    if (build_merkle_proof(b.txs, b.tx_count, leaf_idx, &proof) < 0) {
        send_line(fd, "ERR failed to build Merkle proof\n");
        return;
    }

    /* Verify proof root matches stored merkle_root */
    int valid = (strcmp(proof.computed_root, b.merkle_root) == 0);

    char resp[2048];
    int  off = 0;

    off += snprintf(resp + off, sizeof(resp) - off,
        "OK tx verified via Merkle proof\n"
        "  Block      : #%d\n"
        "  tx_id      : %s\n"
        "  Leaf hash  : %s\n"
        "  Proof path :\n",
        b.index, tx_id, proof.leaf_hash);

    char running[HASH_LEN];
    strncpy(running, proof.leaf_hash, HASH_LEN - 1);

    for (int i = 0; i < proof.depth; i++) {
        MerkleProofStep *s = &proof.steps[i];
        char parent[HASH_LEN];
        char combined[256];

        if (s->direction == MERKLE_LEFT) {
            /* current node is LEFT child */
            snprintf(combined, sizeof(combined),
                     "merkle_pair:%s:%s", running, s->sibling);
        } else {
            /* current node is RIGHT child */
            snprintf(combined, sizeof(combined),
                     "merkle_pair:%s:%s", s->sibling, running);
        }
        /* Recompute parent using same hash_string */
        hash_string(combined, parent);

        off += snprintf(resp + off, sizeof(resp) - off,
            "    [%s] sibling=%.16s...  parent=%.16s...\n",
            s->direction == MERKLE_LEFT ? "L→R" : "R→L",
            s->sibling, parent);

        strncpy(running, parent, HASH_LEN - 1);
    }

    off += snprintf(resp + off, sizeof(resp) - off,
        "  Stored root: %.32s\n"
        "  Computed   : %.32s\n"
        "  Result     : %s\n",
        b.merkle_root, proof.computed_root,
        valid ? "VALID ✓" : "INVALID ✗");

    send_line(fd, resp);
}


void *handler_thread(void *arg)
{
    HandlerArg *ha = (HandlerArg *)arg;
    int fd         = ha->client_fd;
    free(ha);

    User session;
    memset(&session, 0, sizeof(session));
    int logged_in  = 0;
    int miner_slot = -1;   /* slot claimed if this user is a miner */

    send_line(fd, "WELCOME blockchain-sim  commands: REGISTER LOGIN "
                  "VIEW_CHAIN VERIFY VERIFY_CHAIN VERIFY_MERKLE "
                  "SUBMIT BALANCE LOOKUP FAUCET MEMPOOL_STATS QUIT\n");

    char line[RBUF];
    while (read_line(fd, line, sizeof(line)) >= 0) {
        /* split into command + args */
        char cmd[32]   = {0};
        char args[RBUF] = {0};
        sscanf(line, "%31s %[^\n]", cmd, args);

        if      (strcmp(cmd, "REGISTER") == 0)
            cmd_register(fd, args);

        else if (strcmp(cmd, "LOGIN") == 0)
            cmd_login(fd, args, &session, &logged_in, &miner_slot);

        else if (strcmp(cmd, "QUIT") == 0) {
            send_line(fd, "OK bye\n");
            break;
        }

        /* ── public commands — no login required (view_chain & verify_tx
           are public per the role table) ────────────────────────── */
        else if (strcmp(cmd, "VIEW_CHAIN") == 0)
            cmd_view_chain(fd);

        else if (strcmp(cmd, "VERIFY") == 0)
            cmd_verify(fd, args);

        else if (strcmp(cmd, "LOOKUP") == 0)
            cmd_lookup(fd, args);

        else if (strcmp(cmd, "VERIFY_CHAIN") == 0) {
            dprintf(fd, "OK verifying chain...\n");
            ledger_verify_chain(g_state.ledger_path, fd);
            dprintf(fd, "END\n");
        }

        else if (strcmp(cmd, "VERIFY_MERKLE") == 0)
            cmd_verify_merkle(fd, args);

        /* ── commands below require login ────────────────────────── */
        else if (!logged_in) {
            send_line(fd, "ERR please LOGIN first\n");
        }

        else if (strcmp(cmd, "SUBMIT") == 0)
            cmd_submit(fd, args, &session);

        else if (strcmp(cmd, "BALANCE") == 0)
            cmd_balance(fd, &session);

        else if (strcmp(cmd, "FAUCET") == 0)
            cmd_faucet(fd, &session);

        else if (strcmp(cmd, "MEMPOOL_STATS") == 0)
            cmd_mempool_stats(fd, &session);

        else
            send_line(fd, "ERR unknown command\n");
    }

    close(fd);

    /* If this was a miner, signal their thread to stop */
    if (miner_slot >= 0) {
        printf("[handler] miner slot %d released (user disconnected)\n", miner_slot);
        g_state.miners[miner_slot].should_stop = 1;
        /* Bump race_sem once so the thread can unblock from sem_timedwait */
        sem_post(&g_state.race_sem);
    }

    /* Purge any pending notifications for this fd */
    pthread_mutex_lock(&g_state.tx_notif_lock);
    for (int i = 0; i < MAX_TX_NOTIFS; i++)
        if (g_state.tx_notifs[i].client_fd == fd)
            g_state.tx_notifs[i].client_fd = -1;
    pthread_mutex_unlock(&g_state.tx_notif_lock);

    printf("[handler] client disconnected\n");
    return NULL;
}
