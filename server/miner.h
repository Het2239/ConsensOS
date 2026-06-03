#ifndef MINER_H
#define MINER_H

#include "state.h"

/* thread function — pass MinerCtx* as arg */
void *miner_thread(void *arg);

#endif /* MINER_H */
