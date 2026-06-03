    #include "ledger.h"
#include "hash.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <ctype.h>

/* -- lock helpers ----------------------------------------------- */
static void lock_file(int fd, short type)
{
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = type;
    fl.l_whence = SEEK_SET;
    fl.l_start  = 0;
    fl.l_len    = 0;
    fcntl(fd, F_SETLKW, &fl);
}

static void unlock_file(int fd)
{
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start  = 0;
    fl.l_len    = 0;
    fcntl(fd, F_SETLK, &fl);
}

/* -- serialise one block to a line ------------------------------
   MERKLE format (8 fixed fields):
   idx|prev|hash|merkle_root|ts|miner|nonce|tx_count|tx...
   Detection: strlen(fields[3])==32 → merkle format             */
static void block_to_line(const Block *b, char *buf, int bufsz)
{
    int off = snprintf(buf, bufsz, "%d|%s|%s|%s|%ld|%d|%u|%d",
                       b->index, b->prev_hash, b->hash,
                       b->merkle_root[0] ? b->merkle_root : "0",
                       (long)b->timestamp, b->miner_id,
                       b->nonce, b->tx_count);

    for (int i = 0; i < b->tx_count; i++) {
        const Transaction *t = &b->txs[i];
        off += snprintf(buf + off, bufsz - off,
                        "|%s,%s,%s,%.6f,%ld",
                        t->tx_id, t->from_wallet, t->to_wallet,
                        t->amount, (long)t->timestamp);
    }
    snprintf(buf + off, bufsz - off, "\n");
}

/* -- parse one tx field "id,from,to,amount,ts" ------------------ */
static void parse_tx(const char *field, Transaction *t)
{
    char tmp[512];
    strncpy(tmp, field, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    char *sp;
    char *id   = strtok_r(tmp,  ",", &sp);
    char *from = strtok_r(NULL, ",", &sp);
    char *to   = strtok_r(NULL, ",", &sp);
    char *amt  = strtok_r(NULL, ",", &sp);
    char *ts   = strtok_r(NULL, ",", &sp);

    if (id)   strncpy(t->tx_id,       id,   HASH_LEN  - 1);
    if (from) strncpy(t->from_wallet, from, WALLET_LEN - 1);
    if (to)   strncpy(t->to_wallet,   to,   WALLET_LEN - 1);
    if (amt)  t->amount    = atof(amt);
    if (ts)   t->timestamp = (time_t)atol(ts);
}

/* -- returns 1 if str is a pure decimal integer (optional leading -) -- */
static int is_pure_int(const char *s)
{
    if (!s || !*s) return 0;
    if (*s == '-') s++;
    if (!*s) return 0;
    while (*s) { if (!isdigit((unsigned char)*s)) return 0; s++; }
    return 1;
}

/* -- parse one ledger line into a Block -------------------------
   Handles three formats transparently:
     OLD  (6 fixed):  idx|prev|hash|ts|miner|tx_count|tx...
     POW  (7 fixed):  idx|prev|hash|ts|miner|nonce|tx_count|tx...
     MRKL (8 fixed):  idx|prev|hash|merkle_root|ts|miner|nonce|tx_count|tx...

   Detection:
     strlen(fields[3])==32  → MRKL (hash string, never a timestamp)
     is_pure_int(fields[6]) → POW
     else                   → OLD                                   */
static int line_to_block(char *line, Block *b)
{
    line[strcspn(line, "\n")] = '\0';

    char *fields[8 + MAX_TX_PER_BLOCK + 2];
    int   nf = 0;
    char *p  = line;
    while (nf < (int)(sizeof(fields)/sizeof(fields[0]))) {
        fields[nf++] = p;
        char *pipe = strchr(p, '|');
        if (!pipe) break;
        *pipe = '\0';
        p     = pipe + 1;
    }

    if (nf < 6) return 0;

    /* Detect format */
    int tx_field_start;
    int is_mrkl = (strlen(fields[3]) == 32);
    int is_pow  = !is_mrkl && is_pure_int(fields[6]);

    b->index    = atoi(fields[0]);
    strncpy(b->prev_hash, fields[1], HASH_LEN - 1);
    strncpy(b->hash,      fields[2], HASH_LEN - 1);

    if (is_mrkl) {
        strncpy(b->merkle_root, fields[3], HASH_LEN - 1);
        b->timestamp = (time_t)atol(fields[4]);
        b->miner_id  = atoi(fields[5]);
        b->nonce     = (uint32_t)atol(fields[6]);
        b->tx_count  = atoi(fields[7]);
        tx_field_start = 8;
    } else if (is_pow) {
        b->timestamp = (time_t)atol(fields[3]);
        b->miner_id  = atoi(fields[4]);
        b->nonce     = (uint32_t)atol(fields[5]);
        b->tx_count  = atoi(fields[6]);
        tx_field_start = 7;
    } else {
        /* OLD format */
        b->timestamp = (time_t)atol(fields[3]);
        b->miner_id  = atoi(fields[4]);
        b->nonce     = 0;
        b->tx_count  = atoi(fields[5]);
        tx_field_start = 6;
    }

    if (b->tx_count < 0 || b->tx_count > MAX_TX_PER_BLOCK + 1) return 0;

    for (int i = 0; i < b->tx_count && (tx_field_start + i) < nf; i++)
        parse_tx(fields[tx_field_start + i], &b->txs[i]);

    return 1;
}

/* ============================================================
   Public API
   ============================================================ */

int ledger_init(const char *path)
{
    /* Always start fresh — remove old ledger for clean Merkle chain */
    unlink(path);

    Block g;
    memset(&g, 0, sizeof(g));
    g.index     = 0;
    g.miner_id  = -1;
    g.tx_count  = 1;
    g.nonce     = 0;
    g.timestamp = time(NULL);
    strncpy(g.prev_hash,          "0000000000000000000000000000000000000000", HASH_LEN - 1);
    strncpy(g.txs[0].tx_id,       "genesis",  HASH_LEN  - 1);
    strncpy(g.txs[0].from_wallet, "system",   WALLET_LEN - 1);
    strncpy(g.txs[0].to_wallet,   "system",   WALLET_LEN - 1);
    g.txs[0].amount    = 0.0;
    g.txs[0].timestamp = g.timestamp;

    compute_merkle_root(g.txs, g.tx_count, g.merkle_root);
    hash_block_pow(g.index, g.prev_hash, g.timestamp,
                   g.miner_id, g.nonce, g.merkle_root,
                   g.tx_count, g.txs, g.hash);

    return ledger_append_block(path, &g);
}

int ledger_append_block(const char *path, const Block *b)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return -1;

    lock_file(fd, F_WRLCK);

    char line[LEDGER_LINE_MAX];
    block_to_line(b, line, sizeof(line));

    ssize_t len     = (ssize_t)strlen(line);
    ssize_t written = write(fd, line, len);

    unlock_file(fd);
    close(fd);
    return (written == len) ? 0 : -1;
}

int ledger_get_last(const char *path, int *out_index, char *out_hash)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    lock_file(fd, F_RDLCK);

    FILE *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_file(fd); close(fd); return -1; }

    char line[LEDGER_LINE_MAX];
    char last[LEDGER_LINE_MAX];
    last[0] = '\0';

    while (fgets(line, sizeof(line), fp))
        strncpy(last, line, sizeof(last) - 1);

    fclose(fp);
    unlock_file(fd);
    close(fd);

    if (last[0] == '\0') return -1;

    Block b;
    memset(&b, 0, sizeof(b));
    if (!line_to_block(last, &b)) return -1;

    *out_index = b.index;
    strncpy(out_hash, b.hash, HASH_LEN - 1);
    return 0;
}

int ledger_find_tx(const char *path, const char *tx_id,
                   Transaction *out_tx, int *out_block_index)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;

    lock_file(fd, F_RDLCK);

    FILE *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_file(fd); close(fd); return 0; }

    char line[LEDGER_LINE_MAX];
    int  found = 0;

    while (!found && fgets(line, sizeof(line), fp)) {
        Block b;
        memset(&b, 0, sizeof(b));
        char tmp[LEDGER_LINE_MAX];
        strncpy(tmp, line, sizeof(tmp) - 1);
        if (!line_to_block(tmp, &b)) continue;

        for (int i = 0; i < b.tx_count; i++) {
            if (strcmp(b.txs[i].tx_id, tx_id) == 0) {
                *out_tx          = b.txs[i];
                *out_block_index = b.index;
                found = 1;
                break;
            }
        }
    }

    fclose(fp);
    unlock_file(fd);
    close(fd);
    return found;
}

double ledger_balance(const char *path, const char *wallet_addr)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0.0;

    lock_file(fd, F_RDLCK);

    FILE  *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_file(fd); close(fd); return 0.0; }

    char   line[LEDGER_LINE_MAX];
    double balance = 0.0;

    while (fgets(line, sizeof(line), fp)) {
        Block b;
        memset(&b, 0, sizeof(b));
        char tmp[LEDGER_LINE_MAX];
        strncpy(tmp, line, sizeof(tmp) - 1);
        if (!line_to_block(tmp, &b)) continue;

        for (int i = 0; i < b.tx_count; i++) {
            if (strcmp(b.txs[i].to_wallet,   wallet_addr) == 0)
                balance += b.txs[i].amount;
            if (strcmp(b.txs[i].from_wallet, wallet_addr) == 0)
                balance -= b.txs[i].amount;
        }
    }

    fclose(fp);
    unlock_file(fd);
    close(fd);
    return balance;
}

void ledger_print_chain(const char *path, int out_fd)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { dprintf(out_fd, "ERR cannot open ledger\n"); return; }

    lock_file(fd, F_RDLCK);
    FILE *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_file(fd); close(fd); return; }

    char line[LEDGER_LINE_MAX];
    while (fgets(line, sizeof(line), fp)) {
        Block b;
        memset(&b, 0, sizeof(b));
        char tmp[LEDGER_LINE_MAX];
        strncpy(tmp, line, sizeof(tmp) - 1);
        if (!line_to_block(tmp, &b)) continue;

        dprintf(out_fd,
                "--- Block #%d ---\n"
                "  Hash        : %.32s\n"
                "  PrevHash    : %.32s\n"
                "  MerkleRoot  : %.32s\n"
                "  Miner       : %d\n"
                "  Nonce       : %u\n"
                "  Time        : %s"
                "  Txs         : %d\n",
                b.index, b.hash, b.prev_hash, b.merkle_root,
                b.miner_id, b.nonce,
                ctime(&b.timestamp), b.tx_count);

        for (int i = 0; i < b.tx_count; i++) {
            Transaction *t = &b.txs[i];
            if (strcmp(t->tx_id, "genesis") == 0) {
                dprintf(out_fd, "  [genesis block]\n");
            } else if (strcmp(t->from_wallet, "coinbase") == 0) {
                dprintf(out_fd,
                        "  TX %d [COINBASE]: miner reward\n"
                        "    To     : %.32s\n"
                        "    Amount : +%.4f\n",
                        i + 1, t->to_wallet, t->amount);
            } else {
                dprintf(out_fd,
                        "  TX %d: %s\n"
                        "    From   : %.32s\n"
                        "    To     : %.32s\n"
                        "    Amount : %.4f\n",
                        i + 1, t->tx_id,
                        t->from_wallet, t->to_wallet, t->amount);
            }
        }
        dprintf(out_fd, "\n");
    }

    fclose(fp);
    unlock_file(fd);
    close(fd);
}

/* ============================================================
   ledger_verify_chain -- hash + prev_hash + merkle_root check
   ============================================================ */
int ledger_verify_chain(const char *path, int out_fd)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) { dprintf(out_fd, "ERR cannot open ledger\n"); return -1; }

    lock_file(fd, F_RDLCK);
    FILE *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_file(fd); close(fd); return -1; }

    char prev_hash[HASH_LEN] = {0};
    int  block_num = 0;
    int  ok        = 1;
    char line[LEDGER_LINE_MAX];

    while (fgets(line, sizeof(line), fp)) {
        Block b;
        memset(&b, 0, sizeof(b));
        char tmp[LEDGER_LINE_MAX];
        strncpy(tmp, line, sizeof(tmp) - 1);

        if (!line_to_block(tmp, &b)) {
            dprintf(out_fd, "  CORRUPT: block #%d parse failed\n", block_num);
            ok = 0; block_num++; continue;
        }

        /* 1. Recompute block hash */
        char computed_hash[HASH_LEN];
        hash_block_pow(b.index, b.prev_hash, b.timestamp,
                       b.miner_id, b.nonce, b.merkle_root,
                       b.tx_count, b.txs, computed_hash);

        if (strcmp(computed_hash, b.hash) != 0) {
            dprintf(out_fd,
                    "  INVALID: block #%d hash mismatch\n"
                    "    stored   : %.32s\n"
                    "    computed : %.32s\n",
                    b.index, b.hash, computed_hash);
            ok = 0;
        }

        /* 2. Check chain linkage */
        if (block_num > 0 && strcmp(b.prev_hash, prev_hash) != 0) {
            dprintf(out_fd,
                    "  BROKEN:  block #%d prev_hash mismatch\n"
                    "    expected : %.32s\n"
                    "    found    : %.32s\n",
                    b.index, prev_hash, b.prev_hash);
            ok = 0;
        }

        /* 3. Verify Merkle root (only for blocks that have it) */
        if (b.merkle_root[0] && strcmp(b.merkle_root, "0") != 0) {
            char computed_merkle[HASH_LEN];
            compute_merkle_root(b.txs, b.tx_count, computed_merkle);
            if (strcmp(computed_merkle, b.merkle_root) != 0) {
                dprintf(out_fd,
                        "  TAMPERED: block #%d merkle_root mismatch\n"
                        "    stored   : %.32s\n"
                        "    computed : %.32s\n",
                        b.index, b.merkle_root, computed_merkle);
                ok = 0;
            }
        }

        strncpy(prev_hash, b.hash, HASH_LEN - 1);
        block_num++;
    }

    fclose(fp);
    unlock_file(fd);
    close(fd);

    if (ok)
        dprintf(out_fd,
                "OK chain verified  blocks=%d"
                "  hashes=OK  linkage=OK  merkle=OK\n", block_num);
    else
        dprintf(out_fd, "ERR chain integrity FAILED\n");

    return ok ? 0 : -1;
}

/* ============================================================
   ledger_find_block_for_tx -- returns block containing tx_id
   Needed by VERIFY_MERKLE to rebuild the tree.
   ============================================================ */
int ledger_find_block_for_tx(const char *path, const char *tx_id, Block *out_block)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    lock_file(fd, F_RDLCK);
    FILE *fp = fdopen(dup(fd), "r");
    if (!fp) { unlock_file(fd); close(fd); return -1; }

    char line[LEDGER_LINE_MAX];
    int  found = 0;

    while (!found && fgets(line, sizeof(line), fp)) {
        Block b;
        memset(&b, 0, sizeof(b));
        char tmp[LEDGER_LINE_MAX];
        strncpy(tmp, line, sizeof(tmp) - 1);
        if (!line_to_block(tmp, &b)) continue;

        for (int i = 0; i < b.tx_count; i++) {
            if (strcmp(b.txs[i].tx_id, tx_id) == 0) {
                *out_block = b;
                found = 1;
                break;
            }
        }
    }

    fclose(fp);
    unlock_file(fd);
    close(fd);
    return found ? 0 : -1;
}
