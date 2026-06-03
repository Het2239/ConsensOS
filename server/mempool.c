#include "mempool.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

void mempool_init(Mempool *mp)
{
    memset(mp, 0, sizeof(*mp));
    pthread_mutex_init(&mp->lock, NULL);
    pthread_cond_init(&mp->cond, NULL);
}

int mempool_push(Mempool *mp, const Transaction *tx)
{
    pthread_mutex_lock(&mp->lock);
    if (mp->size >= MEMPOOL_MAX) {
        pthread_mutex_unlock(&mp->lock);
        return -1;
    }
    mp->queue[mp->tail] = *tx;
    mp->tail = (mp->tail + 1) % MEMPOOL_MAX;
    mp->size++;
    pthread_cond_signal(&mp->cond);
    pthread_mutex_unlock(&mp->lock);

    /* Wake ALL active miner threads so they genuinely race.
       Count active miners under miner_slot_lock, then post that many times. */
    pthread_mutex_lock(&g_state.miner_slot_lock);
    int n_active = 0;
    for (int i = 0; i < MAX_MINER_SLOTS; i++)
        if (g_state.miners[i].active)
            n_active++;
    pthread_mutex_unlock(&g_state.miner_slot_lock);

    /* Always post at least once so a future miner can pick up work */
    if (n_active == 0) n_active = 1;
    for (int i = 0; i < n_active; i++)
        sem_post(&g_state.race_sem);

    return 0;
}

int mempool_pop_batch(Mempool *mp, Transaction *out_txs, int max_count)
{
    pthread_mutex_lock(&mp->lock);
    int count = mp->size < max_count ? mp->size : max_count;
    for (int i = 0; i < count; i++) {
        out_txs[i] = mp->queue[mp->head];
        mp->head    = (mp->head + 1) % MEMPOOL_MAX;
        mp->size--;
    }
    pthread_mutex_unlock(&mp->lock);
    return count;
}

int mempool_size(Mempool *mp)
{
    pthread_mutex_lock(&mp->lock);
    int sz = mp->size;
    pthread_mutex_unlock(&mp->lock);
    return sz;
}

/*
 * Mempool manager thread.
 * server.c opens and holds the FIFO write-end fd before
 * spawning this thread, so our O_RDONLY open returns immediately.
 * EOF is prevented because server.c never closes its write-end.
 */
void *mempool_manager_thread(void *arg)
{
    (void)arg;
    const char *fifo_path = g_state.fifo_path;

    printf("[mempool] manager started\n");

    int fd = open(fifo_path, O_RDONLY);
    if (fd < 0) { perror("[mempool] open FIFO"); return NULL; }

    Transaction tx;
    while (1) {
        ssize_t n = read(fd, &tx, sizeof(Transaction));
        if (n == (ssize_t)sizeof(Transaction)) {
            printf("[mempool] received tx %.16s  amount=%.4f\n",
                   tx.tx_id, tx.amount);
            if (mempool_push(&g_state.mempool, &tx) < 0)
                printf("[mempool] WARNING: mempool full, tx dropped\n");
        } else if (n == 0) {
            usleep(100000);   /* EOF — brief sleep, retry */
        }
    }
    close(fd);
    return NULL;
}
