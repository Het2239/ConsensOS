#ifndef LEDGER_H
#define LEDGER_H

#include "state.h"

/* write the genesis block if ledger is empty -- call once at startup */
int  ledger_init(const char *path);

/* append a fully formed block -- acquires F_WRLCK internally */
int  ledger_append_block(const char *path, const Block *b);

/* get the last block's index and hash -- used by miners before mining */
int  ledger_get_last(const char *path, int *out_index, char *out_hash);

/* find a transaction by tx_id -- acquires F_RDLCK internally
   returns 1 if found (fills *out_tx and *out_block_index), 0 if not found */
int  ledger_find_tx(const char *path, const char *tx_id,
                    Transaction *out_tx, int *out_block_index);

/* compute wallet balance by scanning the full ledger -- F_RDLCK */
double ledger_balance(const char *path, const char *wallet_addr);

/* print entire chain to a file descriptor (e.g. client socket) */
void ledger_print_chain(const char *path, int fd);

/* cryptographic integrity check: recomputes every block's PoW hash,
   chain linkage, and merkle_root. Writes report to out_fd.
   Returns 0 if valid, -1 if corrupt. */
int  ledger_verify_chain(const char *path, int out_fd);

/* find the full block that contains tx_id -- needed for Merkle proof.
   Returns 0 if found (fills *out_block), -1 if not found. */
int  ledger_find_block_for_tx(const char *path, const char *tx_id,
                               Block *out_block);

#endif /* LEDGER_H */
