#include "state.h"
#include "mempool.h"
#include "miner.h"
#include "ledger.h"
#include "handler.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>

ServerState g_state;
int         g_fifo_write_fd = -1;   /* held open to prevent manager EOF */

/* ============================================================
   Instance lock — prevents two servers from sharing data files
   Path: data/server.lock  (co-located with the data it guards)

   Mechanism:
     1. Open (or create) the lock file
     2. Attempt F_SETLK F_WRLCK — non-blocking exclusive lock
     3. On success: write our PID so operators know who owns it
     4. Keep fd open for process lifetime
        -> kernel releases lock automatically on exit OR crash
     5. On failure: read existing PID from file, print clear error
   ============================================================ */
#define INSTANCE_LOCK_PATH "data/server.lock"
static int g_lock_fd = -1;

static int acquire_instance_lock(void)
{
    /* data/ may not exist yet at first run */
    mkdir("data", 0755);

    g_lock_fd = open(INSTANCE_LOCK_PATH, O_RDWR | O_CREAT, 0644);
    if (g_lock_fd < 0) {
        perror("[server] cannot open lock file");
        return -1;
    }

    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type   = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start  = 0;
    fl.l_len    = 0;   /* lock entire file */

    if (fcntl(g_lock_fd, F_SETLK, &fl) < 0) {
        /* lock is held by another process — read its PID */
        if (errno == EACCES || errno == EAGAIN) {
            char pid_buf[32] = {0};
            if (pread(g_lock_fd, pid_buf, sizeof(pid_buf) - 1, 0) > 0) {
                /* strip trailing newline for clean display */
                pid_buf[strcspn(pid_buf, "\n")] = '\0';
            }
            fprintf(stderr,
                    "\n[server] ERROR: another instance is already running!\n"
                    "         Lock file : %s\n"
                    "         Owner PID : %s\n"
                    "\n"
                    "         Options:\n"
                    "           • Wait for that server to exit\n"
                    "           • Kill it:  kill %s\n"
                    "           • Force:    kill -9 %s  (unsafe — data may corrupt)\n"
                    "\n",
                    INSTANCE_LOCK_PATH,
                    pid_buf[0] ? pid_buf : "unknown",
                    pid_buf[0] ? pid_buf : "<pid>",
                    pid_buf[0] ? pid_buf : "<pid>");
        } else {
            perror("[server] fcntl F_SETLK");
        }
        close(g_lock_fd);
        g_lock_fd = -1;
        return -1;
    }

    /* we own the lock — stamp our PID into the file */
    ftruncate(g_lock_fd, 0);
    char pid_buf[32];
    int  len = snprintf(pid_buf, sizeof(pid_buf), "%d\n", (int)getpid());
    write(g_lock_fd, pid_buf, len);
    /* intentionally NOT closing g_lock_fd — lock lives as long as process does */

    printf("[server] instance lock acquired  PID=%d  lock=%s\n",
           (int)getpid(), INSTANCE_LOCK_PATH);
    return 0;
}

static void setup_signals(void) { signal(SIGPIPE, SIG_IGN); }

static void state_init(int miner_count, int block_threshold, int difficulty)
{
    memset(&g_state, 0, sizeof(g_state));
    g_state.miner_count     = miner_count;
    g_state.block_threshold = block_threshold;
    g_state.active_miner    = -1;
    g_state.difficulty      = difficulty;
    /* build prefix string e.g. difficulty=2 -> "00" */
    for (int i = 0; i < difficulty; i++)
        g_state.pow_prefix[i] = '0';
    g_state.pow_prefix[difficulty] = '\0';
    snprintf(g_state.ledger_path, sizeof(g_state.ledger_path), "data/ledger.dat");
    snprintf(g_state.users_path,  sizeof(g_state.users_path),  "data/users.dat");
    snprintf(g_state.fifo_path,   sizeof(g_state.fifo_path),   "/tmp/bc_tx_pipe");
    mempool_init(&g_state.mempool);
    pthread_mutex_init(&g_state.rr_lock, NULL);
    sem_init(&g_state.race_sem, 0, 0);
    g_state.miners = calloc(miner_count, sizeof(MinerCtx));
    for (int i = 0; i < miner_count; i++) {
        g_state.miners[i].miner_id     = i;
        g_state.miners[i].total_miners = miner_count;
        sem_init(&g_state.miners[i].sem, 0, 0);
    }
    /* faucet */
    memset(g_state.faucet_log, 0, sizeof(g_state.faucet_log));
    g_state.faucet_log_size = 0;
    pthread_mutex_init(&g_state.faucet_lock, NULL);

    /* tx confirmation notifications */
    for (int i = 0; i < MAX_TX_NOTIFS; i++)
        g_state.tx_notifs[i].client_fd = -1;
    pthread_mutex_init(&g_state.tx_notif_lock, NULL);
}

/*
 * FIFO startup sequence:
 *  1. mkfifo
 *  2. open read-end O_RDONLY|O_NONBLOCK  (doesn't need a writer)
 *  3. open write-end O_WRONLY            (reader already open so no block)
 *  4. drop O_NONBLOCK flag on read fd   (future reads will block properly)
 *  5. pass read-fd to manager thread; keep write-fd open forever
 */
static int  g_fifo_read_fd = -1;

static int setup_fifo(void)
{
    const char *path = g_state.fifo_path;
    unlink(path);
    if (mkfifo(path, 0666) < 0) { perror("mkfifo"); return -1; }

    /* step 2 — open read end without blocking */
    g_fifo_read_fd = open(path, O_RDONLY | O_NONBLOCK);
    if (g_fifo_read_fd < 0) { perror("open fifo read"); return -1; }

    /* step 3 — now a reader exists so write-end open won't block */
    g_fifo_write_fd = open(path, O_WRONLY);
    if (g_fifo_write_fd < 0) { perror("open fifo write"); return -1; }

    /* step 4 — switch read-end to blocking mode for the manager */
    int flags = fcntl(g_fifo_read_fd, F_GETFL);
    fcntl(g_fifo_read_fd, F_SETFL, flags & ~O_NONBLOCK);

    printf("[server] FIFO ready at %s  (rfd=%d wfd=%d)\n",
           path, g_fifo_read_fd, g_fifo_write_fd);
    return 0;
}

static void start_mempool_manager(void)
{
    /* pass the pre-opened read fd via a global — manager uses it directly */
    pthread_t tid;
    pthread_create(&tid, NULL, mempool_manager_thread,
                   (void *)(intptr_t)g_fifo_read_fd);
    pthread_detach(tid);
    printf("[server] mempool manager started\n");
}

static void start_miners(void)
{
    for (int i = 0; i < g_state.miner_count; i++) {
        pthread_t tid;
        pthread_create(&tid, NULL, miner_thread, &g_state.miners[i]);
        pthread_detach(tid);
        printf("[server] miner %d started\n", i);
    }
}

static void accept_loop(int server_fd)
{
    struct sockaddr_in ca; socklen_t ca_len = sizeof(ca);
    printf("[server] waiting for clients...\n");
    while (1) {
        int cfd = accept(server_fd, (struct sockaddr *)&ca, &ca_len);
        if (cfd < 0) { perror("accept"); continue; }
        printf("[server] client %s:%d\n",
               inet_ntoa(ca.sin_addr), ntohs(ca.sin_port));
        HandlerArg *ha = malloc(sizeof(HandlerArg));
        if (!ha) {
            fprintf(stderr, "[server] OOM — rejecting client\n");
            close(cfd);
            continue;
        }
        ha->client_fd  = cfd;
        pthread_t tid;
        if (pthread_create(&tid, NULL, handler_thread, ha) != 0) {
            perror("[server] pthread_create");
            close(cfd);
            free(ha);
            continue;
        }
        pthread_detach(tid);
    }
}

int main(int argc, char *argv[])
{
    if (argc < 4 || argc > 5) {
        fprintf(stderr,
                "Usage: %s <port> <miners> <block_size> [difficulty]\n"
                "  difficulty: number of leading zero hex-chars required (default=%d, max=%d)\n",
                argv[0], DEFAULT_DIFFICULTY, MAX_DIFFICULTY);
        return 1;
    }
    int port            = atoi(argv[1]);
    int miner_count     = atoi(argv[2]);
    int block_threshold = atoi(argv[3]);
    int difficulty      = (argc == 5) ? atoi(argv[4]) : DEFAULT_DIFFICULTY;

    if (port <= 0 || miner_count <= 0 ||
        block_threshold <= 0 || block_threshold > MAX_TX_PER_BLOCK) {
        fprintf(stderr, "Invalid args. block_size must be 1-%d\n",
                MAX_TX_PER_BLOCK);
        return 1;
    }
    if (difficulty < 1 || difficulty > MAX_DIFFICULTY) {
        fprintf(stderr, "difficulty must be 1-%d\n", MAX_DIFFICULTY);
        return 1;
    }

    /* -- Singleton instance lock: must succeed before touching data files -- */
    if (acquire_instance_lock() < 0)
        return 1;

    setup_signals();
    state_init(miner_count, block_threshold, difficulty);

    if (ledger_init(g_state.ledger_path) < 0) {
        fprintf(stderr, "[server] failed to init ledger\n"); return 1;
    }
    printf("[server] ledger ready\n");

    if (setup_fifo() < 0) return 1;

    start_mempool_manager();
    usleep(50000);
    start_miners();

    int sfd = socket(AF_INET, SOCK_STREAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }
    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(port);
    if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); return 1;
    }
    if (listen(sfd, 16) < 0) { perror("listen"); return 1; }
    printf("[server] listening on port %d  miners=%d  block_size=%d  difficulty=%d (prefix=\"%s\")\n",
           port, miner_count, block_threshold,
           difficulty, g_state.pow_prefix);

    accept_loop(sfd);
    close(sfd);
    free(g_state.miners);
    return 0;
}
