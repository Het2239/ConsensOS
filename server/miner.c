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
                       b->merkle_root,
                       b->tx_count, b->txs, candidate);

        if (strncmp(candidate, prefix, difficulty) == 0) {
            strncpy(b->hash, candidate, HASH_LEN - 1);
            printf("[miner %d] found nonce=%-8u  hash=%.16s...  block=#%d\n",
                   b->miner_id, b->nonce, b->hash, b->index);
            return 0;
        }

        if (b->nonce > 0 && b->nonce % 50000 == 0)
            printf("[miner %d] searching... nonce=%u\n", b->miner_id, b->nonce);

        b->nonce++;

        if (b->nonce == 0) {
            b->timestamp = time(NULL);
            printf("[miner %d] nonce wrapped — refreshing timestamp\n", b->miner_id);
        }
    }
}

/* -- build and mine one block ----------------------------------- */
static int do_mine(Transaction *user_txs, int user_count, MinerCtx *ctx)
{
    int id = ctx->miner_id;
    Block b;
    memset(&b, 0, sizeof(b));

    /* get chain tip */
    int  last_index = -1;
    char last_hash[HASH_LEN] = {0};
    if (ledger_get_last(g_state.ledger_path, &last_index, last_hash) < 0) {
        fprintf(stderr, "[miner %d] ERROR: cannot read ledger tip\n", id);
        return -1;
    }

    b.index     = last_index + 1;
    b.miner_id  = id;
    b.timestamp = time(NULL);
    strncpy(b.prev_hash, last_hash, HASH_LEN - 1);

    /* -- Step 1: prepend coinbase transaction ----------------
       Coinbase is always txs[0]: from=coinbase, to=miner wallet */
    int total = 0;
    if (ctx->wallet_addr[0]) {
        Transaction coinbase;
        memset(&coinbase, 0, sizeof(coinbase));
        coinbase.timestamp = b.timestamp;
        coinbase.amount    = BLOCK_REWARD;
        strncpy(coinbase.from_wallet, "coinbase",       WALLET_LEN - 1);
        strncpy(coinbase.to_wallet,   ctx->wallet_addr, WALLET_LEN - 1);
        hash_tx_id("coinbase", ctx->wallet_addr, BLOCK_REWARD,
                   coinbase.timestamp, coinbase.tx_id);
        b.txs[total++] = coinbase;
        printf("[miner %d] coinbase tx → wallet %.16s  reward=%.4f\n",
               id, ctx->wallet_addr, BLOCK_REWARD);
    }

    /* -- Step 2: append user transactions ------------------- */
    for (int i = 0; i < user_count && total <= MAX_TX_PER_BLOCK; i++)
        b.txs[total++] = user_txs[i];
    b.tx_count = total;

    /* -- Step 3: compute Merkle root before PoW ------------- */
    compute_merkle_root(b.txs, b.tx_count, b.merkle_root);
    printf("[miner %d] merkle_root=%.16s...  tx_count=%d\n",
           id, b.merkle_root, b.tx_count);

    /* -- Step 4: Proof of Work ------------------------------ */
    if (pow_search(&b, g_state.difficulty, g_state.pow_prefix) < 0)
        return -1;

    /* -- Step 5: append to ledger (acquires WRLCK) ---------- */
    if (ledger_append_block(g_state.ledger_path, &b) < 0) {
        fprintf(stderr, "[miner %d] ERROR: ledger write failed\n", id);
        return -1;
    }

    printf("[miner %d] +++ block #%d committed  nonce=%u  hash=%.16s\n",
           id, b.index, b.nonce, b.hash);

    /* -- Step 6: push CONFIRMED notification to waiting clients */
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
                b.txs[ti].tx_id, elapsed, b.index, b.txs[ti].amount);

            write(n->client_fd, msg, len);
            n->client_fd = -1;
            n->tx_id[0]  = '\0';
            break;
        }
    }
    pthread_mutex_unlock(&g_state.tx_notif_lock);

    return 0;
}

/* ============================================================
   Miner thread entry point
   Each miner user gets their own thread.
   Competes for active_miner slot; pops txs, runs PoW, commits.
   Exits when ctx->should_stop is set (user disconnects).
   ============================================================ */
void *miner_thread(void *arg)
{
    MinerCtx *ctx = (MinerCtx *)arg;
    int id        = ctx->miner_id;
    int N         = g_state.block_threshold;

    printf("[miner %d] started  wallet=%.16s  (difficulty=%d prefix=\"%s\")\n",
           id, ctx->wallet_addr[0] ? ctx->wallet_addr : "none",
           g_state.difficulty, g_state.pow_prefix);

    while (!ctx->should_stop) {
        /* -- Wait for work: 1-second timed wait so we check should_stop */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;

        if (sem_timedwait(&g_state.race_sem, &ts) != 0) {
            /* ETIMEDOUT or EINTR — loop and check should_stop */
            continue;
        }

        /* Got a race_sem token — try to claim active_miner slot */
        pthread_mutex_lock(&g_state.rr_lock);

        if (g_state.active_miner != -1) {
            /* Lost the race — put the token back so another miner
               doesn't starve if mempool still has work */
            pthread_mutex_unlock(&g_state.rr_lock);
            continue;
        }
        if (mempool_size(&g_state.mempool) == 0) {
            pthread_mutex_unlock(&g_state.rr_lock);
            continue;
        }

        g_state.active_miner = id;
        pthread_mutex_unlock(&g_state.rr_lock);

        printf("[miner %d] active — building block\n", id);

        /* -- Pop initial batch (up to N user txs) */
        Transaction user_txs[MAX_TX_PER_BLOCK];
        int count = mempool_pop_batch(&g_state.mempool, user_txs, N);

        if (count == 0) {
            pthread_mutex_lock(&g_state.rr_lock);
            if (g_state.active_miner == id) g_state.active_miner = -1;
            pthread_mutex_unlock(&g_state.rr_lock);
            continue;
        }

        /* -- Wait phase: absorb more txs up to N (or timer) */
        if (count < N) {
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += MINER_WAIT_SECS;

            pthread_mutex_lock(&g_state.mempool.lock);
            while (count < N && !ctx->should_stop) {
                int rc = pthread_cond_timedwait(&g_state.mempool.cond,
                                                &g_state.mempool.lock,
                                                &deadline);
                if (rc == ETIMEDOUT) {
                    printf("[miner %d] timer expired — mining with %d tx(s)\n",
                           id, count);
                    break;
                }
                int space = N - count;
                while (space > 0 && g_state.mempool.size > 0) {
                    user_txs[count] = g_state.mempool.queue[g_state.mempool.head];
                    g_state.mempool.head = (g_state.mempool.head + 1) % MEMPOOL_MAX;
                    g_state.mempool.size--;
                    count++; space--;
                }
                if (count == N) {
                    printf("[miner %d] block full — starting PoW immediately\n", id);
                    break;
                }
            }
            pthread_mutex_unlock(&g_state.mempool.lock);
        }

        if (ctx->should_stop) {
            /* Return txs to mempool so another miner picks them up */
            pthread_mutex_lock(&g_state.mempool.lock);
            for (int i = count - 1; i >= 0; i--) {
                g_state.mempool.head = (g_state.mempool.head - 1 + MEMPOOL_MAX) % MEMPOOL_MAX;
                g_state.mempool.queue[g_state.mempool.head] = user_txs[i];
                g_state.mempool.size++;
            }
            pthread_mutex_unlock(&g_state.mempool.lock);
            break;
        }

        /* -- PoW + commit */
        do_mine(user_txs, count, ctx);

        /* -- Release active slot; re-post race_sem if work remains */
        pthread_mutex_lock(&g_state.rr_lock);
        g_state.active_miner = -1;
        if (mempool_size(&g_state.mempool) > 0)
            sem_post(&g_state.race_sem);
        pthread_mutex_unlock(&g_state.rr_lock);
    }

    /* Cleanup: mark slot free */
    pthread_mutex_lock(&g_state.miner_slot_lock);
    ctx->active      = 0;
    ctx->should_stop = 0;
    ctx->wallet_addr[0] = '\0';
    pthread_mutex_unlock(&g_state.miner_slot_lock);

    printf("[miner %d] thread exiting\n", id);
    return NULL;
}
