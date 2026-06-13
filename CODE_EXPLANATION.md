# Blockchain Simulator — Complete Code Explanation

## Overview
This blockchain simulator is a multi-threaded C application that demonstrates core OS concepts
including process management, file locking, inter-process communication (IPC), role-based
authorization, Proof of Work, Merkle trees, and concurrent access patterns. The system
implements a PoW blockchain with TCP socket communication, a FIFO-based mempool, dynamic
miner threads (one spawned per logged-in miner user), coinbase block rewards, and
cryptographic Merkle inclusion proofs.

---

## Core Data Structures (`state.h`)

**File**: `server/state.h`

### Key Structures

1. **Transaction**
   - `tx_id`: Unique djb2-based hash identifier (32-char hex)
   - `from_wallet`, `to_wallet`: Wallet addresses (WALLET_LEN = 65 chars)
   - `amount`: Transfer amount (double)
   - `timestamp`: Unix timestamp of submission

2. **Block**
   - `index`: Block number (genesis = 0)
   - `prev_hash`, `hash`: Chain linkage and block hash
   - `merkle_root`: Merkle root of all transactions in the block **(NEW)**
   - `timestamp`: When block was mined
   - `miner_id`: Which miner slot created it
   - `nonce`: Proof-of-Work nonce value (uint32_t)
   - `txs[]`: Array of up to `MAX_TX_PER_BLOCK + 1` transactions (+1 for coinbase)
   - `tx_count`: Actual number of transactions in this block

3. **Mempool**
   - `queue[]`: Circular FIFO queue of pending transactions (256 max)
   - `head`, `tail`, `size`: Queue pointers
   - `lock`: pthread_mutex for thread-safe access
   - `cond`: pthread_cond for timed waits in the miner waiting phase

4. **User**
   - `username`, `password_hash`: Auth credentials
   - `wallet_addr`: Generated wallet address (65 chars)
   - `role`: "guest", "user", or "miner"

5. **MinerCtx** (Per-miner slot — dynamic, not pre-allocated)
   - `miner_id`: 0-indexed slot number (up to MAX_MINER_SLOTS = 16)
   - `sem`: Semaphore for wakeup
   - `wallet_addr`: The logged-in miner user's wallet (coinbase target) **(NEW)**
   - `active`: 1 if a miner user currently owns this slot **(NEW)**
   - `should_stop`: Set to 1 when the miner user disconnects **(NEW)**
   - `tid`: pthread_t handle for the miner thread **(NEW)**

6. **ServerState** (Global state, one per server process)
   - `mempool`: The transaction queue
   - `miners[MAX_MINER_SLOTS]`: Fixed array of miner slots (dynamically activated)
   - `active_miner`: Slot ID of the miner currently doing PoW (-1 if none)
   - `rr_lock`: Mutex protecting active_miner
   - `race_sem`: Semaphore posted N times (once per active miner) when new tx arrives
   - `miner_slot_lock`: Mutex protecting miners[] active/should_stop flags **(NEW)**
   - `block_threshold`: Max user transactions per block
   - `difficulty`: PoW leading zeros required (1-6)
   - `pow_prefix`: String of leading zeros (e.g., "00")
   - `ledger_path`, `users_path`, `fifo_path`: File paths
   - `faucet_log[]`: Per-user rate-limit tracker
   - `tx_notifs[]`: Push-notification table (tx_id → client_fd mapping)

**Tunable Constants**:
- `MAX_TX_PER_BLOCK = 5`: Max user transactions per block (coinbase adds +1)
- `MAX_MINER_SLOTS = 16`: Max simultaneous mining users
- `BLOCK_REWARD = 10.0`: Coins credited to miner wallet per block
- `MEMPOOL_MAX = 256`: Max pending transactions in queue
- `MINER_WAIT_SECS = 15`: How long active miner waits for more txs
- `FAUCET_AMOUNT = 100.0`: Testnet coins per faucet claim
- `FAUCET_COOLDOWN_SECS = 60`: Seconds between faucet claims per user

---

## Hashing Module (`hash.c`, `hash.h`)

**Files**: `server/hash.h`, `server/hash.c`

Implements cryptographic hashing using the djb2 algorithm and the Merkle tree.

### Functions

1. **hash_string(input, out)**
   - Computes two djb2 hashes with different seeds
   - Concatenates them as a 32-char hex string
   - Basis for all other hash functions in the system

2. **hash_wallet(username, out)**
   - Generates a unique wallet address at registration time
   - Input: `"wallet:{username}:{time(NULL)}"` — time-seeded for uniqueness
   - Only called during `auth_register()`

3. **hash_tx_id(from, to, amount, timestamp, out)**
   - Creates a unique transaction ID
   - Includes nanosecond clock precision to prevent duplicates even at high rates
   - Input: `"tx:{from}:{to}:{amount}:{ts}:{ns_nonce}"`

4. **hash_block(index, prev_hash, ts, miner_id, tx_count, txs, out)**
   - Hashes entire block with nonce=0 (compat only, not used for PoW blocks)

5. **hash_block_pow(index, prev_hash, ts, miner_id, nonce, merkle_root, tx_count, txs, out)** *(updated)*
   - Proof-of-Work variant: includes nonce **and merkle_root** in hash input
   - Miners call this in a loop, incrementing nonce each iteration
   - Loop exits when output starts with `difficulty` leading zero hex-chars
   - Including `merkle_root` means any change to any transaction also invalidates the block hash

6. **compute_merkle_root(txs, count, out)** *(NEW)*
   - Builds the Merkle tree bottom-up from transaction IDs
   - Leaf: `H("merkle_leaf:{tx_id}")` for each tx
   - Pair: `H("merkle_pair:{left}:{right}")` — duplicate last leaf if count is odd
   - Repeats until one root hash remains
   - Called in `do_mine()` before PoW begins

7. **build_merkle_proof(txs, count, leaf_idx, proof)** *(NEW)*
   - Builds the inclusion proof path for `txs[leaf_idx]`
   - At each tree level, records the sibling hash and direction (LEFT/RIGHT)
   - Returns `MerkleProof` struct with `steps[]`, `depth`, and `computed_root`
   - The verifier can recompute the root from just the leaf hash and the proof steps

### MerkleProof Structure
```c
typedef struct {
    char           leaf_hash[HASH_LEN];
    MerkleProofStep steps[MAX_MERKLE_DEPTH];  /* sibling + direction per level */
    int            depth;
    char           computed_root[HASH_LEN];
    int            valid;
} MerkleProof;
```

---

## Authentication Module (`auth.c`, `auth.h`)

**Files**: `server/auth.h`, `server/auth.c`

Manages user registration, login, and role-based access control. Unchanged from previous version.

### User File Format
`data/users.dat` — one user per line, pipe-delimited:
```
username|password_hash|wallet_addr|role
alice|d4a3f9c1...|6865108148c207f2d531ce2e1568ca59|miner
bob|b7e2a4f1...|0cfffdaa0e79071f1084c6e35bbe2cfb|user
```

### Functions

1. **auth_register(path, username, password, role, out_wallet)**
   - Acquires F_WRLCK on users.dat, checks for duplicate username
   - Generates wallet via `hash_wallet()` (time-seeded, unique per registration)
   - Hashes password via djb2 and appends user line

2. **auth_login(path, username, password, out_user)**
   - Acquires F_RDLCK (allows concurrent logins)
   - Hashes input password, compares against stored hash
   - Fills `out_user` on success

3. **auth_permitted(role, action)**
   - Enforces access control for: `submit_tx`, `view_balance`, `view_mempool`,
     `view_chain`, `verify_tx`, `faucet`
   - Guest: view_chain, verify_tx only
   - User/Miner: + submit_tx, view_balance, faucet
   - Miner only: + view_mempool

---

## Ledger Module (`ledger.c`, `ledger.h`)

**Files**: `server/ledger.h`, `server/ledger.c`

Manages the append-only blockchain ledger with three-format backward compatibility
and full Merkle root verification.

### Ledger File Format (MERKLE — current)
```
<idx>|<prev_hash>|<hash>|<merkle_root>|<ts>|<miner_id>|<nonce>|<tx_count>|<tx1>|...
```

Each `<txN>`: `tx_id,from_wallet,to_wallet,amount,timestamp`

**Backward-compatible detection** in `line_to_block()`:
- `strlen(fields[3]) == 32` → MERKLE format (hash strings are 32 hex chars; timestamps are 10 digits)
- `is_pure_int(fields[6])` → POW format (7 fixed fields, no merkle_root)
- else → OLD format (6 fixed fields, no nonce)

### Functions

1. **ledger_init(path)**
   - **Always deletes existing ledger** (`unlink`) for a clean Merkle chain on each server start
   - Writes genesis block: index=0, miner_id=-1, 1 tx (genesis,system,system,0.0)
   - Computes `merkle_root` for genesis block
   - Hash includes `merkle_root` via `hash_block_pow()`

2. **ledger_append_block(path, block)**
   - Serializes block to MERKLE-format pipe-delimited line
   - Acquires F_WRLCK — exclusive access blocks all readers and other miners
   - Writes line atomically via O_APPEND
   - Releases lock

3. **ledger_get_last(path, out_index, out_hash)**
   - Returns index and hash of chain tip (used by miners for `prev_hash`)
   - Acquires F_RDLCK

4. **ledger_find_tx(path, tx_id, out_tx, out_block_index)**
   - Searches all blocks for a transaction by tx_id
   - Acquires F_RDLCK

5. **ledger_balance(path, wallet_addr)**
   - Scans entire ledger, summing credits and debits for `wallet_addr`
   - Includes coinbase transactions (from_wallet = "coinbase")
   - Acquires F_RDLCK

6. **ledger_print_chain(path, fd)**
   - Prints entire blockchain to client socket
   - Shows `MerkleRoot` per block
   - Labels coinbase transactions as `[COINBASE]: miner reward`

7. **ledger_verify_chain(path, out_fd)** *(updated)*
   - For every block, performs three checks:
     1. **Hash check**: recomputes `hash_block_pow(... merkle_root ...)` and compares
     2. **Linkage check**: `prev_hash` matches previous block's `hash`
     3. **Merkle check**: recomputes `compute_merkle_root(txs, tx_count)` and compares to stored `merkle_root`
   - Reports `hashes=OK  linkage=OK  merkle=OK` only if all pass

8. **ledger_find_block_for_tx(path, tx_id, out_block)** *(NEW)*
   - Returns the full Block containing `tx_id`
   - Used by `VERIFY_MERKLE` to rebuild the tree for a proof

---

## Mempool Module (`mempool.c`, `mempool.h`)

**Files**: `server/mempool.h`, `server/mempool.c`

### Functions

1. **mempool_push(mempool, transaction)** *(updated)*
   - Thread-safe enqueue of transaction
   - Counts active miner slots under `miner_slot_lock`
   - Posts `race_sem` **once per active miner** so ALL miners genuinely race
     (not just one); if no active miners, posts once for future miners to pick up
   - Signals `mempool.cond` (wakes active miner waiting for more txs)

2. **mempool_pop_batch(mempool, out_txs, max_count)**
   - Thread-safe dequeue of up to max_count transactions
   - Called by active miner to grab initial batch

3. **mempool_size(mempool)**
   - Returns current queue size under brief mutex hold

4. **mempool_manager_thread(arg)**
   - Reads raw `Transaction` structs from FIFO `/tmp/bc_tx_pipe`
   - Calls `mempool_push()` for each received transaction
   - Runs for server lifetime; detached thread

### FIFO Startup Sequence (in `server.c`)
1. `mkfifo()` creates `/tmp/bc_tx_pipe`
2. Open read-end `O_RDONLY|O_NONBLOCK` (returns immediately — no writer needed yet)
3. Open write-end `O_WRONLY` (succeeds because reader exists)
4. Switch read-end to blocking mode via `fcntl` (clear `O_NONBLOCK`)
5. Pass read-fd to mempool manager thread; keep write-fd open forever to prevent EOF

---

## Miner Module (`miner.c`, `miner.h`)

**Files**: `server/miner.h`, `server/miner.c`

Implements dynamic per-user miner threads with coinbase rewards and Merkle root computation.

### Dynamic Miner Lifecycle

```
miner user logs in
        │
handler claims free MinerCtx slot
        │
pthread_create(miner_thread, &ctx)
        │
miner_thread loop:
  sem_timedwait(race_sem, 1s timeout) ←─── checks should_stop each timeout
        │ woken
  pthread_mutex_lock(rr_lock)
  if active_miner != -1 → lost race → continue
  set active_miner = my_id
  pthread_mutex_unlock(rr_lock)
        │
  pop batch from mempool (up to block_threshold)
  wait phase: pthread_cond_timedwait up to MINER_WAIT_SECS
        │
  [do_mine()]:
    1. prepend coinbase tx (from="coinbase", to=my wallet, amount=BLOCK_REWARD)
    2. compute_merkle_root(all txs including coinbase)
    3. pow_search(): nonce loop until hash starts with pow_prefix
    4. ledger_append_block() ← F_WRLCK
    5. push NOTIFY to waiting clients
        │
  release active_miner = -1
  if mempool non-empty: sem_post(race_sem) for next race
        │
miner user disconnects:
  handler sets should_stop = 1, sem_post(race_sem)
  miner thread sees should_stop → returns popped txs to mempool → exits
  MinerCtx slot freed (active = 0)
```

### Key Functions

1. **pow_search(block, difficulty, prefix)**
   - Increments `block->nonce` from 0
   - Calls `hash_block_pow(..., block->nonce, block->merkle_root, ...)` per iteration
   - Stops when first `difficulty` chars of hash equal `prefix` (e.g., "00")
   - Logs progress every 50,000 iterations so the race is visible

2. **do_mine(user_txs, user_count, ctx)** *(updated)*
   - **Coinbase**: Builds `{from="coinbase", to=ctx->wallet_addr, amount=BLOCK_REWARD}` and places it as `txs[0]`
   - Appends user transactions after coinbase
   - Calls `compute_merkle_root(b.txs, b.tx_count, b.merkle_root)` — must happen before PoW
   - Calls `pow_search()` with merkle_root in the hash input
   - Calls `ledger_append_block()` under F_WRLCK
   - Iterates `tx_notifs[]` table and pushes `NOTIFY` messages to waiting clients

3. **miner_thread(arg)** *(rewritten)*
   - Uses `sem_timedwait(race_sem, 1s)` instead of `sem_wait` to allow periodic `should_stop` checks
   - Posts `race_sem` once after mining if mempool is non-empty (pure race, no round-robin)
   - On `should_stop`: returns any popped transactions back to mempool before exiting
   - On exit: resets `ctx->active = 0, wallet_addr = ""` under `miner_slot_lock`

---

## Client Handler Module (`handler.c`, `handler.h`)

**Files**: `server/handler.h`, `server/handler.c`

### Command Handlers

1. **cmd_register** — `REGISTER username password role`
2. **cmd_login** *(updated)* — `LOGIN username password`
   - On success with `role=miner`:
     - Scans `g_state.miners[]` under `miner_slot_lock` for first inactive slot
     - Sets `active=1`, copies `wallet_addr`, stores slot index
     - Calls `pthread_create(miner_thread, &miners[slot])` + `pthread_detach()`
     - Prints `[handler] miner user 'X' → slot N  wallet=...` to server log
3. **cmd_submit** — `SUBMIT to_wallet amount`
   - Validates balance, builds Transaction, writes to FIFO
   - Registers in `tx_notifs[]` table for push notification on confirmation
4. **cmd_balance** — `BALANCE`
5. **cmd_view_chain** — `VIEW_CHAIN` (includes MerkleRoot and coinbase labels)
6. **cmd_verify** — `VERIFY tx_id` (existing tx lookup)
7. **cmd_verify_chain** — `VERIFY_CHAIN` (hash + linkage + merkle for all blocks)
8. **cmd_verify_merkle** *(NEW)* — `VERIFY_MERKLE tx_id`
   - Calls `ledger_find_block_for_tx()` to get the full block
   - Finds `leaf_idx` of the target tx in the block's tx array
   - Calls `build_merkle_proof(b.txs, b.tx_count, leaf_idx, &proof)`
   - Prints full proof path with sibling hashes and directions
   - Compares `proof.computed_root` against `b.merkle_root` → `VALID ✓` / `INVALID ✗`
9. **cmd_lookup** — `LOOKUP username` (returns full wallet address)
10. **cmd_faucet** — `FAUCET` (per-user cooldown, injects coinbase tx into mempool)
11. **cmd_mempool_stats** — `MEMPOOL_STATS` (miner only)

### Handler Thread Cleanup *(updated)*
When a client disconnects:
1. If `miner_slot >= 0`: sets `g_state.miners[miner_slot].should_stop = 1`, posts `race_sem` to unblock the miner thread
2. Purges any pending `tx_notifs[]` entries pointing to the now-closed socket fd
3. Prints `[handler] client disconnected`

---

## Server Module (`server.c`)

**Files**: `server/server.c`

### Key Changes

1. **state_init(block_threshold, difficulty)** *(updated — removed miner_count)*
   - Initializes all `MAX_MINER_SLOTS` MinerCtx entries as inactive (`active=0`)
   - Initializes `miner_slot_lock` mutex
   - No miner threads are spawned at startup

2. **main(argc, argv)** *(updated)*
   - **Usage**: `./server <port> <block_size> [difficulty]`
   - Removed `miners` CLI argument — miners join dynamically on login
   - After `start_mempool_manager()`, prints ready message and waits for clients
   - Server startup timeline:
     ```
     Instance lock acquired
     Ledger wiped and reinitialised (fresh genesis block with Merkle root)
     FIFO created (/tmp/bc_tx_pipe)
     Mempool manager thread started
     TCP socket listening on port
     Accept loop — miners join on login
     ```

---

## Client Module (`client.c`)

**Files**: `client/client.c`

### Key Functions

- **check_notifications()**: Called before each menu display. Uses `select()` with zero timeout to drain any `NOTIFY` push messages from the server without blocking.
- **do_submit()**: After sending `SUBMIT`, enters a blocking `select()` loop (1s ticks) showing a live status ticker. Exits when `NOTIFY` arrives with block number and elapsed time.
- **do_lookup()**: Sends `LOOKUP <username>`, prints full 32-char wallet address — avoids manual wallet copying errors.
- **do_verify_merkle()** *(NEW)*: Prompts for `tx_id`, sends `VERIFY_MERKLE`, prints the full proof path.

### Menu
```
1  Register           5  View chain
2  Login              6  Verify tx
3  Send coins         7  Lookup wallet
4  Balance            8  Verify Merkle proof
                      9  Logout
M  Mempool stats (miner only)
F  Faucet (user/miner only)
0  Exit
```

---

## Synchronization Primitives Summary

| Primitive | Variable | Purpose |
|-----------|----------|---------|
| `pthread_mutex_t` | `mempool.lock` | Protect mempool queue ops |
| `pthread_cond_t` | `mempool.cond` | Active miner waits for more txs |
| `sem_t` | `race_sem` | Posted N×(active miners) when new tx arrives |
| `pthread_mutex_t` | `rr_lock` | Protect `active_miner` index |
| `pthread_mutex_t` | `miner_slot_lock` | Protect miners[] active/wallet flags |
| `pthread_mutex_t` | `faucet_lock` | Protect faucet_log[] rate limiter |
| `pthread_mutex_t` | `tx_notif_lock` | Protect push-notification table |
| `fcntl F_WRLCK` | `ledger.dat` | Miner appending a block |
| `fcntl F_RDLCK` | `ledger.dat` | Client reading balance/chain/tx |
| `fcntl F_WRLCK` | `users.dat` | Auth registration |
| `fcntl F_RDLCK` | `users.dat` | Auth login |
| `fcntl F_WRLCK` | `server.lock` | Instance singleton guard |

---

## OS Concepts Implementation

### 1. Threads (pthreads)
- Handler thread per client (spawned on `accept()`)
- Mempool manager thread (1, permanent)
- Miner thread per logged-in miner user (dynamic, spawned on login)

### 2. Mutex + Condition Variables
- `mempool.lock` + `mempool.cond` implement the classic bounded producer-consumer pattern
- Active miner blocks on `pthread_cond_timedwait()` to absorb more transactions up to `block_threshold`

### 3. Semaphores
- `race_sem` is posted N times (once per active miner) on new transaction arrival
- ALL miners wake up and race via `active_miner` mutex — only one wins
- `sem_timedwait(1s)` lets miner threads check `should_stop` without busy-waiting

### 4. Named Pipe (FIFO) — IPC
- `/tmp/bc_tx_pipe` decouples handler threads from the miner subsystem
- Handlers write raw `Transaction` structs (binary) to the FIFO write-end
- Mempool manager reads from the read-end in a dedicated thread

### 5. File Locking (fcntl)
- **Readers-writers problem**: Multiple clients can hold `F_RDLCK` on `ledger.dat` simultaneously; a miner acquiring `F_WRLCK` waits for all readers to release
- Same pattern on `users.dat` for auth

### 6. Singleton Instance Lock
- `data/server.lock` + `fcntl F_SETLK F_WRLCK` (non-blocking)
- Crash-safe: kernel releases the lock automatically on process death
- Displays owner PID on conflict

### 7. Socket Programming
- `socket() → bind() → listen() → accept()` loop
- `SO_REUSEADDR` for fast restart after crash
- `SIGPIPE` ignored — write to disconnected client returns -1, doesn't kill server

### 8. select() Non-Blocking I/O
- Client uses `select()` with zero timeout to drain push notifications before menu
- `do_submit()` uses `select()` with 1-second timeout for the live ticker

### 9. Proof of Work (PoW)
- Hash must start with `difficulty` leading zero hex-chars
- Nonce incremented linearly until valid hash found
- `merkle_root` is included in the hash input — changing any tx changes both the Merkle root and the block hash

### 10. Coinbase Transactions
- Every mined block prepends a `coinbase → miner_wallet` tx as `txs[0]`
- Amount = `BLOCK_REWARD = 10.0` coins
- Visible in `BALANCE`, `VIEW_CHAIN`, and Merkle proofs
- Creates a self-sustaining economy: users get coins from faucet, miners accumulate via rewards

### 11. Merkle Tree
- Leaf: `H("merkle_leaf:{tx_id}")` for each transaction
- Internal: `H("merkle_pair:{left}:{right}")`, duplicate last node if odd count
- Root stored in block header — `VERIFY_CHAIN` recomputes and validates it
- `VERIFY_MERKLE` returns the minimum set of sibling hashes needed to prove a transaction's inclusion without revealing all other transactions (SPV-wallet equivalent)

---

## Build and Run

```bash
make clean && make

# Start server (miners join dynamically on login)
./server/server 8891 3 2   # port=8891, block_size=3, difficulty=2

# Start clients (separate terminals)
./client/client 127.0.0.1 8891
```

### Server Output (new format)
```
[server] instance lock acquired  PID=12345  lock=data/server.lock
[server] ledger ready
[server] FIFO ready at /tmp/bc_tx_pipe  (rfd=4 wfd=5)
[server] mempool manager started
[server] ready — miners join on login  block_size=3  difficulty=2 (prefix="00")  max_miners=16
[server] waiting for clients...

[handler] miner user 'alice' → slot 0  wallet=6865108148c207f2d531...
[miner 0] started  wallet=6865108148c207f2d531...  (difficulty=2 prefix="00")
[mempool] received tx abc123...  amount=100.0000
[miner 0] active — building block
[miner 0] coinbase tx → wallet 6865108148c207f2d531  reward=10.0000
[miner 0] merkle_root=00a4c7b2...  tx_count=2
[miner 0] PoW search  difficulty=2  block=#1
[miner 0] found nonce=183       hash=00d4a7c1...  block=#1
[miner 0] +++ block #1 committed  nonce=183  hash=00d4a7c1...
```

### Typical Session Flow
1. Alice registers as `miner`, logs in → miner thread spawned
2. Bob registers as `user`, logs in
3. Bob claims FAUCET → coinbase tx enters mempool → Alice mines it (earns 10 reward)
4. Bob checks BALANCE → 100 coins
5. Bob does LOOKUP alice → gets full 32-char wallet
6. Bob sends 30 coins to Alice → live ticker → CONFIRMED in ~4s
7. Bob does `VERIFY_MERKLE <tx_id>` → proof path printed, VALID ✓
8. Alice checks BALANCE → 10 (coinbase reward) + 30 (from Bob) = 40
9. `VERIFY_CHAIN` → hashes=OK  linkage=OK  merkle=OK
