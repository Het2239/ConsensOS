# Blockchain Transaction Simulator
## OS Mini-Project Report

**Course:** Operating Systems  
**Name:** Het Chavadia 
**Roll No.:** BT2024052
**Project Type:** Systems Programming — C, POSIX

---

## Table of Contents

1. [Problem Statement](#1-problem-statement)
2. [System Architecture](#2-system-architecture)
3. [OS Concepts Implemented](#3-os-concepts-implemented)
   - 3.1 Threads (pthreads)
   - 3.2 Synchronization — Mutex & Condition Variables
   - 3.3 Synchronization — Semaphores
   - 3.4 Inter-Process Communication — Named Pipe (FIFO)
   - 3.5 File Locking (fcntl)
   - 3.6 Singleton Instance Lock
   - 3.7 Socket Programming
   - 3.8 Non-Blocking I/O — select()
   - 3.9 Proof of Work (CPU Scheduling Analogy)
   - 3.10 Round-Robin Miner Scheduling
4. [Directory Structure](#4-directory-structure)
5. [How to Build and Run](#5-how-to-build-and-run)
6. [Feature Walkthrough with Screenshots](#6-feature-walkthrough-with-screenshots)
7. [Challenges Faced and Solutions](#7-challenges-faced-and-solutions)
8. [Conclusion](#8-conclusion)

---

## 1. Problem Statement

Modern blockchain networks are built on a rich set of operating-system primitives — concurrent processes, shared memory, synchronisation barriers, inter-process communication, and I/O multiplexing. The goal of this project is to **simulate a peer-to-peer blockchain network** entirely within a single machine using OS concepts taught in the course, so that each concept can be observed, measured, and demonstrated in isolation.

### Objectives

| # | Objective |
|---|-----------|
| 1 | Implement a multi-threaded TCP server that handles many simultaneous clients |
| 2 | Model miners as independent threads competing to commit blocks |
| 3 | Use a Named Pipe (FIFO) as the IPC channel between client-facing handlers and the mining back-end |
| 4 | Enforce data integrity on the ledger file using `fcntl` advisory locks |
| 5 | Prevent data corruption from multiple server instances using a process-level singleton lock |
| 6 | Implement Proof of Work (PoW) so miners perform genuine CPU work before committing a block |
| 7 | Push real-time transaction confirmations from the server to the originating client using `select()` |
| 8 | Implement a testnet faucet so users receive starter coins automatically — mirroring real test networks |

---

## 2. System Architecture

```
┌─────────────────────────────────────────────────────────────────┐
│                         SERVER PROCESS                          │
│                                                                 │
│  ┌──────────┐    ┌──────────┐    ┌──────────┐                  │
│  │ Handler  │    │ Handler  │    │ Handler  │  (one thread      │
│  │ Thread 0 │    │ Thread 1 │    │ Thread N │   per client)     │
│  └────┬─────┘    └────┬─────┘    └────┬─────┘                  │
│       │               │               │                         │
│       └───────────────┴───────────────┘                         │
│                        │ write(Transaction)                      │
│                        ▼                                         │
│              ┌─────────────────┐                                │
│              │  Named PIPE     │  /tmp/bc_tx_pipe               │
│              │  (FIFO / IPC)   │                                │
│              └────────┬────────┘                                │
│                        │ read(Transaction)                       │
│                        ▼                                         │
│              ┌─────────────────┐                                │
│              │ Mempool Manager │  (dedicated thread)            │
│              │    Thread       │  pushes to shared queue        │
│              └────────┬────────┘                                │
│                        │ sem_post(race_sem)                      │
│                        ▼                                         │
│    ┌──────────┐  ┌──────────┐  ┌──────────┐                    │
│    │ Miner 0  │  │ Miner 1  │  │ Miner M  │  (M threads)       │
│    │ Thread   │  │ Thread   │  │ Thread   │  race to mine       │
│    └────┬─────┘  └──────────┘  └──────────┘                    │
│          │ fcntl WRLCK                                           │
│          ▼                                                       │
│   ┌──────────────┐      ┌──────────────┐                        │
│   │  ledger.dat  │      │  users.dat   │                        │
│   │ (blockchain) │      │  (accounts)  │                        │
│   └──────────────┘      └──────────────┘                        │
│                                                                 │
│   ┌──────────────┐                                              │
│   │ server.lock  │  singleton instance guard (fcntl WRLCK)      │
│   └──────────────┘                                              │
└─────────────────────────────────────────────────────────────────┘
            ▲  TCP sockets (one per client)
            │
┌───────────┴──────────────────────────────────────────────────┐
│                      CLIENT PROCESS                           │
│  Interactive menu → REGISTER / LOGIN / SUBMIT / BALANCE ...   │
│  select() loop watches socket for NOTIFY push messages        │
└───────────────────────────────────────────────────────────────┘
```

---

## 3. OS Concepts Implemented

### 3.1 Threads (pthreads)

**File:** `server/server.c`, `server/handler.c`, `server/miner.c`, `server/mempool.c`

The server spawns a new POSIX thread for every component:

| Thread | Purpose | Created by |
|--------|---------|------------|
| Handler thread (×N clients) | Serve one TCP client, parse commands | `accept_loop()` in `server.c` |
| Mempool Manager thread (×1) | Read from FIFO, push to queue | `start_mempool_manager()` |
| Miner thread (×M) | Pop transactions, run PoW, write block | `start_miners()` |

```c
// server.c — spawning a handler thread per accepted client
pthread_t tid;
pthread_create(&tid, NULL, handler_thread, ha);
pthread_detach(tid);

// server.c — spawning miner threads
for (int i = 0; i < g_state.miner_count; i++) {
    pthread_create(&tid, NULL, miner_thread, &g_state.miners[i]);
    pthread_detach(tid);
}
```

All threads share the global `g_state` (ServerState) structure which holds the mempool, ledger path, miner contexts, and the notification table.

---

### 3.2 Synchronization — Mutex & Condition Variables

**File:** `server/mempool.c`, `server/miner.c`

The mempool queue is a **shared circular buffer** accessed by the mempool manager (writer) and miner threads (readers). A `pthread_mutex_t` protects every access; a `pthread_cond_t` lets waiting miners sleep without spinning.

```c
// mempool.c — push (writer side)
pthread_mutex_lock(&mp->lock);
mp->queue[mp->tail] = *tx;
mp->tail = (mp->tail + 1) % MEMPOOL_MAX;
mp->size++;
pthread_cond_signal(&mp->cond);    // wake one waiting miner
pthread_mutex_unlock(&mp->lock);

// miner.c — waiting for more transactions to fill a block
pthread_cond_timedwait(&g_state.mempool.cond,
                       &g_state.mempool.lock,
                       &deadline);  // wakes on signal OR timeout
```

The condition variable is used in the **block-filling wait phase**: a miner that has fewer than `block_threshold` transactions waits up to `MINER_WAIT_SECS` for more to arrive before mining with whatever it has.

Additional mutexes protect:
- `g_state.rr_lock` — round-robin active-miner slot
- `g_state.faucet_lock` — faucet rate-limit log
- `g_state.tx_notif_lock` — push-notification table

---

### 3.3 Synchronization — Semaphores

**File:** `server/server.c`, `server/miner.c`, `server/mempool.c`

Two types of semaphores drive the miner lifecycle:

| Semaphore | Type | Purpose |
|-----------|------|---------|
| `g_state.race_sem` | Unnamed (`sem_t`) | Posted when mempool becomes non-empty; all miners race to acquire `active_miner` slot |
| `g_state.miners[i].sem` | Per-miner unnamed sem | Posted during round-robin handoff so the next miner wakes without a race |

```c
// mempool.c — wake all miners (race start)
if (was_empty)
    sem_post(&g_state.race_sem);

// miner.c — each miner waits for its turn or the race
if (sem_trywait(&ctx->sem) != 0) {   // check personal sem first
    sem_wait(&g_state.race_sem);      // else join the race
    woken_by_race = 1;
}

// miner.c — round-robin handoff to next miner
sem_post(&g_state.miners[next].sem);
```

This design means the **first block is mined via a race** (closest to real PoW), and subsequent blocks on a non-empty queue are handed off in round-robin order (demonstrating OS scheduling fairness).

---

### 3.4 Inter-Process Communication — Named Pipe (FIFO)

**File:** `server/server.c`, `server/mempool.c`, `server/handler.c`

The handler threads and the mempool manager are logically separate subsystems. They communicate via a **Named Pipe** at `/tmp/bc_tx_pipe`. This is classic producer-consumer IPC:

```
Handler thread  →  write(fd, &tx, sizeof(Transaction))  →  FIFO
Mempool Manager →  read(fd, &tx, sizeof(Transaction))   ←  FIFO
```

The FIFO setup carefully avoids the classic open-block deadlock:

```c
// server.c — safe FIFO initialisation
// 1. Open read-end with O_NONBLOCK so it doesn't wait for a writer
g_fifo_read_fd = open(path, O_RDONLY | O_NONBLOCK);
// 2. Now open write-end (no block because reader exists)
g_fifo_write_fd = open(path, O_WRONLY);
// 3. Clear NONBLOCK so manager's future reads block naturally
int flags = fcntl(g_fifo_read_fd, F_GETFL);
fcntl(g_fifo_read_fd, F_SETFL, flags & ~O_NONBLOCK);
```

The write-end fd is held open for the entire server lifetime to prevent the manager from seeing spurious EOF when no handler is currently writing.

---

### 3.5 File Locking (fcntl)

**File:** `server/ledger.c`, `server/auth.c`

All persistent data lives in flat files. Concurrent miner threads and handler threads read/write these files. POSIX advisory locks via `fcntl(F_SETLKW)` enforce mutual exclusion at the file level:

```c
// ledger.c — shared read lock for balance queries / chain view
static void lock_file(int fd, short type) {
    struct flock fl = { .l_type = type, .l_whence = SEEK_SET,
                        .l_start = 0,  .l_len    = 0 };
    fcntl(fd, F_SETLKW, &fl);   // blocks until lock granted
}

// ledger_append_block() — exclusive write lock while committing
lock_file(fd, F_WRLCK);   // no other writer or reader allowed
// ... append block ...
unlock_file(fd);
```

`auth.c` applies the same pattern to `users.dat` — `F_RDLCK` for login lookups, `F_WRLCK` for registration.

This demonstrates the classic **readers-writers problem** solution: multiple concurrent balance/chain queries (readers) proceed in parallel, while a miner writing a block (writer) gets exclusive access.

---

### 3.6 Singleton Instance Lock

**File:** `server/server.c` — `acquire_instance_lock()`

A running server process holds a `data/server.lock` file open with `fcntl F_WRLCK`. Any second server instance that tries to start attempts the same `F_SETLK` (non-blocking) and **immediately fails** with `EACCES`/`EAGAIN`, printing the owner PID:

```c
if (fcntl(g_lock_fd, F_SETLK, &fl) < 0) {
    // read PID from lock file, print clear error
    fprintf(stderr, "[server] ERROR: another instance is already running!\n"
                    "         Owner PID : %s\n", pid_buf);
    return -1;
}
// success — stamp own PID into the file
write(g_lock_fd, pid_buf, len);
// fd stays open for process lifetime → lock auto-released on exit/crash
```

Because the lock is kernel-maintained and tied to the file descriptor, it is **crash-safe** — if the server crashes, the OS releases the lock automatically.

> **Screenshot placeholder — second server instance blocked:**
> 
> ![Second server instance blocked](screenshots/singleton_lock.png)

---

### 3.7 Socket Programming

**File:** `server/server.c`, `server/handler.c`, `client/client.c`

The server is a standard TCP server using BSD sockets:

```
socket() → bind() → listen() → accept() loop
```

Each accepted connection gets its own handler thread. The protocol is line-oriented text, making it easy to test with `nc` or the provided client.

Key socket options:
- `SO_REUSEADDR` — allows restarting the server on the same port immediately after a crash
- `SIGPIPE` ignored (`SIG_IGN`) — so writing to a disconnected client socket returns `-1` instead of killing the server process

The client uses a single persistent socket connection for the entire session, reading commands from stdin and sending them as text lines.

---

### 3.8 Non-Blocking I/O — select()

**File:** `client/client.c`

The client needs to:
1. Be interactive (read user input from keyboard)
2. Receive **asynchronous push notifications** from the server (NOTIFY on block commit)

These two requirements conflict if the client simply blocks on `read()`. The solution is **I/O multiplexing with `select()`**:

**Before each menu display** — drain any pending server messages without blocking:
```c
// check_notifications() — called before every menu display
fd_set rfds;
FD_ZERO(&rfds);
FD_SET(sock_fd, &rfds);
struct timeval tv = {0, 0};          // zero timeout = non-blocking poll
int ret = select(sock_fd + 1, &rfds, NULL, NULL, &tv);
if (ret > 0) { /* server pushed something — read and display it */ }
```

**While waiting for mining** — block with 1-second ticks showing live status:
```c
// do_submit() — after sending SUBMIT, blocks until NOTIFY arrives
while (elapsed < TIMEOUT_S) {
    FD_ZERO(&rfds); FD_SET(sock_fd, &rfds);
    struct timeval tv = {1, 0};     // 1-second timeout per tick
    int ret = select(sock_fd + 1, &rfds, NULL, NULL, &tv);

    if (ret > 0) {
        read(sock_fd, buf, ...);
        // parse NOTIFY → print confirmation box → return to menu
        break;
    }
    elapsed++;   // one more second passed — update status line
    printf("\r  ⏳  %3ds  |  %s", elapsed, phase_message);
}
```

This gives the user a **live ticker** showing elapsed time and mining phase, and the moment the miner commits the block, the confirmation appears automatically — no polling, no extra connections.

> **Screenshot placeholder — live transaction status ticker:**
>
> ![Live ticker](screenshots/tx_ticker.png)

> **Screenshot placeholder — NOTIFY confirmation box:**
>
> ![Transaction confirmed](screenshots/tx_confirmed.png)

---

### 3.9 Proof of Work (CPU Scheduling Analogy)

**File:** `server/miner.c` — `pow_search()`, `server/hash.c` — `hash_block_pow()`

Before a block can be written to the ledger, the winning miner must find a **nonce** value such that `hash(block_header || nonce)` starts with `difficulty` leading zero characters:

```c
static int pow_search(Block *b, int difficulty, const char *prefix) {
    b->nonce = 0;
    char candidate[HASH_LEN];
    while (1) {
        hash_block_pow(b->index, b->prev_hash, b->timestamp,
                       b->miner_id, b->nonce,
                       b->tx_count, b->txs, candidate);

        if (strncmp(candidate, prefix, difficulty) == 0) {
            strncpy(b->hash, candidate, HASH_LEN - 1);
            return 0;   // found valid hash
        }
        b->nonce++;
    }
}
```

The difficulty is set at startup: `./server <port> <miners> <block_size> <difficulty>`.

| Difficulty | Leading zeros required | Approximate nonce search |
|---|---|---|
| 1 | `0...` | ~16 iterations |
| 2 | `00...` | ~256 iterations |
| 3 | `000...` | ~4096 iterations |
| 4 | `0000...` | ~65536 iterations |

This makes the miner race **genuinely CPU-intensive**: the first miner to find the valid nonce wins, writes the block, and hands off to the next miner via round-robin. All other miners that were also searching effectively wasted that CPU time — mirroring real blockchain economics.

> **Screenshot placeholder — PoW search in progress (server terminal):**
>
> ![PoW search](screenshots/pow_search.png)

---

### 3.10 Round-Robin Miner Scheduling

**File:** `server/miner.c` — `handoff()`

After committing a block, the winning miner checks if the mempool is still non-empty. If it is, it hands the `active_miner` token to `(my_id + 1) % miner_count` and posts that miner's personal semaphore:

```c
static void handoff(int my_id) {
    pthread_mutex_lock(&g_state.rr_lock);
    if (mempool_size(&g_state.mempool) == 0) {
        g_state.active_miner = -1;   // no work left — everyone sleeps
    } else {
        int next = (my_id + 1) % g_state.miner_count;
        g_state.active_miner = next;
        sem_post(&g_state.miners[next].sem);  // targeted wakeup
    }
    pthread_mutex_unlock(&g_state.rr_lock);
}
```

This demonstrates **cooperative scheduling** — each worker voluntarily yields its active slot after completing a unit of work, analogous to how the OS scheduler rotates CPU time among ready threads.

---

### 3.11 Testnet Faucet (Coinbase Transactions)

**File:** `server/handler.c` — `cmd_faucet()`

New users start with zero balance. To simulate a real testnet, a **faucet** command injects `100 coins` via a special `system → user` coinbase transaction that goes through the normal FIFO → mempool → miner pipeline:

```
FAUCET command
    │
    ├── check per-user cooldown (pthread_mutex protected faucet_log[])
    │        └── 60-second cooldown between claims
    │
    └── build coinbase Transaction(from="system", to=user_wallet, amount=100)
             │
             └── write to FIFO → mempool → miner → ledger
```

Coins only appear in the user's balance **after a miner mines the faucet transaction** — exactly like real testnets (Sepolia, Goerli) where faucet coins require block confirmation.

---

## 4. Directory Structure

```
OS project/
├── Makefile                  # build rules for server and client
├── server/
│   ├── server.c              # main: arg parsing, FIFO, thread spawning, accept loop
│   ├── state.h               # shared types: Transaction, Block, User, ServerState
│   ├── handler.c / .h        # per-client thread: command dispatch (LOGIN, SUBMIT, …)
│   ├── auth.c / .h           # register, login, role-based permission checks
│   ├── mempool.c / .h        # circular queue, manager thread, push/pop
│   ├── miner.c / .h          # PoW search, block assembly, ledger write, NOTIFY push
│   ├── ledger.c / .h         # ledger init, append, balance query, chain verify, print
│   └── hash.c / .h           # djb2-based hash_string, hash_wallet, hash_block_pow
├── client/
│   └── client.c              # interactive menu, select() notification loop
└── data/                     # runtime data (auto-created)
    ├── ledger.dat            # append-only blockchain (text, one block per line)
    ├── users.dat             # registered users (username|pw_hash|wallet|role)
    └── server.lock           # singleton process lock
```

### Ledger file format

```
idx|prev_hash|hash|timestamp|miner_id|nonce|tx_count|tx_id,from,to,amount,ts|...
```

Example:
```
2|0090d9...fb|000d4d...fb|1745123456|1|5|2|bd70c7...,system,0cfffd...,100.0,1745123440|...
```

---

## 5. How to Build and Run

### Prerequisites
- GCC with `pthread` support
- POSIX-compatible OS (Linux)

### Build
```bash
cd "OS project"
make clean && make
```

### Run the server
```bash
./server/server <port> <miners> <block_size> <difficulty>

# Example: port 8891, 3 miner threads, block fills at 3 tx, difficulty 2
./server/server 8891 3 3 2
```

### Run one or more clients (separate terminals)
```bash
./client/client 127.0.0.1 8891
```

### Typical session
```
1. Register user A and user B
2. Both users claim faucet (get 100 coins each)
3. User A looks up B's wallet (option 7)
4. User A sends 30 coins to B → live ticker appears
5. Miner commits block → NOTIFY box appears on A's screen
6. User B checks BALANCE → shows +30 credit
```

> **Screenshot placeholder — server terminal output (multi-miner race):**
>
> ![Server output](screenshots/server_output.png)

> **Screenshot placeholder — client session (full flow):**
>
> ![Client session](screenshots/client_session.png)

---

## 6. Feature Walkthrough with Screenshots

### 6.1 Registration and Login

Users register with a username, password, and role (`user` / `miner` / `guest`). A unique wallet address is generated at registration time. Role-based access control restricts commands:

| Role | Allowed |
|------|---------|
| guest | VIEW_CHAIN, VERIFY |
| user | + SUBMIT, BALANCE, FAUCET |
| miner | + MEMPOOL_STATS |

> **Screenshot placeholder — registration and login:**
>
> ![Register and login](screenshots/register_login.png)

### 6.2 Faucet and Balance

> **Screenshot placeholder — faucet claim and balance check:**
>
> ![Faucet and balance](screenshots/faucet_balance.png)

### 6.3 Transaction Submission with Live Status

After submitting, the client blocks and shows a ticker that updates every second:
```
  +--------------------------------------------------+
  |  Transaction submitted — waiting for miners...  |
  +--------------------------------------------------+
  ⏳    0s  |  Queued in mempool
  ⏳    1s  |  Queued in mempool
  ⏳    3s  |  Miner picked up your transaction
  ⏳    8s  |  PoW nonce search in progress...
  +--------------------------------------------------+
  |         *** TRANSACTION CONFIRMED! ***           |
  +--------------------------------------------------+
  |  tx_id  : 920da3c1ccfe1f31...                   |
  |  block  : #4                                     |
  |  time   : 8.43s                                  |
  |  to     : abc123...                              |
  |  amount : 30.000000                              |
  +--------------------------------------------------+
```

> **Screenshot placeholder — transaction flow end-to-end:**
>
> ![Transaction flow](screenshots/tx_flow.png)

### 6.4 Viewing the Blockchain

> **Screenshot placeholder — VIEW_CHAIN output:**
>
> ![Blockchain view](screenshots/view_chain.png)

### 6.5 Singleton Lock in Action

> **Screenshot placeholder — second server blocked:**
>
> ![Singleton lock](screenshots/singleton_lock.png)

---

## 7. Challenges Faced and Solutions

### 7.1 FIFO Open Deadlock

**Problem:** On Linux, `open(fifo, O_RDONLY)` blocks until a writer opens the other end, and `open(fifo, O_WRONLY)` blocks until a reader opens it. Two sequential opens would deadlock.

**Solution:** Open the read-end with `O_NONBLOCK` first (succeeds immediately), then open the write-end (now succeeds because a reader exists), then clear `O_NONBLOCK` on the read-fd so the manager thread's future `read()` calls block naturally.

---

### 7.2 Socket Buffer Poisoning (Stale Data Bug)

**Problem:** The `BALANCE` command originally sent a two-line response. `recv_print()` only consumed the first `OK balance=...` line and returned. The second line `wallet=...` stayed in the socket buffer. The next command (e.g., LOGIN) read this stale data first, causing the client to think login failed.

**Solution:** All server responses are **strictly single-line** (or use an `END` sentinel for multi-line streams). The `BALANCE` response was reverted to one line: `OK balance=X wallet=Y`.

---

### 7.3 Wallet Address Truncation

**Problem:** The client menu displayed wallet addresses with `%.20s` (20 chars) for layout reasons. Users copied these truncated 20-char addresses as SUBMIT destinations. The full wallet is 32 chars, so `strcmp` in `ledger_balance` never matched, and recipients never saw credits.

**Solution:**  
1. The menu now shows the **full 32-char wallet** on its own line.  
2. A new `LOOKUP <username>` server command lets senders retrieve a recipient's exact wallet by their username — no manual copying required.

---

### 7.4 Miner Race Condition (active_miner Slot)

**Problem:** When `race_sem` is posted, all M miners wake simultaneously. Without a gate, multiple miners could each believe they won and write conflicting blocks.

**Solution:** Each miner that wakes via `race_sem` atomically checks and sets `g_state.active_miner` under `rr_lock`. If `active_miner != -1` when it checks, it lost the race and goes back to sleep via `continue`.

---

### 7.5 SIGPIPE Crash on Client Disconnect

**Problem:** When a client disconnects while a miner is trying to push a `NOTIFY` message, `write()` to the closed socket raises `SIGPIPE`, which by default terminates the entire server process.

**Solution:** `signal(SIGPIPE, SIG_IGN)` at startup. A failed `write()` now returns `-1` harmlessly. The notification slot is cleaned up on client disconnect in the handler thread.

---

### 7.6 Multiple Server Instances Corrupting the Ledger

**Problem:** If two server processes start on different ports but share the same `data/` directory, both can write to `ledger.dat` simultaneously, producing a corrupted chain.

**Solution:** `fcntl F_WRLCK` on `data/server.lock` with `F_SETLK` (non-blocking). The second server detects the failure, reads the owner PID from the lock file, and exits with a clear error message.

---

## 8. Conclusion

This project successfully demonstrates nine core operating system concepts within a single coherent application:

| Concept | Where |
|---------|-------|
| POSIX Threads | Handler, miner, and mempool manager threads |
| Mutex + Condition Variables | Mempool queue producer-consumer |
| Semaphores | Miner race start and round-robin handoff |
| Named Pipe (FIFO) | Handler → Mempool IPC channel |
| fcntl File Locking | ledger.dat and users.dat readers-writers |
| Singleton Process Lock | data/server.lock prevents duplicate servers |
| TCP Socket Programming | Multi-client server, full duplex protocol |
| select() Non-Blocking I/O | Client async NOTIFY + live status ticker |
| Proof of Work | CPU-intensive nonce search before block commit |

The result is a functioning blockchain simulator where users can register, claim testnet coins, transfer value between wallets, and receive real-time push confirmations — all underpinned by the OS primitives that make real distributed systems work.
