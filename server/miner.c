#include "miner.h"
#include "mempool.h"
#include "ledger.h"
#include "hash.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>

/* ============================================================
   Proof-of-Work nonce search
   find a nonce such that hash_block_pow() produces a hash
   whose first `difficulty` characters are all '0'.
   ============================================================ */
static int pow_search(Block *b, int difficulty, const char *prefix)
{
    b->nonce = 0;
    char candidate[HASH_LEN];

    printf("[miner %d] PoW search  difficulty=%d  block=#%d\n",
           b->miner_id, difficulty, b->index);

    while (1) {
        hash_block_pow(b->index, b->prev_hash, b->timestamp,
                       b->miner_id, b->nonce,
                       b->tx_count, b->txs, candidate);

        if (strncmp(candidate, prefix, difficulty) == 0) {
            strncpy(b->hash, candidate, HASH_LEN - 1);
            printf("[miner %d] found nonce=%-8u  hash=%.16s...  block=#%d\n",
                   b->miner_id, b->nonce, b->hash, b->index);
            return 0;
        }

        /* log progress every 50000 iterations so the race is visible */
        if (b->nonce > 0 && b->nonce % 50000 == 0)
            printf("[miner %d] searching... nonce=%u\n",
                   b->miner_id, b->nonce);

        b->nonce++;

        /* safety valve: 4 billion nonces is effectively infinite,
           but reset timestamp + nonce if we somehow wrap around */
        if (b->nonce == 0) {
            b->timestamp = time(NULL);
            printf("[miner %d] nonce wrapped — refreshing timestamp\n",
                   b->miner_id);
        }
    }
}

/* -- build and mine one block -----------------------------------
   txs[]  -- transactions already popped from mempool
   count  -- number of txs in this block
   id     -- miner id
   returns 0 on success, -1 if ledger write fails             */
static int do_mine(Transaction *txs, int count, int id)
{
    Block b;
    memset(&b, 0, sizeof(b));

    /* get the current chain tip */
    int  last_index = -1;
    char last_hash[HASH_LEN] = {0};

    if (ledger_get_last(g_state.ledger_path, &last_index, last_hash) < 0) {
        fprintf(stderr, "[miner %d] ERROR: cannot read ledger tip\n", id);
        return -1;
    }

    b.index     = last_index + 1;
    b.miner_id  = id;
    b.timestamp = time(NULL);
    b.tx_count  = count;
    b.nonce     = 0;
    strncpy(b.prev_hash, last_hash, HASH_LEN - 1);

    for (int i = 0; i < count; i++)
        b.txs[i] = txs[i];

    /* Proof of Work: search for a valid nonce */
    if (pow_search(&b, g_state.difficulty, g_state.pow_prefix) < 0)
        return -1;

    /* append to ledger -- ledger_append_block acquires WRLCK */
    if (ledger_append_block(g_state.ledger_path, &b) < 0) {
        fprintf(stderr, "[miner %d] ERROR: ledger write failed\n", id);
        return -1;
    }

    printf("[miner %d] +++ block #%d committed  nonce=%u  hash=%.16s\n",
           id, b.index, b.nonce, b.hash);

    /* -- push CONFIRMED notification to waiting clients ---- */
    struct timespec t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_now);

    pthread_mutex_lock(&g_state.tx_notif_lock);
    for (int ti = 0; ti < b.tx_count; ti++) {
        for (int ni = 0; ni < MAX_TX_NOTIFS; ni++) {
            TxNotif *n = &g_state.tx_notifs[ni];
            if (n->client_fd == -1) continue;
            if (strcmp(n->tx_id, b.txs[ti].tx_id) != 0) continue;

            double elapsed =
                (double)(t_now.tv_sec  - n->submit_time.tv_sec)
              + (double)(t_now.tv_nsec - n->submit_time.tv_nsec) / 1e9;

            char msg[300];
            int len = snprintf(msg, sizeof(msg),
                "NOTIFY tx_id=%s elapsed=%.2f block=#%d\n"
                "  amount=%.6f\n",
                b.txs[ti].tx_id, elapsed, b.index,
                b.txs[ti].amount);

            /* write is atomic for small msgs; SIGPIPE is SIG_IGN so
               writing to a closed fd just returns -1, nothing crashes */
            write(n->client_fd, msg, len);

            /* free the slot */
            n->client_fd = -1;
            n->tx_id[0]  = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&g_state.tx_notif_lock);

    return 0;
}

/* -- round-robin handoff after mining --------------------------- */
static void handoff(int my_id)
{
    pthread_mutex_lock(&g_state.rr_lock);

    if (mempool_size(&g_state.mempool) == 0) {
        g_state.active_miner = -1;
        pthread_mutex_unlock(&g_state.rr_lock);
        printf("[miner %d] mempool empty after mining -- all sleep\n", my_id);
        return;
    }

    int next = (my_id + 1) % g_state.miner_count;
    g_state.active_miner = next;
    pthread_mutex_unlock(&g_state.rr_lock);

    printf("[miner %d] handing off to miner %d\n", my_id, next);
    sem_post(&g_state.miners[next].sem);
}

/* ============================================================
   Miner thread entry point
   ============================================================ */
void *miner_thread(void *arg)
{
    MinerCtx *ctx = (MinerCtx *)arg;
    int id        = ctx->miner_id;
    int N         = g_state.block_threshold;

    printf("[miner %d] started  (difficulty=%d prefix=\"%s\")\n",
           id, g_state.difficulty, g_state.pow_prefix);

    while (1) {
        /* -- STEP 1: sleep until woken -------------------------
           Two wakeup sources:
           a) race_sem  -- mempool just became non-empty, all race
           b) miner_sem -- round-robin handoff from previous miner */

        int woken_by_race = 0;

        if (sem_trywait(&ctx->sem) != 0) {
            sem_wait(&g_state.race_sem);
            woken_by_race = 1;
        }

        /* -- STEP 2: if woken by race, compete for active slot -- */
        if (woken_by_race) {
            pthread_mutex_lock(&g_state.rr_lock);

            if (g_state.active_miner != -1) {
                pthread_mutex_unlock(&g_state.rr_lock);
                continue;
            }
            if (mempool_size(&g_state.mempool) == 0) {
                pthread_mutex_unlock(&g_state.rr_lock);
                continue;
            }

            g_state.active_miner = id;
            pthread_mutex_unlock(&g_state.rr_lock);
        }

        printf("[miner %d] active -- building block\n", id);

        /* -- STEP 3: pop initial batch from mempool ------------- */
        Transaction txs[MAX_TX_PER_BLOCK];
        int count = mempool_pop_batch(&g_state.mempool, txs, N);

        if (count == 0) {
            pthread_mutex_lock(&g_state.rr_lock);
            if (g_state.active_miner == id)
                g_state.active_miner = -1;
            pthread_mutex_unlock(&g_state.rr_lock);
            continue;
        }

        /* -- STEP 4: waiting phase (absorb more txs up to N) ----
           If we already have N txs, skip straight to mining.
           Otherwise wait up to MINER_WAIT_SECS for more.        */
        if (count < N) {
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += MINER_WAIT_SECS;

            pthread_mutex_lock(&g_state.mempool.lock);

            while (count < N) {
                int rc = pthread_cond_timedwait(&g_state.mempool.cond,
                                                &g_state.mempool.lock,
                                                &deadline);
                if (rc == ETIMEDOUT) {
                    printf("[miner %d] timer expired -- mining with %d tx(s)\n",
                           id, count);
                    break;
                }

                int space = N - count;
                while (space > 0 && g_state.mempool.size > 0) {
                    txs[count] = g_state.mempool.queue[g_state.mempool.head];
                    g_state.mempool.head =
                        (g_state.mempool.head + 1) % MEMPOOL_MAX;
                    g_state.mempool.size--;
                    count++;
                    space--;
                }

                if (count == N) {
                    printf("[miner %d] block full -- starting PoW immediately\n", id);
                    break;
                }
            }

            pthread_mutex_unlock(&g_state.mempool.lock);
        }

        /* -- STEP 5: Proof of Work + append --------------------- */
        do_mine(txs, count, id);

        /* -- STEP 6: handoff or sleep --------------------------- */
        handoff(id);
    }

    return NULL;
}
