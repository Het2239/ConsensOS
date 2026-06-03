# Blockchain Simulator — Complete Code Explanation

## Overview
This blockchain simulator is a multi-threaded C application that demonstrates core OS concepts including process management, file locking, inter-process communication (IPC), role-based authorization, and concurrent access patterns. The system implements a proof-of-work blockchain with TCP socket communication, a mempool queue, and a mining thread pool.

---

## Core Data Structures (`state.h`)

**File**: `server/state.h`

Defines all global data structures used throughout the application:

### Key Structures

1. **Transaction**
   - `tx_id`: Unique SHA-like hash identifier (djb2 based)
   - `from_wallet`, `to_wallet`: Wallet addresses (65 chars)
   - `amount`: Transfer amount (double)
   - `timestamp`: Unix timestamp of submission

2. **Block**
   - `index`: Block number (genesis = 0)
   - `prev_hash`, `hash`: Chain linkage and block hash
   - `timestamp`: When block was mined
   - `miner_id`: Which miner created it
   - `nonce`: Proof-of-work nonce value (uint32_t)
   - `txs[]`: Array of transactions (up to MAX_TX_PER_BLOCK=5)
   - `tx_count`: Actual number of transactions in block

3. **Mempool**
   - `queue[]`: Circular queue of pending transactions (256 max)
   - `head`, `tail`, `size`: Queue pointers
   - `lock`: pthread_mutex for thread-safe access
   - `cond`: pthread_cond for timed waits (active miner waiting for txs)

4. **User**
   - `username`, `password_hash`: Auth credentials
   - `wallet_addr`: Generated wallet (65 chars)
   - `role`: "guest", "user", or "miner"

5. **MinerCtx** (Per-miner context)
   - `miner_id`: 0-indexed miner number
   - `total_miners`: Total number of miners
   - `sem`: Semaphore for targeted round-robin wakeup

6. **ServerState** (Global state, one per server)
   - `mempool`: The transaction queue
   - `miners[]`: Array of miner contexts
   - `active_miner`: Current active miner ID (-1 if none)
   - `rr_lock`: Protects active_miner
   - `race_sem`: Broadcast semaphore when mempool becomes non-empty
   - `miner_count`, `block_threshold`: Startup parameters
   - `difficulty`: PoW leading zeros required (1-6)
   - `pow_prefix`: String of leading zeros (e.g., "00")
   - `ledger_path`, `users_path`, `fifo_path`: File paths
   - `faucet_log[]`: Rate-limit tracker for faucet claims

**Tunable Constants**:
- `MAX_TX_PER_BLOCK = 5`: Max transactions per block
- `MEMPOOL_MAX = 256`: Max pending transactions
- `MINER_WAIT_SECS = 15`: How long active miner waits for more txs
- `FAUCET_AMOUNT = 100.0`: Testnet coins per faucet claim
- `FAUCET_COOLDOWN_SECS = 60`: Seconds between faucet claims (per user)

---

## Hashing Module (`hash.c`, `hash.h`)

**Files**: `server/hash.h`, `server/hash.c`

Implements cryptographic hashing using the djb2 algorithm.

### Functions

1. **hash_string(input, out)**
   - Computes two djb2 hashes with different seeds
   - Concatenates them as 32-char hex string
   - Used as basis for all other hash functions

2. **hash_wallet(username, out)**
   - Generates unique wallet address
   - Input: "wallet:{username}:{timestamp}"
   - Called during user registration for non-guest roles

3. **hash_tx_id(from, to, amount, timestamp, out)**
   - Creates unique transaction ID
   - Includes nanosecond precision to prevent duplicates
   - Input: "tx:{from}:{to}:{amount}:{timestamp}:{ns_nonce}"

4. **hash_block(index, prev_hash, ts, miner_id, tx_count, txs, out)**
   - Hashes entire block (except nonce)
   - Input: "block:{index}:{prev_hash}:{ts}:{miner_id}:0:{tx_count}:txids..."
   - Used for genesis block (no PoW)

5. **hash_block_pow(index, prev_hash, ts, miner_id, nonce, tx_count, txs, out)**
   - Proof-of-Work variant: includes nonce in hash input
   - Miners call this repeatedly with incrementing nonce
   - Loop exits when output starts with difficulty leading zeros

---

## Authentication Module (`auth.c`, `auth.h`)

**Files**: `server/auth.h`, `server/auth.c`

Manages user registration, login, and role-based access control.

### User File Format
`data/users.dat` — one user per line, pipe-delimited:
```
username|password_hash|wallet_addr|role
alice|d4a3f9c1...|wallet_abc...|user
bob|b7e2a4f1...|wallet_def...|miner
guest1|0000000000|none|guest
```

### Functions

1. **auth_register(path, username, password, role, out_wallet)**
   - Creates new user account
   - Validates role ∈ {guest, user, miner}
   - Acquires F_WRLCK on users.dat
   - Checks username doesn't already exist
   - Generates wallet address (unless guest)
   - Hashes password via djb2
   - Appends user line to file
   - Returns 0 on success, -1 if username taken or invalid role

2. **auth_login(path, username, password, out_user)**
   - Authenticates user credentials
   - Acquires F_RDLCK on users.dat
   - Hashes input password, compares against stored hash
   - Fills out_user struct on success
   - Returns 0 if matched, -1 if not found or wrong password

3. **auth_permitted(role, action)**
   - Checks if role can perform action
   - Actions: "submit_tx", "view_balance", "view_mempool", "view_chain", "verify_tx", "faucet"
   - **Everyone**: view_chain, verify_tx
   - **Guest**: nothing else
   - **User/Miner**: submit_tx, view_balance, faucet
   - **Miner only**: view_mempool

### File Locking Pattern
Both functions use fcntl record locks:
- **Register**: F_WRLCK to prevent concurrent registration
- **Login**: F_RDLCK to allow concurrent login attempts
- Locks held only for duration of file I/O (typically ms)

---

## Ledger Module (`ledger.c`, `ledger.h`)

**Files**: `server/ledger.h`, `server/ledger.c`

Manages the append-only blockchain ledger with cryptographic integrity checking.

### Ledger File Format
`data/ledger.dat` — one block per line, pipe-delimited:
```
0|0000000000|a3f9c1d2|1714000000|-1|0|1|genesis,system,system,0.0,1714000000
1|a3f9c1d2|b7e2a4f1|1714000120|1|12345|3|tx001,walletA,walletB,50.0,1714000100|...
```
Format: `index|prev_hash|hash|timestamp|miner_id|nonce|tx_count|tx1|tx2|...`

Supports both old format (6 fields) and new format (7 fields with nonce) transparently.

### Functions

1. **ledger_init(path)**
   - Checks if ledger.dat exists and non-empty
   - If empty, writes genesis block (index=0, miner_id=-1, 1 tx)
   - Genesis tx: id="genesis", from="system", to="system", amount=0.0
   - Returns 0 on success

2. **ledger_append_block(path, block)**
   - Serializes block to pipe-delimited line
   - Opens ledger with O_APPEND flag
   - Acquires F_WRLCK (write lock) — blocks other miners
   - Writes line atomically
   - Releases lock
   - Called only by miner threads
   - Returns 0 on success, -1 if write fails

3. **ledger_get_last(path, out_index, out_hash)**
   - Returns (index, hash) of the last block in ledger
   - Used by miners to determine next block index and prev_hash
   - Acquires F_RDLCK
   - Scans entire file, keeps last line
   - Returns 0 on success, -1 if file empty or error

4. **ledger_find_tx(path, tx_id, out_tx, out_block_index)**
   - Searches ledger for transaction by tx_id
   - Acquires F_RDLCK (read lock) — allows concurrent readers
   - Returns 1 if found (fills out_tx and out_block_index), 0 if not found
   - Scans all blocks, all transactions within each block

5. **ledger_balance(path, wallet_addr)**
   - Computes wallet balance by scanning entire ledger
   - Acquires F_RDLCK
   - Iterates all blocks and transactions
   - Adds amounts TO wallet, subtracts amounts FROM wallet
   - Returns final balance (double)
   - Called on every BALANCE query and before SUBMIT (to check sufficiency)

6. **ledger_print_chain(path, fd)**
   - Prints human-readable blockchain to file descriptor (socket)
   - Acquires F_RDLCK
   - Formats each block with metadata and transactions
   - Outputs to client socket via dprintf()

7. **ledger_verify_chain(path, out_fd)**
   - Cryptographic integrity verification
   - Acquires F_RDLCK
   - For each block: recomputes hash_block_pow() and verifies:
     - Block hash matches stored hash
     - prev_hash matches previous block's hash (chain linkage)
   - Reports any mismatch (block index, computed vs stored)
   - Returns 0 if all valid, -1 if any corruption detected
   - Writes detailed report to out_fd (client socket)

### Locking Strategy
- **Miners (append)**: F_WRLCK — exclusive access, blocks all readers and writers
- **Clients (read)**: F_RDLCK — shared read access
- **Read lock duration**: Typically milliseconds (scan + parse)
- **Write lock duration**: Milliseconds (single line append)
- **Multiple readers**: Can hold RDLCK simultaneously
- **Write always waits**: WRLCK blocks if RDLCK or WRLCK exists

---

## Mempool Module (`mempool.c`, `mempool.h`)

**Files**: `server/mempool.h`, `server/mempool.c`

Manages the transaction queue and FIFO-based inter-process communication.

### Functions

1. **mempool_init(mempool)**
   - Initializes the mempool structure
   - Resets queue pointers (head=tail=size=0)
   - Initializes pthread_mutex (lock)
   - Initializes pthread_cond (cond)

2. **mempool_push(mempool, transaction)**
   - Thread-safe enqueue of transaction
   - Returns 0 on success, -1 if queue full (MEMPOOL_MAX reached)
   - **Key behavior**: If mempool was empty before push, calls `sem_post(&g_state.race_sem)` to wake all miners
   - Signals pthread_cond (active miner listening for new txs)
   - Locks/unlocks mutex around queue operation

3. **mempool_pop_batch(mempool, out_txs, max_count)**
   - Thread-safe dequeue of up to max_count transactions
   - Returns actual number dequeued (≤ max_count)
   - Called by active miner to grab initial batch and during waiting phase
   - Locks/unlocks mutex

4. **mempool_size(mempool)**
   - Returns current queue size
   - Briefly locks mutex
   - Used for checks in miner logic

5. **mempool_manager_thread(arg)**
   - Dedicated reader thread that monitors FIFO
   - Opens `/tmp/bc_tx_pipe` for reading (O_RDONLY)
   - Loops forever:
     - Reads 1 Transaction struct from FIFO
     - Calls mempool_push() to enqueue it
     - If mempool full, logs warning and drops transaction
     - If EOF (shouldn't happen, server holds write-end), brief sleep and retry
   - Detached thread, runs for lifetime of server
   - **printf** statements show when transactions arrive

### FIFO Startup Sequence (in server.c)
1. mkfifo() creates `/tmp/bc_tx_pipe`
2. Open read-end O_RDONLY|O_NONBLOCK (returns immediately)
3. Open write-end O_WRONLY (waits for reader; reader exists, so returns immediately)
4. Switch read-end to blocking mode (fcntl clear O_NONBLOCK)
5. Pass read-fd to mempool_manager_thread; keep write-fd open forever

---

## Miner Module (`miner.c`, `miner.h`)

**Files**: `server/miner.h`, `server/miner.c`

Implements proof-of-work mining and hybrid trigger + round-robin scheduling.

### Hybrid Trigger Schedule

```
SLEEPING → RACING → ACTIVE → WAITING → MINING → SLEEPING
                                ↑
                              (absorb new txs)
```

### Key Lifecycle

1. **Sleep** — All miners block on `sem_wait(&miner_sem[i])`
2. **Race** — When mempool becomes non-empty, all miners race via `pthread_mutex_lock(&rr_lock)`:
   - First miner to acquire lock sets `active_miner = my_id` and becomes active
   - All others fail the check, unlock, return to sleep
3. **Active** — Active miner:
   - Pops up to N transactions via mempool_pop_batch()
   - Enters waiting phase if count < N
4. **Waiting** — Active miner waits up to 15 seconds:
   - Blocks on `pthread_cond_timedwait()`
   - Manually absorbs new txs from mempool.queue (bypassing mutex to speed up)
   - Timeout or full block (N txs) triggers mining
5. **Mining** — Proof-of-Work:
   - Calls pow_search() to find valid nonce
   - Searches nonce from 0 upward until hash starts with `difficulty` zeros
   - Appends block to ledger (acquires F_WRLCK)
6. **Post-Mine Handoff**:
   - If mempool non-empty: increment active_miner round-robin, sem_post() next miner
   - If mempool empty: set active_miner = -1, all miners go back to sleep

### Functions

1. **pow_search(block, difficulty, prefix)**
   - Increments block->nonce from 0 upward
   - For each nonce, computes hash_block_pow()
   - Checks if first `difficulty` characters are all '0'
   - Returns 0 when found
   - Logs progress every 50,000 iterations
   - If nonce wraps (shouldn't happen), refreshes timestamp

2. **do_mine(txs, count, id)**
   - Builds Block struct from transactions
   - Gets current chain tip (ledger_get_last)
   - Sets prev_hash and index for new block
   - Calls pow_search() to find valid hash
   - Calls ledger_append_block() to persist
   - Logs successful mine with nonce and block number
   - Returns 0 on success, -1 if ledger read/write fails

3. **handoff(my_id)**
   - Called after mining completes
   - Locks rr_lock, checks mempool size
   - If empty: set active_miner = -1 (all miners sleep)
   - If non-empty: increment active_miner = (my_id + 1) % miner_count
   - Unlocks and sem_post() to wake next miner

4. **miner_thread(arg)**
   - Entry point for each miner pthread
   - Infinite loop:
     - **Step 1**: Try sem_trywait(my_sem). If it fails, wait on race_sem (group wakeup)
     - **Step 2**: If woken by race, compete for active_miner slot via mutex race
     - **Step 3**: Pop initial batch (up to N txs)
     - **Step 4**: If count < N, wait up to 15s on cond_var for more; absorb new txs
     - **Step 5**: Call do_mine(txs, count, id)
     - **Step 6**: Call handoff(id)

### Proof-of-Work

- **Difficulty**: Number of leading zero hex-characters (1-6, default 2)
- **Nonce**: 32-bit counter incremented per hash attempt
- **Search**: Linear nonce increment until valid hash found
- **Difficulty 2** (prefix "00"): ~256 iterations average
- **Difficulty 6** (prefix "000000"): ~16 million iterations average

---

## Client Handler Module (`handler.c`, `handler.h`)

**Files**: `server/handler.h`, `server/handler.c`

Implements TCP protocol parsing and command execution per client.

### HandlerArg Structure
```c
typedef struct {
    int client_fd;  /* Socket file descriptor for this client */
} HandlerArg;
```

### Command Handlers

1. **cmd_register(fd, args)**
   - Parses: "REGISTER username password role"
   - Validates role ∈ {guest, user, miner}
   - Calls auth_register()
   - Responds with wallet address (or "no wallet" for guest)
   - Role check: anyone can register

2. **cmd_login(fd, args, session, logged_in)**
   - Parses: "LOGIN username password"
   - Calls auth_login()
   - On success: sets logged_in=1, fills session User struct
   - Responds with role and wallet address
   - Role check: anyone can login

3. **cmd_submit(fd, args, user)**
   - Parses: "SUBMIT to_wallet amount"
   - Role check: only user/miner (via auth_permitted)
   - Validates amount > 0
   - Checks sender balance (calls ledger_balance)
   - Rejects if insufficient funds
   - Builds Transaction struct
   - Sends to mempool via FIFO (send_to_fifo)
   - Returns tx_id to client

4. **cmd_balance(fd, user)**
   - Role check: only user/miner (via auth_permitted)
   - Calls ledger_balance() for user's wallet
   - Returns current balance

5. **cmd_view_chain(fd)**
   - Role check: public (no restriction)
   - Calls ledger_print_chain() to output entire blockchain
   - Frames response with "OK chain follows\n" and "END\n"

6. **cmd_verify(fd, args)**
   - Parses: "VERIFY tx_id"
   - Role check: public
   - Calls ledger_find_tx()
   - Returns transaction details: block index, from, to, amount, timestamp

7. **cmd_verify_chain(fd)**
   - Role check: public
   - Calls ledger_verify_chain()
   - Outputs detailed integrity report
   - Frames with "OK verifying chain...\n" and "END\n"

8. **cmd_mempool_stats(fd, user)**
   - Role check: miner only (via auth_permitted)
   - Returns: pending tx count, block threshold, active_miner ID

9. **cmd_faucet(fd, user)**
   - Role check: user/miner (auth_permitted + via auth_check)
   - **Cooldown**: Per-user rate limiting (FAUCET_COOLDOWN_SECS = 60s)
   - Cooldown check uses faucet_log[] and faucet_lock mutex
   - Creates coinbase "system" → "user" transaction
   - Sends via FIFO to mempool
   - Coins appear after block is mined
   - Logs claim with amount and tx_id

### Handler Thread (handler_thread)

- **Entry**: Called once per client connection
- **Main loop**: read_line() → parse command → execute handler
- **Public commands** (no login): REGISTER, LOGIN, VIEW_CHAIN, VERIFY, VERIFY_CHAIN
- **Protected commands** (login required): SUBMIT, BALANCE, FAUCET, MEMPOOL_STATS
- **Exit**: On "QUIT" command or read_line() returns -1 (disconnect)

### Helper Functions

1. **send_line(fd, msg)** — Write string to socket
2. **read_line(fd, buf, bufsz)** — Read until newline, remove carriage returns
3. **send_to_fifo(tx)** — Open FIFO O_WRONLY (with retries), write Transaction struct, close

---

## Server Module (`server.c`)

**Files**: `server/server.c`

Implementation: main server process, socket setup, thread spawning, lifecycle.

### Global State
```c
ServerState g_state;           /* Shared mutable state (defined in this file) */
int         g_fifo_write_fd;   /* Write-end of FIFO (held open forever) */
int         g_lock_fd;         /* Instance lock (held open forever) */
```

### Instance Lock (`data/server.lock`)

**Singleton pattern** to prevent multiple servers sharing data files:
- **Path**: `data/server.lock`
- **Acquire**: Non-blocking F_WRLCK via fcntl(F_SETLK)
- **On success**: Truncate file, write PID (so operators know owner)
- **On failure**: Read and display owner PID; suggest kill/wait
- **Lifetime**: Held open until server exits (kernel auto-releases on process death)
- **Recovery**: If server crashes, lock is released; new server can acquire it

### Key Functions

1. **acquire_instance_lock()**
   - Creates data/ directory if needed
   - Opens/creates server.lock file
   - Attempts non-blocking F_WRLCK
   - On conflict: reads owner PID and displays helpful error message
   - Returns 0 on success, -1 if locked by another process

2. **setup_signals()**
   - Ignores SIGPIPE (prevents crash when writing to closed socket)

3. **state_init(miner_count, block_threshold, difficulty)**
   - Initializes g_state struct
   - Sets miner_count, block_threshold, difficulty
   - Builds pow_prefix string (e.g., difficulty=2 → "00")
   - Initializes mempool (mutex, cond)
   - Initializes rr_lock mutex and race_sem semaphore
   - Creates miner context array, initializes each miner's semaphore
   - Initializes faucet_log and faucet_lock

4. **setup_fifo()**
   - Unlinks old FIFO if exists
   - mkfifo() creates `/tmp/bc_tx_pipe`
   - Opens read-end O_RDONLY|O_NONBLOCK (non-blocking)
   - Opens write-end O_WRONLY (becomes blocking once reader exists)
   - Switches read-end to blocking mode via fcntl (clear O_NONBLOCK flag)
   - Stores read-fd globally (passed to mempool manager thread)
   - Stores write-fd globally (held open forever to prevent EOF)
   - Returns 0 on success, -1 if any open fails

5. **start_mempool_manager()**
   - pthread_create() detached mempool_manager_thread()
   - Passes FIFO read-fd as argument

6. **start_miners()**
   - Creates M miner pthreads (one per miner)
   - Each detached (no join)
   - Passes &g_state.miners[i] (MinerCtx) as arg to miner_thread()

7. **accept_loop(server_fd)**
   - Infinite loop: accept() clients
   - For each client:
     - Prints client IP:port
     - malloc(HandlerArg), sets client_fd
     - pthread_create() handler_thread (detached)
     - On pthread_create failure or malloc failure: close fd and continue

8. **main(argc, argv)**
   - **Usage**: `./server <port> <miners> <block_size> [difficulty]`
   - **Args**:
     - port: TCP listen port
     - miners: M (number of miner threads)
     - block_size: N (max transactions per block, 1-5)
     - difficulty: PoW leading zeros (1-6, default 2)
   - **Sequence**:
     1. acquire_instance_lock() — must succeed before touching data
     2. setup_signals()
     3. state_init()
     4. ledger_init() — writes genesis block if needed
     5. setup_fifo() — create and open FIFO
     6. start_mempool_manager() — spawn mempool reader thread
     7. usleep(50000) — brief delay for mempool manager to initialize
     8. start_miners() — spawn M miner threads
     9. socket(), bind(), listen() — TCP setup
     10. accept_loop() — wait for clients forever

### Server Initialization Timeline
```
Instance lock acquired
Ledger initialized (genesis block written if needed)
FIFO created (/tmp/bc_tx_pipe)
Mempool manager thread started
[brief delay]
M miner threads started
TCP socket listening on port
Accept loop waiting for clients
```

---

## Client Module (`client.c`)

**Files**: `client/client.c`

Interactive CLI client for users to connect and interact with blockchain.

### Client State
```c
int  sock_fd;                   /* TCP socket to server */
char logged_role[16];           /* Current user role (guest/user/miner) */
char logged_wallet[128];        /* Current user wallet address */
int  logged_in;                 /* 1 if logged in, 0 otherwise */
```

### Functions

1. **send_cmd(cmd)**
   - Sends command string to server
   - Appends newline
   - Example: "LOGIN alice password123"

2. **recv_print()**
   - Reads from socket until:
     - Receives "END\n" (multi-line response)
     - Single-line response starting with OK or ERR
   - Prints response to stdout
   - Handles special cases: VIEW_CHAIN, tx verified, etc.

3. **print_menu()**
   - Displays different menu based on logged_in state
   - **Not logged in**: Register, Login, View blockchain, Verify tx, Exit
   - **Logged in**: Add Submit, Balance, Logout, (Faucet if user/miner), (Mempool if miner)
   - Shows current user, role, and wallet

4. **do_register()**
   - Prompts for: username, password, role
   - Sends REGISTER command
   - Displays response

5. **do_login()**
   - Prompts for: username, password
   - Sends LOGIN command
   - Parses response for role= and wallet= fields
   - Sets logged_in=1 on success

6. **do_submit()**
   - Prompts for: to_wallet, amount
   - Sends SUBMIT command
   - Displays response (includes tx_id if successful)

7. **do_balance()**
   - Sends BALANCE command (no args)
   - Displays balance and wallet address

8. **do_faucet()**
   - Sends FAUCET command (no args)
   - Displays reward amount, tx_id, and cooldown info

9. **do_view_chain()**
   - Sends VIEW_CHAIN command
   - Reads multi-line response (until END\n)
   - Displays entire blockchain

10. **do_verify()**
    - Prompts for: tx_id
    - Sends VERIFY command
    - Displays transaction details (block, amounts, metadata)

11. **do_mempool_stats()**
    - Sends MEMPOOL_STATS command (miner only)
    - Displays pending count, threshold, active miner ID

### Main Loop (main)

**Usage**: `./client <server_ip> <port>`

**Initialization**:
1. Creates TCP socket
2. Connects to server at IP:port
3. Reads welcome message from server
4. Displays main menu

**Loop**:
- print_menu()
- scanf() for choice (0-9)
- Switch on choice:
  - 0: QUIT and exit
  - 1: do_register()
  - 2: do_login()
  - 3-9: Protected operations (check logged_in state)
- Repeat until QUIT or disconnect

**Logout** (option 7):
- Sets logged_in=0
- Clears role and wallet buffers
- No server command sent

---

## Synchronization Primitives Summary

| Primitive | Variable | Purpose | Location |
|-----------|----------|---------|----------|
| `pthread_mutex_t` | `mempool.lock` | Protect mempool queue ops | mempool, miner |
| `pthread_cond_t` | `mempool.cond` | Active miner waits for txs | miner waiting phase |
| `sem_t` | `race_sem` | Broadcast when pool becomes non-empty | miner sleep/race |
| `sem_t[]` | `miners[].sem` | Per-miner targeted wakeup | miner round-robin |
| `pthread_mutex_t` | `rr_lock` | Protect active_miner index | miner race, handoff |
| `pthread_mutex_t` | `faucet_lock` | Protect faucet_log[] | handler faucet |
| `fcntl F_WRLCK` | `ledger.dat` | Miner appending a block | ledger_append_block |
| `fcntl F_RDLCK` | `ledger.dat` | Client reading ledger | ledger_find/balance/print/verify |
| `fcntl F_WRLCK` | `users.dat` | Auth registration | auth_register |
| `fcntl F_RDLCK` | `users.dat` | Auth login | auth_login |
| `fcntl F_WRLCK` | `server.lock` | Instance singleton | acquire_instance_lock |

---

## OS Concepts Implementation

### 1. **Role-Based Authorization** (auth.c)
- Roles: guest, user, miner
- Permissions enforced at command level via auth_permitted()
- File locking ensures consistent user.dat reads during login

### 2. **File Locking (fcntl)** (ledger.c, auth.c)
- **WRLCK**: Exclusive access (miner appending, registration)
- **RDLCK**: Shared read access (client reading balance/tx/chain)
- **Duration**: Held only for I/O duration (ms-level)
- **Concurrency**: Multiple readers can hold RDLCK simultaneously

### 3. **Concurrency Control** (mempool, miner, handler)
- **pthread_mutex_t**: Serialize mempool queue and faucet log access
- **pthread_cond_t**: Timed wait for active miner to gather txs
- **sem_t**: Broadcast (race_sem) and targeted (miners[].sem) wakeup

### 4. **Data Consistency** (ledger.c)
- **Append-only ledger**: No updates after writing
- **Computed balances**: Always recomputed from full ledger (no cached mutable state)
- **Atomic appends**: Single F_WRLCK per block, no partial writes visible

### 5. **Socket Programming** (server.c, handler.c, client.c)
- **Server**: socket(), bind(), listen(), accept(), recv/send per client
- **Handler**: Text protocol over TCP (REGISTER/LOGIN/SUBMIT/etc.)
- **Client**: Interactive CLI that sends/receives commands

### 6. **Inter-Process Communication (IPC)** (mempool.c, handler.c)
- **FIFO (Named Pipe)**: `/tmp/bc_tx_pipe`
- **Transport**: Serialized Transaction structs (binary)
- **Flow**: handler → FIFO → mempool_manager → mempool queue
- **Lifetime**: Created at server startup, readable by handler threads, monitored by manager thread

---

## Build and Run

```bash
make                                  # Compile
./server/server 8888 3 5 2           # port=8888, miners=3, block_size=5, difficulty=2
./client/client 127.0.0.1 8888       # Connect to server
```

### Server Output
```
[server] instance lock acquired  PID=12345  lock=data/server.lock
[server] ledger ready
[server] FIFO ready at /tmp/bc_tx_pipe  (rfd=4 wfd=5)
[mempool] manager started
[server] miner 0 started
[server] miner 1 started
[server] miner 2 started
[server] listening on port 8888  miners=3  block_size=5  difficulty=2 (prefix="00")
[server] waiting for clients...
```

### Typical Session Flow
1. Client connects
2. REGISTER username password user
3. LOGIN username password
4. FAUCET (get 100 testnet coins)
5. VIEW_CHAIN (see blocks being mined)
6. SUBMIT recipient_wallet 10.5
7. [coin transfer appears in blockchain after mining]
8. BALANCE
9. QUIT

---

## Key Design Patterns

### 1. **Hybrid Trigger + Round-Robin Scheduling**
- **Sleep**: Miners wait on individual semaphores (low CPU usage)
- **Race**: All miners wake on mempool non-empty, race to set active_miner
- **Handoff**: Active miner directly wakes next miner via round-robin

### 2. **Waiting Phase with Timed Accumulation**
- Active miner waits up to 15s for more txs to arrive
- Manually absorbs new txs (bypasses mutex for speed)
- Timeout or full block triggers mining immediately

### 3. **Proof-of-Work**
- Configurable difficulty: 1-6 leading zero hex-chars
- Linear nonce search: simple but demonstrates PoW concept
- Difficulty 2 (~256 attempts) to difficulty 6 (~16M attempts)

### 4. **FIFO-Based Decoupling**
- Handlers write transactions to FIFO (non-blocking, low latency)
- Mempool manager reads FIFO in dedicated thread (decoupled from handlers)
- Prevents handler thread blocking on mempool contention

### 5. **Instance Locking**
- Single server instance per data directory
- Prevents data corruption from concurrent server processes
- Clear error message with command to resolve conflict

### 6. **Append-Only Ledger**
- No in-place updates
- Blocks never modified after writing
- Enables safe concurrent reads without transaction overhead

---

## Example Run Scenario

**Terminal 1** (Server):
```bash
$ ./server/server 8888 3 5 2
[server] instance lock acquired  PID=12345  lock=data/server.lock
[server] ledger ready
[server] FIFO ready at /tmp/bc_tx_pipe  (rfd=4 wfd=5)
[mempool] manager started
[server] miner 0 started
[server] miner 1 started
[server] miner 2 started
[server] listening on port 8888  miners=3  block_size=5  difficulty=2 (prefix="00")
```

**Terminal 2** (Client):
```bash
$ ./client/client 127.0.0.1 8888
WELCOME blockchain-sim commands: REGISTER LOGIN ...

==============================
   Blockchain Simulator
==============================
  1. Register
  2. Login
  5. View blockchain
  6. Verify transaction by ID
  0. Exit
==============================
Choice: 1
Username  : alice
Password  : secret123
Role (guest/user/miner): user
OK registered  wallet=abc123def456...

[mempool] received tx 789xyz...  amount=100.0000
```

**Terminal 3** (Another client):
```bash
$ ./client/client 127.0.0.1 8888
...
Choice: 1
Username  : bob
Password  : mypass
Role (guest/user/miner): user
OK registered  wallet=xyz789abc456...
```

**Terminal 1** (Server mining):
```
[server] client 127.0.0.1:54321
[server] client 127.0.0.1:54322
[miner 0] active -- building block
[miner 0] PoW search  difficulty=2  block=#1
[miner 0] searching... nonce=50000
[miner 0] found nonce=87234  hash=00a4f9c1d2...  block=#1
[miner 0] +++ block #1 committed  nonce=87234  hash=00a4f9c1d2...
[mempool] received tx abcdef...  amount=50.000000
```

---

## Files Summary

| File | Lines | Purpose |
|------|-------|---------|
| state.h | 99 | Core data structures |
| hash.h | 31 | Hash function declarations |
| hash.c | 101 | djb2 hash + wallet/tx/block hashing |
| auth.h | 20 | Auth API declarations |
| auth.c | 175 | User registration, login, role checks |
| ledger.h | 32 | Ledger API declarations |
| ledger.c | 413 | Blockchain append-only, balance, verification |
| mempool.h | 23 | Mempool API declarations |
| mempool.c | 86 | Mempool queue + FIFO manager |
| miner.h | 10 | Miner thread declaration |
| miner.c | 220 | PoW + hybrid scheduling + round-robin |
| handler.h | 13 | Handler thread declaration |
| handler.c | 366 | Protocol parsing + command execution |
| server.c | 273 | Main server, socket setup, lifecycle |
| client.c | 242 | Interactive CLI client |

---

## Glossary

- **Block**: Unit of blockchain containing transactions and metadata
- **Mempool**: Queue of pending transactions awaiting mining
- **Nonce**: 32-bit number incremented during PoW search
- **Proof-of-Work (PoW)**: Finding nonce such that hash starts with N leading zeros
- **FIFO (Named Pipe)**: Inter-process communication channel at /tmp/bc_tx_pipe
- **Round-Robin**: Miner scheduling pattern: 0 → 1 → 2 → 0 → ...
- **Difficulty**: Number of leading zero hex-characters in valid hash (1-6)
- **Instance Lock**: Singleton pattern preventing concurrent server processes
- **F_RDLCK**: Read lock (shared, multiple concurrent readers)
- **F_WRLCK**: Write lock (exclusive, blocks all other access)

---

## Conclusion

This blockchain simulator demonstrates industrial-strength OS patterns: concurrent access control, file locking for consistency, IPC for decoupling, role-based authorization, and race-free scheduling. The code is designed to be clear and educational while implementing real OS concepts realistically.
