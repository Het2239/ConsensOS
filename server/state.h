#ifndef STATE_H
#define STATE_H

#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <time.h>

/* -- tunables -------------------------------------------- */
#define MAX_TX_PER_BLOCK   5     /* max user txs per block (coinbase adds +1) */
#define MEMPOOL_MAX        256
#define LEDGER_LINE_MAX    4096
#define WALLET_LEN         65
#define HASH_LEN           65
#define MINER_WAIT_SECS    15
#define DEFAULT_DIFFICULTY 2
#define MAX_DIFFICULTY     6
#define MAX_MINER_SLOTS    16    /* max simultaneous mining users           */
#define BLOCK_REWARD       10.0  /* coins credited to miner per block       */

/* -- faucet tunables ------------------------------------- */
#define FAUCET_AMOUNT        100.0
#define FAUCET_COOLDOWN_SECS  60
#define FAUCET_MAX_USERS     256

/* -- Tx confirmation notification table ------------------- */
#define MAX_TX_NOTIFS        256

/* -- Transaction ----------------------------------------- */
typedef struct {
    char   tx_id[HASH_LEN];
    char   from_wallet[WALLET_LEN];
    char   to_wallet[WALLET_LEN];
    double amount;
    time_t timestamp;
} Transaction;

/* -- Block ----------------------------------------------- */
typedef struct {
    int         index;
    char        prev_hash[HASH_LEN];
    char        hash[HASH_LEN];
    char        merkle_root[HASH_LEN];   /* NEW: Merkle root of all txs   */
    time_t      timestamp;
    int         miner_id;
    uint32_t    nonce;
    int         tx_count;
    Transaction txs[MAX_TX_PER_BLOCK + 1]; /* +1 for coinbase               */
} Block;

/* -- User ------------------------------------------------ */
typedef struct {
    char username[64];
    char password_hash[HASH_LEN];
    char wallet_addr[WALLET_LEN];
    char role[16];
} User;

/* -- Mempool --------------------------------------------- */
typedef struct {
    Transaction     queue[MEMPOOL_MAX];
    int             head, tail, size;
    pthread_mutex_t lock;
    pthread_cond_t  cond;
} Mempool;

/* -- Per-miner context ----------------------------------- */
typedef struct {
    int          miner_id;
    sem_t        sem;              /* wakeup: race_sem or handoff         */
    char         wallet_addr[WALLET_LEN]; /* set when miner user logs in  */
    volatile int active;           /* 1 = a miner user owns this slot     */
    volatile int should_stop;      /* 1 = miner user disconnected         */
    pthread_t    tid;              /* thread handle for cleanup           */
} MinerCtx;

/* -- Faucet cooldown record ------------------------------ */
typedef struct {
    char   username[64];
    time_t last_claim;
} FaucetEntry;

/* -- Pending tx confirmation notification ---------------- */
typedef struct {
    char         tx_id[HASH_LEN];
    int          client_fd;
    struct timespec submit_time;
} TxNotif;

/* -- Server global state --------------------------------- */
typedef struct {
    Mempool         mempool;
    MinerCtx        miners[MAX_MINER_SLOTS]; /* fixed array, dynamic use   */
    int             active_miner;            /* id of miner doing PoW, -1  */
    pthread_mutex_t rr_lock;
    sem_t           race_sem;
    int             block_threshold;
    int             difficulty;
    char            pow_prefix[MAX_DIFFICULTY + 1];
    char            ledger_path[256];
    char            users_path[256];
    char            fifo_path[256];

    /* faucet rate-limiter */
    FaucetEntry     faucet_log[FAUCET_MAX_USERS];
    int             faucet_log_size;
    pthread_mutex_t faucet_lock;

    /* tx confirmation push notifications */
    TxNotif         tx_notifs[MAX_TX_NOTIFS];
    pthread_mutex_t tx_notif_lock;

    /* miner slot management */
    pthread_mutex_t miner_slot_lock;
} ServerState;

/* global -- defined in server.c */
extern ServerState g_state;

#endif /* STATE_H */
