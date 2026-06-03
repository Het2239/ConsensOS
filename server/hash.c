#include "hash.h"
#include "state.h"
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#include <string.h>

/* -- djb2 ------------------------------------------------ */
static unsigned long djb2(const char *str)
{
    unsigned long hash = 5381;
    int c;
    while ((c = (unsigned char)*str++))
        hash = ((hash << 5) + hash) + c;
    return hash;
}

static unsigned long djb2_mix(const char *str, unsigned long seed)
{
    unsigned long hash = seed;
    int c;
    while ((c = (unsigned char)*str++))
        hash = ((hash << 5) + hash) + c;
    return hash;
}

static void to_hex(unsigned long h1, unsigned long h2, char *out)
{
    snprintf(out, HASH_LEN, "%016lx%016lx", h1, h2);
}

/* -- public API ------------------------------------------ */

void hash_string(const char *input, char *out)
{
    unsigned long h1 = djb2(input);
    unsigned long h2 = djb2_mix(input, h1 ^ 0xdeadbeefcafeUL);
    to_hex(h1, h2, out);
}

void hash_wallet(const char *username, char *out)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "wallet:%s:%ld", username, (long)time(NULL));
    hash_string(buf, out);
}

void hash_tx_id(const char *from, const char *to, double amount,
                time_t ts, char *out)
{
    struct timespec ns;
    clock_gettime(CLOCK_MONOTONIC, &ns);
    char buf[512];
    snprintf(buf, sizeof(buf), "tx:%s:%s:%.6f:%ld:%ld",
             from, to, amount, (long)ts, ns.tv_nsec);
    hash_string(buf, out);
}

/* -- block hash input builder ---------------------------- */
static int build_block_buf(char *buf, int bufsz,
                           int index, const char *prev_hash, time_t ts,
                           int miner_id, uint32_t nonce,
                           const char *merkle_root,
                           int tx_count, const Transaction *txs)
{
    int offset = snprintf(buf, bufsz,
                          "block:%d:%s:%ld:%d:%u:%s:%d",
                          index, prev_hash, (long)ts,
                          miner_id, nonce,
                          merkle_root ? merkle_root : "0",
                          tx_count);

    for (int i = 0; i < tx_count && offset < bufsz - 70; i++)
        offset += snprintf(buf + offset, bufsz - offset,
                           ":%s", txs[i].tx_id);
    return offset;
}

void hash_block(int index, const char *prev_hash, time_t ts,
                int miner_id, int tx_count, const void *txs_raw,
                char *out)
{
    char buf[1024];
    build_block_buf(buf, sizeof(buf), index, prev_hash, ts,
                    miner_id, 0, NULL,
                    tx_count, (const Transaction *)txs_raw);
    hash_string(buf, out);
}

void hash_block_pow(int index, const char *prev_hash, time_t ts,
                    int miner_id, uint32_t nonce,
                    const char *merkle_root,
                    int tx_count, const void *txs_raw,
                    char *out)
{
    char buf[1024];
    build_block_buf(buf, sizeof(buf), index, prev_hash, ts,
                    miner_id, nonce, merkle_root,
                    tx_count, (const Transaction *)txs_raw);
    hash_string(buf, out);
}

/* ========================================================
   Merkle tree implementation
   ======================================================== */

/* Hash a single tx: H(tx_id) */
static void leaf_hash(const char *tx_id, char *out)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "merkle_leaf:%s", tx_id);
    hash_string(buf, out);
}

/* Hash two child nodes: H(left || right) */
static void pair_hash(const char *left, const char *right, char *out)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "merkle_pair:%s:%s", left, right);
    hash_string(buf, out);
}

/*
 * compute_merkle_root -- builds the tree bottom-up.
 *
 * With N txs, level 0 has N leaf hashes (duplicate last if N is odd).
 * Each subsequent level halves the count until one root remains.
 */
void compute_merkle_root(const void *txs_raw, int count, char *out)
{
    const Transaction *txs = (const Transaction *)txs_raw;

    if (count == 0) {
        hash_string("merkle_empty", out);
        return;
    }
    if (count == 1) {
        leaf_hash(txs[0].tx_id, out);
        return;
    }

    /* Build leaf level (max 6: 5 user txs + 1 coinbase) */
    char level[MAX_TX_PER_BLOCK + 2][HASH_LEN];
    for (int i = 0; i < count; i++)
        leaf_hash(txs[i].tx_id, level[i]);

    int n = count;
    char next[MAX_TX_PER_BLOCK + 2][HASH_LEN];

    while (n > 1) {
        int next_n = 0;
        for (int i = 0; i < n; i += 2) {
            int j = (i + 1 < n) ? i + 1 : i;  /* duplicate last if odd */
            pair_hash(level[i], level[j], next[next_n++]);
        }
        n = next_n;
        memcpy(level, next, n * HASH_LEN);
    }

    strncpy(out, level[0], HASH_LEN - 1);
    out[HASH_LEN - 1] = '\0';
}

/*
 * build_merkle_proof -- generates the inclusion proof for txs[leaf_idx].
 *
 * Stores the sibling hash at each level and the direction of the current
 * node (L=0 means it is the left child, R=1 means it is the right child).
 * The verifier walks the steps[] array, hashing their way to the root.
 */
int build_merkle_proof(const void *txs_raw, int count,
                       int leaf_idx, MerkleProof *proof)
{
    const Transaction *txs = (const Transaction *)txs_raw;

    if (leaf_idx < 0 || leaf_idx >= count) return -1;

    memset(proof, 0, sizeof(*proof));

    /* Build leaf level */
    char level[MAX_TX_PER_BLOCK + 2][HASH_LEN];
    int  n = count;
    for (int i = 0; i < n; i++)
        leaf_hash(txs[i].tx_id, level[i]);

    leaf_hash(txs[leaf_idx].tx_id, proof->leaf_hash);

    int cur_idx = leaf_idx;
    int depth   = 0;
    char next[MAX_TX_PER_BLOCK + 2][HASH_LEN];

    while (n > 1) {
        /* Find sibling */
        int sibling_idx;
        if (cur_idx % 2 == 0) {
            /* current is left child */
            sibling_idx = (cur_idx + 1 < n) ? cur_idx + 1 : cur_idx;
            proof->steps[depth].direction = MERKLE_LEFT;   /* I am left */
        } else {
            /* current is right child */
            sibling_idx = cur_idx - 1;
            proof->steps[depth].direction = MERKLE_RIGHT;  /* I am right */
        }
        strncpy(proof->steps[depth].sibling, level[sibling_idx], HASH_LEN - 1);
        depth++;

        /* Build next level */
        int next_n = 0;
        for (int i = 0; i < n; i += 2) {
            int j = (i + 1 < n) ? i + 1 : i;
            pair_hash(level[i], level[j], next[next_n++]);
        }
        cur_idx = cur_idx / 2;
        n = next_n;
        memcpy(level, next, n * HASH_LEN);
    }

    proof->depth = depth;
    strncpy(proof->computed_root, level[0], HASH_LEN - 1);
    return 0;
}
