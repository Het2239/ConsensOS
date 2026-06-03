#ifndef MEMPOOL_H
#define MEMPOOL_H

#include "state.h"

/* initialise the mempool struct (mutexes, cond, semaphores) */
void mempool_init(Mempool *mp);

/* push a transaction — locks mutex, signals cond, returns 0 on success */
int  mempool_push(Mempool *mp, const Transaction *tx);

/* pop up to max_count txs into out_txs — locks mutex
   returns number of txs actually popped                 */
int  mempool_pop_batch(Mempool *mp, Transaction *out_txs, int max_count);

/* return current queue size (briefly locks mutex) */
int  mempool_size(Mempool *mp);

/* the mempool manager thread function — reads FIFO, pushes to mempool */
void *mempool_manager_thread(void *arg);

#endif /* MEMPOOL_H */
