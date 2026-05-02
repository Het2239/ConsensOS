#ifndef STATE_H
#define STATE_H

#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <time.h>

/* -- tunables -------------------------------------------- */
#define MAX_TX_PER_BLOCK   5
#define MEMPOOL_MAX        256
#define LEDGER_LINE_MAX    4096
#define WALLET_LEN         65
#define HASH_LEN           65
#define MINER_WAIT_SECS    15
#define DEFAULT_DIFFICULTY 2    /* leading zero hex-chars required  */
#define MAX_DIFFICULTY     6    /* caps nonce search to sane limits  */

/* -- faucet tunables ------------------------------------- */
#define FAUCET_AMOUNT        100.0
#define FAUCET_COOLDOWN_SECS  60
#define FAUCET_MAX_USERS     256

/* -- Tx confirmation notification table ------------------- */
#define MAX_TX_NOTIFS        256   /* max in-flight notifs  */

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
    time_t      timestamp;
    int         miner_id;
    uint32_t    nonce;          /* PoW: value that satisfies difficulty */
    int         tx_count;
    Transaction txs[MAX_TX_PER_BLOCK];
} Block;

/* -- User ------------------------------------------------ */
typedef struct {
    char username[64];
    char password_hash[HASH_LEN];
    char wallet_addr[WALLET_LEN];
    char role[16];              /* "guest" | "user" | "miner" */
} User;

/* -- Mempool --------------------------------------------- */
typedef struct {
    Transaction     queue[MEMPOOL_MAX];
    int             head, tail, size;
    pthread_mutex_t lock;
    pthread_cond_t  cond;       /* active miner waits here (timed) */
} Mempool;

/* -- Per-miner context ----------------------------------- */
typedef struct {
    int   miner_id;
    int   total_miners;
    sem_t sem;                  /* targeted wakeup for round-robin */
} MinerCtx;

/* -- Faucet cooldown record ------------------------------ */
typedef struct {
    char   username[64];
    time_t last_claim;
} FaucetEntry;

/* -- Pending tx confirmation notification ---------------- */
typedef struct {
    char         tx_id[HASH_LEN];  /* empty string = free slot */
    int          client_fd;        /* socket fd to push to     */
    struct timespec submit_time;   /* for elapsed calculation  */
} TxNotif;

/* -- Server global state --------------------------------- */
typedef struct {
    Mempool         mempool;
    MinerCtx       *miners;          /* array [miner_count]  */
    int             active_miner;    /* -1 = none active     */
    pthread_mutex_t rr_lock;         /* protects active_miner*/
    sem_t           race_sem;        /* empty->non-empty     */
    int             miner_count;     /* M -- set at startup  */
    int             block_threshold; /* N -- set at startup  */
    int             difficulty;      /* PoW leading zeros    */
    char            pow_prefix[MAX_DIFFICULTY + 1]; /* e.g. "00" */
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
} ServerState;

/* global -- defined in server.c, used everywhere */
extern ServerState g_state;

#endif /* STATE_H */
