# Blockchain Simulator — Implementation Document
### EGC 301P / Operating Systems Lab Mini Project

---

## 1. Project Overview

A multi-client blockchain simulator built in C that demonstrates core OS concepts through a realistic blockchain-inspired architecture. The server maintains a public append-only ledger, a mempool of pending transactions, and a pool of competing/cooperating miner threads. Clients connect over TCP sockets to register wallets, submit transactions, view balances, and verify transactions by ID.

---

## 2. System Architecture

```
┌─────────────────────────────────────────────────────────────┐
│                        CLIENT LAYER                         │
│   [Guest]        [User A]      [User B]     [Miner Client]  │
│  view/verify   wallet+tx     wallet+tx     mempool stats     │
└────────┬───────────┬──────────────┬──────────────┬──────────┘
         │           │              │              │
         └───────────┴──────────────┴──────────────┘
                     TCP sockets (one per client)
                              │
┌─────────────────────────────▼───────────────────────────────┐
│                       SERVER PROCESS                        │
│                                                             │
│  ┌─────────────────────────────────────────────────────┐   │
│  │               Auth Module                           │   │
│  │    login · role assign · reads users.dat            │   │
│  └────────────────────┬────────────────────────────────┘   │
│                        │                                    │
│  ┌─────────────────────▼────────────────────────────────┐  │
│  │           Client Handler Threads                     │  │
│  │     one pthread per connection · role-gated ops      │  │
│  └──────────┬──────────────────────────┬───────────────┘  │
│             │ submit tx                │ view / verify      │
│             ▼                          ▼                    │
│  ┌──────────────────┐     ┌────────────────────────────┐   │
│  │  Named Pipe      │     │   fcntl RDLCK on           │   │
│  │  (FIFO/tx_pipe)  │     │   ledger.dat (brief hold)  │   │
│  └────────┬─────────┘     └────────────────────────────┘   │
│           │                                                  │
│  ┌────────▼─────────────────────────────────────────────┐  │
│  │              Mempool Manager Thread                  │  │
│  │   reads FIFO · mutex-protected queue                 │  │
│  │   signals miners via sem_post                        │  │
│  └────────┬─────────────────────────────────────────────┘  │
│           │                                                  │
│  ┌────────▼──────────────────────────────────────────────┐ │
│  │              Miner Thread Pool                        │ │
│  │   [Miner 1]    [Miner 2]    ...    [Miner N]          │ │
│  │   hybrid trigger · round-robin handoff · race on     │ │
│  │   empty mempool · fcntl WRLCK on ledger.dat          │ │
│  └────────────────────────┬──────────────────────────────┘ │
│                            │                                 │
│  ┌─────────────────────────▼────────────────────────────┐  │
│  │               ledger.dat                             │  │
│  │       append-only · public · all blocks              │  │
│  └──────────────────────────────────────────────────────┘  │
└─────────────────────────────────────────────────────────────┘

Persistent files:  ledger.dat   users.dat
```

---

## 3. Role System

Roles control **actions**, not visibility. The ledger is always fully public — every role can read every block and verify any transaction.

| Role   | Wallet | Submit Tx | View Balance | View Chain | Verify Tx | View Mempool Stats |
|--------|--------|-----------|--------------|------------|-----------|--------------------|
| guest  | no     | no        | no           | yes        | yes       | no                 |
| user   | yes    | yes       | yes          | yes        | yes       | no                 |
| miner  | yes    | yes       | yes          | yes        | yes       | yes                |

---

## 4. Data Structures

### 4.1 Transaction
```c
typedef struct {
    char   tx_id[65];        // SHA-like hash string (djb2 based)
    char   from_wallet[65];  // sender wallet address
    char   to_wallet[65];    // receiver wallet address
    double amount;           // transfer amount
    time_t timestamp;        // unix timestamp of submission
    int    confirmed;        // 0 = pending, 1 = confirmed in ledger
} Transaction;
```

### 4.2 Block
```c
#define MAX_TX_PER_BLOCK 5   // N — configurable at startup

typedef struct {
    int         index;                       // block number, starts at 0 (genesis)
    char        prev_hash[65];               // hash of previous block
    char        hash[65];                    // hash of this block
    time_t      timestamp;                   // time block was mined
    int         miner_id;                    // which miner thread wrote this
    Transaction txs[MAX_TX_PER_BLOCK];       // transactions in this block
    int         tx_count;                    // actual number of txs (≤ N)
} Block;
```

### 4.3 Mempool
```c
#define MEMPOOL_MAX 256

typedef struct {
    Transaction     queue[MEMPOOL_MAX];
    int             head, tail, size;
    pthread_mutex_t lock;
    pthread_cond_t  cond;         // active miner waits on this (timed)
} Mempool;
```

### 4.4 User / Wallet
```c
typedef struct {
    char   username[64];
    char   password_hash[65];    // djb2 hash of password
    char   wallet_addr[65];      // generated on registration
    char   role[16];             // "guest", "user", "miner"
    double balance;              // recomputed from ledger on query
} User;
```

### 4.5 Miner Thread Context
```c
typedef struct {
    int      miner_id;           // 0-indexed
    int      total_miners;       // M — total miner count
    sem_t    sem;                // per-miner semaphore for targeted wakeup
} MinerCtx;
```

### 4.6 Server Global State
```c
typedef struct {
    Mempool     mempool;
    MinerCtx   *miners;          // array of size M
    int         active_miner;    // current round-robin index
    pthread_mutex_t rr_lock;     // protects active_miner
    sem_t       race_sem;        // broadcast when pool was empty, tx arrives
    int         miner_count;     // M — set at startup
    int         block_threshold; // N — set at startup
} ServerState;
```

---

## 5. File Formats

### 5.1 ledger.dat
One block per line, pipe-delimited fields. Append-only, never modified after writing.

```
<index>|<prev_hash>|<hash>|<timestamp>|<miner_id>|<tx_count>|<tx1_id>,<from>,<to>,<amount>,<ts>|<tx2_id>,...
```

Example:
```
0|0000000000000000|a3f9c1d2...|1714000000|0|1|genesis,,,,0
1|a3f9c1d2...|b7e2a4f1...|1714000120|1|3|tx001,walletA,walletB,50.0,1714000100|tx002,...|tx003,...
```

### 5.2 users.dat
One user per line, pipe-delimited.

```
<username>|<password_hash>|<wallet_addr>|<role>
```

Example:
```
alice|3a4b5c6d...|wallet_alice_9f2e...|user
bob|7f8e9d0c...|wallet_bob_1a2b...|miner
guest1|0000000000|none|guest
```

---

## 6. OS Concepts — Implementation Map

### 6.1 Role-Based Authorization
- On login, server reads `users.dat` and loads the user's role
- Each client handler checks the role before executing any operation
- Unauthorized operations return an error message and are logged
- File: `auth.c` — functions: `auth_login()`, `auth_check_permission()`

### 6.2 File Locking (fcntl)
Two lock patterns used:

**Write lock** — miner appending a new block:
```c
struct flock wlock = { .l_type = F_WRLCK, .l_whence = SEEK_END,
                       .l_start = 0, .l_len = 0 };
fcntl(ledger_fd, F_SETLKW, &wlock);   // blocks until acquired
// ... append block ...
wlock.l_type = F_UNLCK;
fcntl(ledger_fd, F_SETLK, &wlock);
```

**Read lock** — client reading ledger for verify/view:
```c
struct flock rlock = { .l_type = F_RDLCK, .l_whence = SEEK_SET,
                       .l_start = 0, .l_len = 0 };
fcntl(ledger_fd, F_SETLKW, &rlock);   // blocks if miner holds WRLCK
// ... scan ledger ...
rlock.l_type = F_UNLCK;
fcntl(ledger_fd, F_SETLK, &rlock);
```

Read lock is held only for the duration of the scan — typically milliseconds. Multiple readers can hold RDLCK simultaneously. A WRLCK blocks all readers and other writers until released.

### 6.3 Concurrency Control
- One `pthread` per connected client (handler threads)
- One mempool manager thread
- M miner threads (configured at startup)
- `pthread_mutex_t mempool.lock` protects all mempool queue operations
- `pthread_mutex_t rr_lock` protects the `active_miner` index
- Miners pop their batch under the mempool mutex then release it — mining itself is fully parallel

### 6.4 Data Consistency
- Ledger is append-only — blocks are never modified after writing
- Wallet balances are always recomputed by scanning the full ledger (no cached mutable state) — prevents dirty reads and lost updates
- Double-spend check: active miner verifies sender balance from ledger under RDLCK before mining — if balance insufficient, transaction is rejected and returned to mempool manager as failed
- Transaction IDs are unique (timestamp + wallet + amount hashed via djb2) — prevents duplicate submission

### 6.5 Socket Programming
- Server opens a TCP socket, binds to a port (default 8888), listens
- On `accept()`, spawns a new `pthread` for the client
- Client (`client.c`) connects to server IP:port, presents a CLI menu
- Text-based protocol over the socket:

```
Client → Server:   REGISTER <username> <password> <role>
                   LOGIN <username> <password>
                   SUBMIT <to_wallet> <amount>
                   BALANCE
                   VIEW_CHAIN
                   VERIFY <tx_id>
                   MEMPOOL_STATS          (miner role only)
                   QUIT

Server → Client:   OK <data>
                   ERR <reason>
```

### 6.6 Inter-Process Communication (Named Pipe / FIFO)
- Server creates a named pipe `/tmp/tx_pipe` on startup
- Each client handler thread opens the FIFO for writing and writes a serialized `Transaction` struct when a user submits a tx
- Mempool manager thread opens the FIFO for reading in a loop, deserializes incoming transactions, and pushes them into the mempool queue under the mutex
- FIFO provides clean separation between the "receive" layer (handler threads) and the "process" layer (mempool manager)

---

## 7. Miner Lifecycle — Hybrid Trigger + Round-Robin

### 7.1 States
```
SLEEPING  →  RACING  →  ACTIVE  →  WAITING  →  MINING  →  SLEEPING
                                      ↑ (absorb new txs)
```

### 7.2 Full Flow

**Step 1 — Sleep**
All miners block on their individual `sem_t miner_sem[i]`. When the mempool was empty and a new tx arrives, the mempool manager does `sem_post(&race_sem)` — all miners wake and race.

**Step 2 — Race (only when recovering from empty mempool)**
All miners try `pthread_mutex_lock(&rr_lock)`. First to acquire sets itself as `active_miner`, unlocks, proceeds. All others fail the check (`active_miner != my_id`), unlock, and return to `sem_wait`.

**Step 3 — Active miner: pop batch**
Active miner locks `mempool.lock`, pops up to N transactions (whatever is available, up to N), unlocks. Starts a 15-second countdown using `pthread_cond_timedwait`.

**Step 4 — Waiting phase**
Active miner waits on `mempool.cond` with a 15s timeout. Each time the mempool manager pushes a new tx, it calls `pthread_cond_signal(&mempool.cond)`. Active miner wakes, absorbs the tx into its block (up to N). If block hits N → proceed to mining immediately. If 15s elapses → proceed to mining with whatever txs are in the block.

**Step 5 — Mine**
Assemble the `Block` struct. Compute hash (djb2 over serialized block content). Acquire `fcntl F_WRLCK` on `ledger.dat`. Check that the last block index in the ledger equals `expected_index` (i.e. no other miner snuck in — though with round-robin this is mostly a safety check). Append block. Release lock.

**Step 6 — Post-mining check**
Lock `rr_lock`. Check mempool size.

- If mempool **non-empty**: increment `active_miner = (active_miner + 1) % M`. Do `sem_post(&miners[active_miner].sem)` to wake the next miner directly. No race.
- If mempool **empty**: set `active_miner = -1`. All miners go back to `sem_wait(&race_sem)` — next tx arrival triggers a new race.

### 7.3 Synchronization Primitives Summary

| Primitive | Variable | Purpose |
|---|---|---|
| `pthread_mutex_t` | `mempool.lock` | Protect mempool queue push/pop |
| `pthread_cond_t` | `mempool.cond` | Active miner's timed wait for txs |
| `sem_t` | `race_sem` | Broadcast wakeup when pool was empty |
| `sem_t[]` | `miner_sem[M]` | Targeted wakeup for round-robin handoff |
| `pthread_mutex_t` | `rr_lock` | Protect `active_miner` index |
| `fcntl F_WRLCK` | `ledger.dat` | Miner appending a block |
| `fcntl F_RDLCK` | `ledger.dat` | Client reading ledger |

---

## 8. Directory Structure

```
blockchain_sim/
├── server/
│   ├── server.c          # main(), socket setup, accept loop, thread spawning
│   ├── auth.c / auth.h   # login, role check, users.dat r/w
│   ├── mempool.c / .h    # mempool queue, FIFO reader thread
│   ├── miner.c / .h      # miner thread function, hybrid logic, round-robin
│   ├── ledger.c / .h     # ledger read/write with fcntl locking
│   ├── handler.c / .h    # client handler thread, protocol parsing
│   ├── hash.c / .h       # djb2 hash, wallet address generation, tx ID gen
│   └── state.h           # ServerState global struct definition
├── client/
│   └── client.c          # TCP connect, CLI menu, send/receive protocol
├── data/
│   ├── ledger.dat         # created on first run (genesis block written)
│   └── users.dat          # created on first run (empty)
├── Makefile
└── README.md
```

---

## 9. Implementation Steps

### Phase 1 — Foundations
1. Define all structs in `state.h` — `Transaction`, `Block`, `User`, `Mempool`, `MinerCtx`, `ServerState`
2. Implement `hash.c` — djb2 hash over a string, wallet address generator (hash of username + timestamp), tx ID generator (hash of from+to+amount+timestamp)
3. Implement `ledger.c` — `ledger_append_block()` with WRLCK, `ledger_read_all()` with RDLCK, `ledger_find_tx()` with RDLCK, `ledger_compute_balance()` by scanning all blocks, `ledger_write_genesis()` on first run
4. Implement `auth.c` — `auth_load_user()` reads `users.dat`, `auth_save_user()` writes under file lock, `auth_login()` returns role, `auth_register()` checks for duplicates

### Phase 2 — IPC and Mempool
5. Create named pipe `/tmp/tx_pipe` in `server.c` on startup using `mkfifo()`
6. Implement `mempool.c` — `mempool_init()`, `mempool_push()` (locks mutex, pushes, signals cond), `mempool_pop_batch()` (locks mutex, pops up to N, unlocks), `mempool_size()`
7. Implement mempool manager thread — opens FIFO for reading, loops reading serialized transactions, calls `mempool_push()`, calls `sem_post(&race_sem)` if mempool was empty before the push

### Phase 3 — Miner Threads
8. Implement `miner.c` — the full hybrid lifecycle as described in Section 7
9. Initialize M miner threads in `server.c` based on command-line argument: `./server <port> <miners> <block_size>`
10. Test miner behavior in isolation: submit txs manually via a test script and verify blocks appear in `ledger.dat`

### Phase 4 — Socket and Handler
11. Implement TCP socket server in `server.c` — `socket()`, `bind()`, `listen()`, `accept()` loop, `pthread_create()` per client
12. Implement `handler.c` — parse incoming text commands, check role permissions, call appropriate ledger/mempool/auth functions, write response back to client socket
13. Implement `client.c` — connect to server, display CLI menu, read user input, send command, print response

### Phase 5 — Integration and Testing
14. End-to-end test: register two users, submit 3+ transactions, observe miner picking them up, verify block appears in ledger, verify balance updates correctly
15. Test locking: open two clients simultaneously — one submitting txs, one reading chain — observe no corruption
16. Test round-robin: with 3 miners and 15 transactions, verify miner IDs in ledger alternate 0→1→2→0→...
17. Test hybrid timer: submit 2 txs (below N=5), wait 15 seconds, verify block is mined with 2 txs
18. Test role enforcement: attempt to submit tx as guest, verify ERR response

---

## 10. Genesis Block

On first run, before accepting any clients, `server.c` checks if `ledger.dat` is empty. If so, writes the genesis block:

```c
Block genesis = {
    .index     = 0,
    .prev_hash = "0000000000000000000000000000000000000000",
    .miner_id  = -1,
    .tx_count  = 1,
    .timestamp = time(NULL)
};
strncpy(genesis.txs[0].tx_id,      "genesis", 64);
strncpy(genesis.txs[0].from_wallet, "system",  64);
strncpy(genesis.txs[0].to_wallet,   "system",  64);
genesis.txs[0].amount = 0;
// compute genesis.hash from the above, then append to ledger
```

---

## 11. Client CLI Menu

```
==============================
   Blockchain Simulator
==============================
1. Register
2. Login
------------------------------
[Logged in as: alice | user]
------------------------------
3. Submit transaction
4. View my balance
5. View blockchain
6. Verify transaction by ID
7. Logout
8. Exit
------------------------------
[miner role only]
9. View mempool stats
==============================
```

---

## 12. Compilation

```makefile
CC      = gcc
CFLAGS  = -Wall -Wextra -pthread
SERVER_SRC = server/server.c server/auth.c server/mempool.c \
             server/miner.c server/ledger.c server/handler.c server/hash.c
CLIENT_SRC = client/client.c

all: server client

server: $(SERVER_SRC)
	$(CC) $(CFLAGS) -o server/server $(SERVER_SRC)

client: $(CLIENT_SRC)
	$(CC) $(CFLAGS) -o client/client $(CLIENT_SRC)

clean:
	rm -f server/server client/client data/ledger.dat data/users.dat /tmp/tx_pipe
```

Run as:
```bash
./server/server 8888 3 5    # port=8888, miners=3, block_size=5
./client/client 127.0.0.1 8888
```
