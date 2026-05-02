#include "hash.h"
#include "state.h"
#include <stdint.h>
#include <time.h>
#include <stdio.h>
#include <string.h>

/* -- djb2 hash -> unsigned long --------------------------------- */
static unsigned long djb2(const char *str)
{
    unsigned long hash = 5381;
    int c;
    while ((c = (unsigned char)*str++))
        hash = ((hash << 5) + hash) + c;
    return hash;
}

/* -- mix two hash values for longer inputs ---------------------- */
static unsigned long djb2_mix(const char *str, unsigned long seed)
{
    unsigned long hash = seed;
    int c;
    while ((c = (unsigned char)*str++))
        hash = ((hash << 5) + hash) + c;
    return hash;
}

/* -- write hash as 32-char hex string + null -------------------- */
static void to_hex(unsigned long h1, unsigned long h2, char *out)
{
    snprintf(out, HASH_LEN, "%016lx%016lx", h1, h2);
}

/* -- public API ------------------------------------------------- */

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
    clock_gettime(CLOCK_MONOTONIC, &ns);   /* sub-second nonce */
    char buf[512];
    snprintf(buf, sizeof(buf), "tx:%s:%s:%.6f:%ld:%ld",
             from, to, amount, (long)ts, ns.tv_nsec);
    hash_string(buf, out);
}

/* -- build the canonical hash input for a block ----------------- */
static int build_block_buf(char *buf, int bufsz,
                           int index, const char *prev_hash, time_t ts,
                           int miner_id, uint32_t nonce,
                           int tx_count, const Transaction *txs)
{
    int offset = snprintf(buf, bufsz,
                          "block:%d:%s:%ld:%d:%u:%d",
                          index, prev_hash, (long)ts,
                          miner_id, nonce, tx_count);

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
                    miner_id, 0 /* nonce=0 for genesis/compat */,
                    tx_count, (const Transaction *)txs_raw);
    hash_string(buf, out);
}

/* -- PoW variant: includes nonce in input ----------------------- */
void hash_block_pow(int index, const char *prev_hash, time_t ts,
                    int miner_id, uint32_t nonce,
                    int tx_count, const void *txs_raw,
                    char *out)
{
    char buf[1024];
    build_block_buf(buf, sizeof(buf), index, prev_hash, ts,
                    miner_id, nonce,
                    tx_count, (const Transaction *)txs_raw);
    hash_string(buf, out);
}
