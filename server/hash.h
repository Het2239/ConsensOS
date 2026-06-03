#ifndef HASH_H
#define HASH_H

#include <stdint.h>
#include <time.h>

/* -- core hash (djb2 → 32-char hex string) -------------- */
void hash_string(const char *input, char *out);

/* -- wallet address: time-based (unique per registration) */
void hash_wallet(const char *username, char *out);

/* -- tx ID: includes nanosecond nonce for uniqueness ----- */
void hash_tx_id(const char *from, const char *to, double amount,
                time_t ts, char *out);

/* -- block hash (no nonce, compat only) ------------------ */
void hash_block(int index, const char *prev_hash, time_t ts,
                int miner_id, int tx_count, const void *txs,
                char *out);

/* -- block hash for PoW: includes nonce + merkle_root ---- */
void hash_block_pow(int index, const char *prev_hash, time_t ts,
                    int miner_id, uint32_t nonce,
                    const char *merkle_root,
                    int tx_count, const void *txs,
                    char *out);

/* ========================================================
   Merkle tree
   ======================================================== */
#define MAX_MERKLE_DEPTH 8   /* ceil(log2(MAX_TX_PER_BLOCK+1+padding)) */

/* Direction constants for proof path */
#define MERKLE_LEFT  0
#define MERKLE_RIGHT 1

typedef struct {
    char sibling[64];  /* 32-char hex hash of sibling node */
    int  direction;    /* MERKLE_LEFT/RIGHT = position of *this* node */
} MerkleProofStep;

typedef struct {
    char           leaf_hash[64];
    MerkleProofStep steps[MAX_MERKLE_DEPTH];
    int            depth;
    char           computed_root[64];
    int            valid;   /* 1 if computed_root matches stored merkle_root */
} MerkleProof;

/* Compute Merkle root from tx_ids of count transactions.
   out must be HASH_LEN bytes.                            */
void compute_merkle_root(const void *txs_raw, int count, char *out);

/* Build full inclusion proof for tx at index leaf_idx.
   Returns 0 on success, -1 if leaf_idx out of range.    */
int build_merkle_proof(const void *txs_raw, int count,
                       int leaf_idx, MerkleProof *proof);

#endif /* HASH_H */
