#ifndef HASH_H
#define HASH_H

#include <stdint.h>
#include <time.h>

/* djb2 hash of a string -> hex string written into out (must be HASH_LEN bytes) */
void hash_string(const char *input, char *out);

/* generate wallet address from username + current time */
void hash_wallet(const char *username, char *out);

/* generate tx ID from from_wallet + to_wallet + amount + timestamp + ns nonce */
void hash_tx_id(const char *from, const char *to, double amount,
                time_t ts, char *out);

/* hash an entire block's content (all fields except hash itself), nonce=0 */
void hash_block(int index, const char *prev_hash, time_t ts,
                int miner_id, int tx_count, const void *txs,
                char *out);

/* PoW variant: includes nonce in the hash input.
   Miners call this in a loop, incrementing nonce each iteration, until
   the output starts with `difficulty` leading zero hex-characters. */
void hash_block_pow(int index, const char *prev_hash, time_t ts,
                    int miner_id, uint32_t nonce,
                    int tx_count, const void *txs,
                    char *out);

#endif /* HASH_H */
