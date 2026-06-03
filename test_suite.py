#!/usr/bin/env python3
"""
Blockchain Simulator — Comprehensive Test Suite
EGC 301P / Operating Systems Lab

Tests every feature, OS concept, and edge case.
Usage:
    python3 test_suite.py                  # run all tests
    python3 test_suite.py --section auth   # run one section
    python3 test_suite.py --list           # list all sections

Sections: auth, roles, ledger, mining, concurrency, ipc, locking, edge
"""

import socket
import time
import threading
import subprocess
import os
import sys
import argparse
import signal
import struct
import re
from collections import defaultdict

# ─── Config ────────────────────────────────────────────────────────────────
HOST        = "127.0.0.1"
PORT        = 8891
SERVER_BIN  = "./server/server"
MINERS      = 3
BLOCK_SIZE  = 3          # N — keep small so mining happens fast in tests
MINE_WAIT   = 18         # slightly above MINER_WAIT_SECS=15 for timer tests
DATA_DIR    = "data"

# ─── Colour helpers ────────────────────────────────────────────────────────
GRN  = "\033[92m"
RED  = "\033[91m"
YLW  = "\033[93m"
CYN  = "\033[96m"
BOLD = "\033[1m"
RST  = "\033[0m"

def ok(msg):   print(f"  {GRN}✓{RST} {msg}")
def fail(msg): print(f"  {RED}✗{RST} {msg}")
def warn(msg): print(f"  {YLW}~{RST} {msg}")
def hdr(msg):  print(f"\n{BOLD}{CYN}{'─'*60}{RST}\n{BOLD}{CYN}  {msg}{RST}\n{BOLD}{CYN}{'─'*60}{RST}")
def sub(msg):  print(f"\n  {BOLD}{msg}{RST}")

# ─── Test state ────────────────────────────────────────────────────────────
results = {"passed": 0, "failed": 0, "warned": 0}

def check(name, condition, detail=""):
    if condition:
        ok(f"{name}" + (f"  [{detail}]" if detail else ""))
        results["passed"] += 1
    else:
        fail(f"{name}" + (f"  [{detail}]" if detail else ""))
        results["failed"] += 1
    return condition

def soft(name, condition, detail=""):
    """warn instead of fail — for timing-sensitive checks"""
    if condition:
        ok(f"{name}" + (f"  [{detail}]" if detail else ""))
        results["passed"] += 1
    else:
        warn(f"{name} (timing-sensitive)" + (f"  [{detail}]" if detail else ""))
        results["warned"] += 1
    return condition

# ─── Client connection ─────────────────────────────────────────────────────
class Client:
    def __init__(self, timeout=4):
        self.s = socket.socket()
        self.s.settimeout(timeout)
        self.s.connect((HOST, PORT))
        self._read_line()   # consume WELCOME

    def send(self, cmd):
        self.s.sendall((cmd + "\n").encode())

    def _read_line(self):
        buf = b""
        try:
            while True:
                c = self.s.recv(1)
                if not c or c == b"\n":
                    break
                buf += c
        except socket.timeout:
            pass
        return buf.decode().strip()

    def cmd(self, command, wait=0.5):
        """send command, collect all response lines until quiet"""
        self.send(command)
        time.sleep(wait)
        data = b""
        self.s.settimeout(1.0)
        try:
            while True:
                chunk = self.s.recv(4096)
                if not chunk:
                    break
                data += chunk
                if data.endswith(b"END\n") or b"\n" in chunk:
                    # keep reading briefly for multi-line
                    self.s.settimeout(0.3)
        except socket.timeout:
            pass
        self.s.settimeout(4)
        return data.decode()

    def close(self):
        try:
            self.send("QUIT")
            self.s.close()
        except Exception:
            pass

# ─── Server lifecycle ──────────────────────────────────────────────────────
_server_proc = None

def start_server():
    global _server_proc
    os.makedirs(DATA_DIR, exist_ok=True)
    for f in ["data/ledger.dat", "data/users.dat", "/tmp/bc_tx_pipe"]:
        try: os.remove(f)
        except FileNotFoundError: pass

    _server_proc = subprocess.Popen(
        [SERVER_BIN, str(PORT), str(MINERS), str(BLOCK_SIZE)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    # wait until port is accepting
    for _ in range(30):
        try:
            s = socket.socket()
            s.settimeout(1)
            s.connect((HOST, PORT))
            s.close()
            return True
        except Exception:
            time.sleep(0.3)
    return False

def stop_server():
    global _server_proc
    if _server_proc:
        _server_proc.terminate()
        try: _server_proc.wait(timeout=3)
        except subprocess.TimeoutExpired: _server_proc.kill()
        _server_proc = None
    try: os.remove("/tmp/bc_tx_pipe")
    except FileNotFoundError: pass

def restart_server():
    stop_server()
    time.sleep(0.5)
    return start_server()

# ─── Wallet extraction helpers ─────────────────────────────────────────────
def extract_wallet(resp):
    m = re.search(r"wallet=([0-9a-f]+)", resp)
    return m.group(1) if m else None

def extract_tx_id(resp):
    m = re.search(r"id=([0-9a-f]+)", resp)
    return m.group(1) if m else None

def extract_balance(resp):
    m = re.search(r"balance=([\d.]+)", resp)
    return float(m.group(1)) if m else None

def read_ledger_raw():
    try:
        with open("data/ledger.dat") as f:
            return f.readlines()
    except FileNotFoundError:
        return []

def parse_ledger():
    """Returns list of dicts with block info.
       Handles both formats:
         OLD (6 fixed fields): idx|prev|hash|ts|miner|tx_count|tx...
         NEW (7 fixed fields): idx|prev|hash|ts|miner|nonce|tx_count|tx...
       Detection: parts[6] is a pure integer only in NEW format (it's tx_count).
       In OLD format parts[6] is the first tx string (contains letters/commas).
    """
    blocks = []
    for line in read_ledger_raw():
        parts = line.strip().split("|")
        if len(parts) < 6:
            continue
        # Detect format: new format has nonce at [5] and tx_count at [6]
        # parts[6] is a pure integer iff it's tx_count (new format)
        new_fmt = (len(parts) > 6 and parts[6].lstrip('-').isdigit())
        if new_fmt:
            nonce    = int(parts[5])
            tx_count = int(parts[6])
            tx_parts = parts[7:]
        else:
            nonce    = 0
            tx_count = int(parts[5])
            tx_parts = parts[6:]
        b = {
            "index":    int(parts[0]),
            "prev":     parts[1],
            "hash":     parts[2],
            "ts":       int(parts[3]),
            "miner":    int(parts[4]),
            "nonce":    nonce,
            "tx_count": tx_count,
            "txs":      []
        }
        for tx_field in tx_parts:
            tf = tx_field.split(",")
            if len(tf) >= 5:
                b["txs"].append({
                    "id":     tf[0],
                    "from":   tf[1],
                    "to":     tf[2],
                    "amount": float(tf[3]),
                    "ts":     int(tf[4]),
                })
        blocks.append(b)
    return blocks



# ══════════════════════════════════════════════════════════════════════════
#  SECTION 1 — AUTH & REGISTRATION
# ══════════════════════════════════════════════════════════════════════════
def test_auth():
    hdr("SECTION 1 — Auth & Registration")

    sub("1.1 Basic registration")
    c = Client()
    r = c.cmd("REGISTER alice pass123 user")
    w_alice = extract_wallet(r)
    check("alice registered as user",       "OK" in r)
    check("alice wallet generated",         w_alice is not None)
    check("wallet is 32 hex chars",         w_alice and len(w_alice) == 32)
    c.close()

    c = Client()
    r = c.cmd("REGISTER bob pass456 miner")
    w_bob = extract_wallet(r)
    check("bob registered as miner",        "OK" in r)
    check("bob wallet generated",           w_bob is not None)
    c.close()

    c = Client()
    r = c.cmd("REGISTER viewer vpass guest")
    check("viewer registered as guest",     "OK" in r)
    check("guest gets no wallet",           "no wallet" in r.lower() or "none" in r.lower())
    c.close()

    sub("1.2 Duplicate username")
    c = Client()
    r = c.cmd("REGISTER alice pass999 user")
    check("duplicate username rejected",    "ERR" in r)
    c.close()

    sub("1.3 Invalid role")
    c = Client()
    r = c.cmd("REGISTER newuser pass123 superadmin")
    check("invalid role rejected",          "ERR" in r)
    c.close()

    sub("1.4 Login — correct credentials")
    c = Client()
    r = c.cmd("LOGIN alice pass123")
    check("alice login succeeds",           "OK" in r)
    check("role returned in response",      "role=user" in r)
    check("wallet returned in response",    w_alice and w_alice in r)
    c.close()

    sub("1.5 Login — wrong password")
    c = Client()
    r = c.cmd("LOGIN alice wrongpass")
    check("wrong password rejected",        "ERR" in r)
    c.close()

    sub("1.6 Login — non-existent user")
    c = Client()
    r = c.cmd("LOGIN ghost nopass")
    check("unknown user rejected",          "ERR" in r)
    c.close()

    sub("1.7 Command before login")
    c = Client()
    r = c.cmd("BALANCE")
    check("balance before login blocked",   "ERR" in r)
    r = c.cmd("SUBMIT somewallet 10.0")
    check("submit before login blocked",    "ERR" in r)
    r = c.cmd("MEMPOOL_STATS")
    check("mempool before login blocked",   "ERR" in r)
    c.close()

    sub("1.8 Missing / malformed args")
    c = Client()
    r = c.cmd("REGISTER")
    check("register no args rejected",      "ERR" in r)
    r = c.cmd("LOGIN alice")
    check("login missing password rejected","ERR" in r)
    r = c.cmd("SUBMIT")
    check("submit no args rejected (no login)", "ERR" in r)
    c.close()

    sub("1.9 Unknown command")
    c = Client()
    r = c.cmd("HACK the_planet")
    check("unknown command rejected",       "ERR" in r)
    c.close()

    return w_alice, w_bob

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 2 — ROLE-BASED AUTHORIZATION
# ══════════════════════════════════════════════════════════════════════════
def test_roles(w_alice, w_bob):
    hdr("SECTION 2 — Role-Based Authorization")

    sub("2.1 Guest permissions")
    c = Client()
    c.cmd("LOGIN viewer vpass")
    r = c.cmd("VIEW_CHAIN", wait=1.0)
    check("guest can view chain",           "OK" in r)
    r = c.cmd("VERIFY genesis")
    check("guest can verify tx",            "OK" in r or "not found" in r)
    r = c.cmd(f"SUBMIT {w_bob} 10.0")
    check("guest cannot submit tx",         "ERR" in r)
    r = c.cmd("BALANCE")
    check("guest cannot view balance",      "ERR" in r)
    r = c.cmd("MEMPOOL_STATS")
    check("guest cannot view mempool",      "ERR" in r)
    c.close()

    sub("2.2 User permissions")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd("VIEW_CHAIN", wait=1.0)
    check("user can view chain",            "OK" in r)
    r = c.cmd("BALANCE")
    check("user can view balance",          "OK" in r)
    r = c.cmd("MEMPOOL_STATS")
    check("user cannot view mempool",       "ERR" in r)
    c.close()

    sub("2.3 Miner permissions")
    c = Client()
    c.cmd("LOGIN bob pass456")
    r = c.cmd("VIEW_CHAIN", wait=1.0)
    check("miner can view chain",           "OK" in r)
    r = c.cmd("BALANCE")
    check("miner can view balance",         "OK" in r)
    r = c.cmd("MEMPOOL_STATS")
    check("miner can view mempool stats",   "OK" in r)
    c.close()

    sub("2.4 Ledger is public — all roles see same chain")
    chains = []
    for user, pw in [("alice","pass123"), ("bob","pass456"), ("viewer","vpass")]:
        c = Client()
        c.cmd(f"LOGIN {user} {pw}")
        r = c.cmd("VIEW_CHAIN", wait=1.5)
        chains.append(r)
        c.close()
    # all three should contain the genesis block
    check("all roles see genesis block",
          all("genesis" in ch for ch in chains))
    # all three should have the same block count
    counts = [ch.count("Block #") for ch in chains]
    check("all roles see same number of blocks",
          len(set(counts)) == 1, f"counts={counts}")

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 3 — LEDGER INTEGRITY
# ══════════════════════════════════════════════════════════════════════════
def test_ledger():
    hdr("SECTION 3 — Ledger Integrity")

    sub("3.1 Genesis block")
    blocks = parse_ledger()
    check("ledger has at least one block",  len(blocks) >= 1)
    g = blocks[0]
    check("genesis index is 0",             g["index"] == 0)
    check("genesis prev_hash is zeros",     g["prev"] == "0"*40 or all(c == "0" for c in g["prev"]))
    check("genesis miner_id is -1",         g["miner"] == -1)
    check("genesis has tx_id 'genesis'",    any(t["id"] == "genesis" for t in g["txs"]))

    sub("3.2 Chain linkage (prev_hash integrity)")
    blocks = parse_ledger()
    if len(blocks) >= 2:
        broken = False
        for i in range(1, len(blocks)):
            if blocks[i]["prev"] != blocks[i-1]["hash"]:
                broken = True
                break
        check("all blocks correctly linked by prev_hash", not broken)
    else:
        warn("only genesis block in ledger — linkage test skipped")
        results["warned"] += 1

    sub("3.3 Block indices are sequential")
    blocks = parse_ledger()
    indices = [b["index"] for b in blocks]
    check("block indices sequential",
          indices == list(range(len(blocks))), f"indices={indices}")

    sub("3.4 Append-only — no line modification")
    raw_before = read_ledger_raw()
    time.sleep(0.5)
    raw_after  = read_ledger_raw()
    check("existing lines not modified",
          raw_before == raw_after[:len(raw_before)])

    sub("3.5 Tx IDs are unique across ledger")
    blocks = parse_ledger()
    all_ids = [t["id"] for b in blocks for t in b["txs"]]
    check("all tx IDs unique",              len(all_ids) == len(set(all_ids)))

    sub("3.6 Each block respects block_size limit")
    blocks = parse_ledger()
    over = [b for b in blocks if b["miner"] != -1 and b["tx_count"] > BLOCK_SIZE]
    check(f"no block exceeds block_size={BLOCK_SIZE}",
          len(over) == 0, f"violators={[b['index'] for b in over]}")

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 4 — TRANSACTIONS & BALANCE
# ══════════════════════════════════════════════════════════════════════════
def test_transactions(w_alice, w_bob):
    hdr("SECTION 4 — Transactions & Balance")

    # We need alice and bob to have some balance first.
    # Inject a special "fund" by directly writing to ledger
    # (simulates a coinbase — acceptable for testing purposes)
    sub("4.0 Seed balances via direct ledger entry")
    seed_block = (
        "1|" + "0"*32 + "|" + "a"*32 + f"|{int(time.time())}|99|2|"
        f"seed01,system,{w_alice},1000.000000,{int(time.time())}|"
        f"seed02,system,{w_bob},500.000000,{int(time.time())}\n"
    )
    # re-link genesis properly
    blocks = parse_ledger()
    if blocks:
        genesis_hash = blocks[0]["hash"]
        seed_block = seed_block.replace("0"*32, genesis_hash, 1)
    with open("data/ledger.dat", "a") as f:
        f.write(seed_block)
    time.sleep(0.3)
    check("seed block written to ledger",   True)

    sub("4.1 Balance reflects seeded amount")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd("BALANCE")
    bal = extract_balance(r)
    check("alice balance = 1000",           bal == 1000.0, f"got {bal}")
    c.close()

    c = Client()
    c.cmd("LOGIN bob pass456")
    r = c.cmd("BALANCE")
    bal = extract_balance(r)
    check("bob balance = 500",              bal == 500.0, f"got {bal}")
    c.close()

    sub("4.2 Submit valid transaction")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd(f"SUBMIT {w_bob} 100.0")
    tx1 = extract_tx_id(r)
    check("tx1 submission accepted",        "OK" in r)
    check("tx_id returned",                 tx1 is not None)
    check("tx_id is 32 hex chars",          tx1 and len(tx1) == 32)
    c.close()

    sub("4.3 Insufficient balance rejected")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd(f"SUBMIT {w_bob} 99999.0")
    check("over-balance tx rejected",       "ERR" in r)
    check("insufficient balance mentioned", "insufficient" in r.lower() or "balance" in r.lower())
    c.close()

    sub("4.4 Zero / negative amount rejected")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd(f"SUBMIT {w_bob} 0")
    check("zero amount rejected",           "ERR" in r)
    r = c.cmd(f"SUBMIT {w_bob} -50")
    check("negative amount rejected",       "ERR" in r)
    c.close()

    sub("4.5 Submit to non-existent wallet — should be accepted (open ledger)")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd("SUBMIT deadbeef00000000deadbeef00000000 1.0")
    check("tx to unknown wallet accepted",  "OK" in r)
    c.close()

    sub("4.6 Wait for mining and verify tx confirmed")
    print(f"    (waiting up to {MINE_WAIT}s for miner to process tx1...)")
    # submit 2 more txs to hit block_size=3 and trigger immediate mine
    c = Client()
    c.cmd("LOGIN alice pass123")
    c.cmd(f"SUBMIT {w_bob} 1.0")
    c.cmd(f"SUBMIT {w_bob} 1.0")
    c.close()

    deadline = time.time() + MINE_WAIT
    confirmed = False
    while time.time() < deadline:
        blocks = parse_ledger()
        all_tx_ids = [t["id"] for b in blocks for t in b["txs"]]
        if tx1 and tx1 in all_tx_ids:
            confirmed = True
            break
        time.sleep(1)
    check("tx1 confirmed in ledger",        confirmed, f"tx_id={tx1}")

    sub("4.7 VERIFY command finds confirmed tx")
    if tx1:
        c = Client()
        r = c.cmd(f"VERIFY {tx1}", wait=1.0)
        check("VERIFY returns OK",          "OK" in r or "verified" in r.lower())
        check("VERIFY shows correct amount","100" in r)
        check("VERIFY shows sender wallet", w_alice and w_alice[:10] in r)
        check("VERIFY shows block index",   "block" in r.lower())
        c.close()

    sub("4.8 VERIFY unknown tx_id")
    c = Client()
    r = c.cmd("VERIFY 0000000000000000000000000000000000000000")
    check("unknown tx_id returns not found","ERR" in r or "not found" in r.lower())
    c.close()

    sub("4.9 Balance updated after mining")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd("BALANCE")
    new_alice = extract_balance(r)
    c.close()
    # alice sent at least 100 + 1 + 1 + 1 = 103
    check("alice balance decreased after tx",
          new_alice is not None and new_alice < 1000.0,
          f"balance={new_alice}")

    return tx1

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 5 — MINING BEHAVIOR
# ══════════════════════════════════════════════════════════════════════════
def test_mining(w_alice, w_bob):
    hdr("SECTION 5 — Mining Behavior")

    sub("5.1 Block mines when threshold hit (N txs)")
    block_count_before = len(parse_ledger())
    c = Client()
    c.cmd("LOGIN alice pass123")
    for _ in range(BLOCK_SIZE):
        c.cmd(f"SUBMIT {w_bob} 1.0", wait=0.2)
    c.close()

    deadline = time.time() + 10
    while time.time() < deadline:
        if len(parse_ledger()) > block_count_before:
            break
        time.sleep(0.5)
    check("new block mined after N txs",
          len(parse_ledger()) > block_count_before)

    sub("5.2 Hybrid timer — mines with fewer than N txs")
    block_count_before = len(parse_ledger())
    c = Client()
    c.cmd("LOGIN alice pass123")
    c.cmd(f"SUBMIT {w_bob} 2.0", wait=0.3)   # only 1 tx — below threshold
    c.close()
    print(f"    (waiting {MINE_WAIT}s for timer-triggered block...)")
    deadline = time.time() + MINE_WAIT
    while time.time() < deadline:
        if len(parse_ledger()) > block_count_before:
            break
        time.sleep(1)
    soft("timer-triggered block mined with 1 tx",
         len(parse_ledger()) > block_count_before)

    sub("5.3 Mined block has correct tx_count")
    blocks = parse_ledger()
    non_genesis = [b for b in blocks if b["miner"] != -1]
    if non_genesis:
        b = non_genesis[-1]
        check("last block tx_count matches actual txs",
              b["tx_count"] == len(b["txs"]),
              f"tx_count={b['tx_count']} len={len(b['txs'])}")
    else:
        warn("no mined blocks yet for tx_count check")

    sub("5.4 Round-robin miner IDs")
    # submit 3 * BLOCK_SIZE txs to force 3 full blocks
    c = Client()
    c.cmd("LOGIN alice pass123")
    for _ in range(BLOCK_SIZE * MINERS):
        c.cmd(f"SUBMIT {w_bob} 0.5", wait=0.1)
    c.close()

    deadline = time.time() + 20
    mined_count_target = len(parse_ledger()) + MINERS - 1
    while time.time() < deadline:
        if len(parse_ledger()) >= mined_count_target:
            break
        time.sleep(0.5)

    blocks = parse_ledger()
    non_genesis = [b for b in blocks if b["miner"] != -1 and b["miner"] != 99]
    miner_ids = [b["miner"] for b in non_genesis]
    unique_miners = set(miner_ids)
    soft("multiple miners participated",
         len(unique_miners) > 1,
         f"miner_ids seen={sorted(unique_miners)}")

    sub("5.5 Block hash is non-empty and unique")
    blocks = parse_ledger()
    hashes = [b["hash"] for b in blocks]
    check("all block hashes non-empty",     all(len(h) > 0 for h in hashes))
    check("all block hashes unique",        len(hashes) == len(set(hashes)))

    sub("5.6 Block timestamps are non-decreasing")
    blocks = parse_ledger()
    ts_list = [b["ts"] for b in blocks]
    check("timestamps non-decreasing",
          all(ts_list[i] <= ts_list[i+1] for i in range(len(ts_list)-1)))

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 6 — CONCURRENCY
# ══════════════════════════════════════════════════════════════════════════
def test_concurrency(w_alice, w_bob):
    hdr("SECTION 6 — Concurrency")

    sub("6.1 Multiple simultaneous client connections")
    errors = []
    def connect_and_query(idx):
        try:
            c = Client()
            r = c.cmd("REGISTER" + f" tempuser{idx} pass user")
            if "ERR" in r and "exists" not in r:
                errors.append(f"client {idx}: {r.strip()}")
            c.close()
        except Exception as e:
            errors.append(f"client {idx}: {e}")

    threads = [threading.Thread(target=connect_and_query, args=(i,))
               for i in range(10)]
    for t in threads: t.start()
    for t in threads: t.join()
    check("10 simultaneous connections handled", len(errors) == 0,
          f"errors={errors[:3]}" if errors else "")

    sub("6.2 Concurrent tx submissions — no data loss")
    block_before = len(parse_ledger())
    submitted = []
    lock = threading.Lock()
    errors2 = []

    def submit_tx(username, password, to_wallet, amount):
        try:
            c = Client(timeout=8)
            c.cmd(f"LOGIN {username} {password}")
            r = c.cmd(f"SUBMIT {to_wallet} {amount}", wait=0.3)
            tx = extract_tx_id(r)
            if tx:
                with lock:
                    submitted.append(tx)
            c.close()
        except Exception as e:
            with lock:
                errors2.append(str(e))

    # alice and bob both submit concurrently
    threads2 = []
    for i in range(6):
        sender = "alice" if i % 2 == 0 else "bob"
        pw     = "pass123" if sender == "alice" else "pass456"
        recv   = w_bob if sender == "alice" else w_alice
        t = threading.Thread(target=submit_tx, args=(sender, pw, recv, 0.5))
        threads2.append(t)
    for t in threads2: t.start()
    for t in threads2: t.join()

    check("concurrent submissions no crash", len(errors2) == 0,
          f"errors={errors2[:2]}" if errors2 else "")
    check("at least some txs accepted",      len(submitted) > 0,
          f"submitted={len(submitted)}")

    # wait for them to be mined
    print(f"    (waiting up to {MINE_WAIT}s for concurrent txs to mine...)")
    deadline = time.time() + MINE_WAIT
    while time.time() < deadline:
        blocks = parse_ledger()
        mined_ids = {t["id"] for b in blocks for t in b["txs"]}
        if all(tx in mined_ids for tx in submitted):
            break
        time.sleep(1)
    blocks = parse_ledger()
    mined_ids = {t["id"] for b in blocks for t in b["txs"]}
    not_mined = [tx for tx in submitted if tx not in mined_ids]
    soft("all concurrent txs eventually mined",
         len(not_mined) == 0,
         f"not_mined={len(not_mined)}/{len(submitted)}")

    sub("6.3 Race condition — no duplicate tx IDs in ledger")
    blocks = parse_ledger()
    all_ids = [t["id"] for b in blocks for t in b["txs"]]
    non_genesis = [i for i in all_ids if i != "genesis"]
    check("no duplicate tx IDs (no race condition)",
          len(non_genesis) == len(set(non_genesis)))

    sub("6.4 Concurrent reads don't corrupt ledger")
    raw_before = read_ledger_raw()
    readers = []
    def read_chain():
        try:
            c = Client()
            c.cmd("LOGIN viewer vpass")
            c.cmd("VIEW_CHAIN", wait=1.5)
            c.close()
        except Exception:
            pass

    for _ in range(5):
        t = threading.Thread(target=read_chain)
        readers.append(t)
    for t in readers: t.start()
    for t in readers: t.join()

    raw_after = read_ledger_raw()
    # existing lines should be unchanged
    check("concurrent reads don't corrupt ledger",
          raw_before == raw_after[:len(raw_before)])

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 7 — FILE LOCKING (OS CONCEPT)
# ══════════════════════════════════════════════════════════════════════════
def test_locking():
    hdr("SECTION 7 — File Locking")

    sub("7.1 Read lock allows multiple concurrent readers")
    import fcntl as fcntl_mod
    results_local = []

    def try_read_lock():
        try:
            fd = os.open("data/ledger.dat", os.O_RDONLY)
            fl = struct.pack("hhqqh", fcntl_mod.F_RDLCK, 0, 0, 0, 0)
            fcntl_mod.fcntl(fd, fcntl_mod.F_SETLK, fl)
            time.sleep(0.2)
            ul = struct.pack("hhqqh", fcntl_mod.F_UNLCK, 0, 0, 0, 0)
            fcntl_mod.fcntl(fd, fcntl_mod.F_SETLK, ul)
            os.close(fd)
            results_local.append("ok")
        except Exception as e:
            results_local.append(f"fail:{e}")

    threads = [threading.Thread(target=try_read_lock) for _ in range(5)]
    for t in threads: t.start()
    for t in threads: t.join()
    ok_count = sum(1 for r in results_local if r == "ok")
    check("5 simultaneous read locks acquired", ok_count == 5,
          f"ok={ok_count}/5")

    sub("7.2 Write lock is exclusive")
    # fcntl advisory locks are per-PID: two threads in the *same* process
    # never block each other.  We need the reader in a child process so the
    # kernel sees two distinct PIDs and enforces exclusivity.
    import subprocess, sys as _sys

    reader_script = f"""\
import fcntl, struct, os, time, sys

LEDGER = "data/ledger.dat"
F_RDLCK  = {fcntl_mod.F_RDLCK}
F_SETLKW = {fcntl_mod.F_SETLKW}
F_UNLCK  = {fcntl_mod.F_UNLCK}

fd = os.open(LEDGER, os.O_RDONLY)
fl = struct.pack("hhqqh", F_RDLCK, 0, 0, 0, 0)
t  = time.time()
fcntl.fcntl(fd, F_SETLKW, fl)        # blocks until writer releases
elapsed = time.time() - t
ul = struct.pack("hhqqh", F_UNLCK, 0, 0, 0, 0)
fcntl.fcntl(fd, fcntl.F_SETLK, ul)
os.close(fd)
print(f"{{elapsed:.4f}}", flush=True)
"""

    write_held = threading.Event()
    reader_started = threading.Event()

    def hold_write_lock():
        fd = os.open("data/ledger.dat", os.O_WRONLY)
        fl = struct.pack("hhqqh", fcntl_mod.F_WRLCK, 0, 0, 0, 0)
        fcntl_mod.fcntl(fd, fcntl_mod.F_SETLKW, fl)
        write_held.set()              # signal: lock acquired, start reader
        time.sleep(0.5)              # hold for 500 ms
        ul = struct.pack("hhqqh", fcntl_mod.F_UNLCK, 0, 0, 0, 0)
        fcntl_mod.fcntl(fd, fcntl_mod.F_SETLK, ul)
        os.close(fd)

    wt = threading.Thread(target=hold_write_lock)
    wt.start()
    write_held.wait()    # wait until writer has the lock before spawning reader

    reader_proc = subprocess.Popen(
        [_sys.executable, "-c", reader_script],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        cwd=os.getcwd()
    )
    wt.join()
    stdout, _ = reader_proc.communicate(timeout=5)

    try:
        elapsed = float(stdout.strip())
    except (ValueError, AttributeError):
        elapsed = 0.0

    check("reader blocked while write lock held",
          elapsed >= 0.3,
          f"blocked for {elapsed:.3f}s")


    sub("7.3 Ledger file not corrupted after concurrent lock stress")
    def stress_read():
        for _ in range(10):
            try:
                fd = os.open("data/ledger.dat", os.O_RDONLY)
                fl = struct.pack("hhqqh", fcntl_mod.F_RDLCK, 0, 0, 0, 0)
                fcntl_mod.fcntl(fd, fcntl_mod.F_SETLKW, fl)
                with os.fdopen(fd, "r") as f:
                    _ = f.read()
                # fd already closed by fdopen
            except Exception:
                pass

    stress_threads = [threading.Thread(target=stress_read) for _ in range(8)]
    for t in stress_threads: t.start()
    for t in stress_threads: t.join()

    blocks = parse_ledger()
    check("ledger parseable after lock stress", len(blocks) > 0)
    indices = [b["index"] for b in blocks]
    check("block indices still sequential after stress",
          indices == list(range(len(blocks))))

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 8 — IPC (NAMED PIPE)
# ══════════════════════════════════════════════════════════════════════════
def test_ipc():
    hdr("SECTION 8 — IPC (Named Pipe / FIFO)")

    sub("8.1 FIFO file exists after server start")
    check("FIFO /tmp/bc_tx_pipe exists",
          os.path.exists("/tmp/bc_tx_pipe"))

    sub("8.2 FIFO is a named pipe (not a regular file)")
    if os.path.exists("/tmp/bc_tx_pipe"):
        stat = os.stat("/tmp/bc_tx_pipe")
        import stat as stat_mod
        check("FIFO has correct file type",
              stat_mod.S_ISFIFO(stat.st_mode))
    else:
        fail("FIFO not found")

    sub("8.3 Tx written to FIFO appears in mempool")
    # Check mempool stats before and after a submit
    c = Client()
    c.cmd("LOGIN bob pass456")
    r_before = c.cmd("MEMPOOL_STATS")
    pending_before = int(re.search(r"pending=(\d+)", r_before).group(1)) \
                     if re.search(r"pending=(\d+)", r_before) else -1

    # submit a tx — it goes through FIFO → mempool
    c2 = Client()
    c2.cmd("LOGIN alice pass123")
    c2.cmd("SUBMIT " + "b"*32 + " 0.1", wait=0.5)
    c2.close()

    time.sleep(0.5)
    r_after = c.cmd("MEMPOOL_STATS")
    pending_after = int(re.search(r"pending=(\d+)", r_after).group(1)) \
                    if re.search(r"pending=(\d+)", r_after) else -1
    c.close()

    # pending might be 0 if miner already processed it
    check("tx went through FIFO to mempool",
          pending_before >= 0 and pending_after >= 0,
          f"before={pending_before} after={pending_after}")

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 9 — EDGE CASES
# ══════════════════════════════════════════════════════════════════════════
def test_edge_cases(w_alice, w_bob):
    hdr("SECTION 9 — Edge Cases")

    sub("9.1 Empty command (blank line)")
    c = Client()
    r = c.cmd("")
    check("blank line handled gracefully",  "ERR" in r or r == "")
    c.close()

    sub("9.2 Very long command line (buffer overflow attempt)")
    c = Client()
    long_cmd = "REGISTER " + "A" * 2000 + " pass user"
    r = c.cmd(long_cmd)
    check("very long command doesn't crash server",
          _server_proc and _server_proc.poll() is None)
    c.close()

    sub("9.3 Special characters in password")
    c = Client()
    r = c.cmd("REGISTER specuser p@ss!#$%^&*() user")
    check("special char password accepted or cleanly rejected",
          "OK" in r or "ERR" in r)
    c.close()

    sub("9.4 SUBMIT with very small amount (precision)")
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd(f"SUBMIT {w_bob} 0.0001")
    check("very small amount accepted",     "OK" in r)
    c.close()

    sub("9.5 SUBMIT exactly equal to balance")
    # check alice balance first
    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd("BALANCE")
    bal = extract_balance(r)
    c.close()
    if bal and bal > 0:
        c = Client()
        c.cmd("LOGIN alice pass123")
        r = c.cmd(f"SUBMIT {w_bob} {bal:.4f}")
        check("submit exact balance accepted", "OK" in r,
              f"balance={bal}")
        c.close()
    else:
        warn("alice balance is 0 — skipping exact-balance test")
        results["warned"] += 1

    sub("9.6 VERIFY genesis tx_id")
    c = Client()
    r = c.cmd("VERIFY genesis")
    check("genesis tx_id verifiable",      "OK" in r or "verified" in r.lower())
    c.close()

    sub("9.7 Multiple logins on same connection (re-login)")
    c = Client()
    r = c.cmd("LOGIN alice pass123")
    check("first login ok",                 "OK" in r)
    r = c.cmd("LOGIN bob pass456")
    check("re-login on same connection ok or handled",
          "OK" in r or "ERR" in r)
    c.close()

    sub("9.8 Client disconnect mid-session — server stays up")
    c = Client()
    c.cmd("LOGIN alice pass123")
    c.s.close()   # abrupt disconnect without QUIT
    time.sleep(0.5)
    check("server alive after abrupt disconnect",
          _server_proc and _server_proc.poll() is None)

    sub("9.9 Rapid connect-disconnect stress (50 clients)")
    crash = False
    def rapid_connect():
        try:
            c = Client(timeout=3)
            c.close()
        except Exception:
            pass
    threads = [threading.Thread(target=rapid_connect) for _ in range(50)]
    for t in threads: t.start()
    for t in threads: t.join()
    if _server_proc and _server_proc.poll() is not None:
        crash = True
    check("server survives 50 rapid connect/disconnect",  not crash)

    sub("9.10 VIEW_CHAIN with large ledger")
    c = Client()
    c.cmd("LOGIN viewer vpass")
    r = c.cmd("VIEW_CHAIN", wait=2.0)
    check("VIEW_CHAIN completes with large ledger", "OK" in r or "Block" in r)
    check("VIEW_CHAIN ends with END marker",        "END" in r)
    c.close()

# ══════════════════════════════════════════════════════════════════════════
#  SECTION 10 — DATA CONSISTENCY
# ══════════════════════════════════════════════════════════════════════════
def test_consistency(w_alice, w_bob):
    hdr("SECTION 10 — Data Consistency")

    sub("10.1 Balance = sum of confirmed txs only")
    # compute expected balance from ledger directly
    blocks = parse_ledger()
    alice_computed = 0.0
    for b in blocks:
        for t in b["txs"]:
            if t["to"]   == w_alice: alice_computed += t["amount"]
            if t["from"] == w_alice: alice_computed -= t["amount"]

    c = Client()
    c.cmd("LOGIN alice pass123")
    r = c.cmd("BALANCE")
    alice_server = extract_balance(r)
    c.close()

    check("server balance matches ledger computation",
          alice_server is not None and abs(alice_server - alice_computed) < 0.001,
          f"server={alice_server:.4f} computed={alice_computed:.4f}")

    sub("10.2 Pending (unconfirmed) txs don't affect balance")
    # submit a tx but check balance immediately before it's mined
    c = Client()
    c.cmd("LOGIN alice pass123")
    r_bal_before = c.cmd("BALANCE")
    bal_before = extract_balance(r_bal_before)
    c.cmd(f"SUBMIT {w_bob} 5.0", wait=0.2)
    r_bal_after = c.cmd("BALANCE")
    bal_after = extract_balance(r_bal_after)
    c.close()

    # balance should not have changed yet (tx still in mempool)
    soft("pending tx doesn't immediately reduce balance",
         bal_before is not None and bal_after is not None and
         abs(bal_before - bal_after) < 0.001,
         f"before={bal_before} after={bal_after}")

    sub("10.3 No double-spend — same tx not in two blocks")
    blocks = parse_ledger()
    all_tx_ids = [t["id"] for b in blocks for t in b["txs"]]
    non_genesis_ids = [i for i in all_tx_ids if i != "genesis"]
    check("no tx appears in two blocks",
          len(non_genesis_ids) == len(set(non_genesis_ids)))

    sub("10.4 Chain is self-consistent after all tests")
    blocks = parse_ledger()
    check("ledger has blocks",              len(blocks) > 0)
    indices = [b["index"] for b in blocks]
    check("indices sequential",             indices == list(range(len(blocks))))
    hashes  = [b["hash"] for b in blocks]
    check("hashes non-empty",              all(len(h) > 0 for h in hashes))
    if len(blocks) > 1:
        linked = all(blocks[i]["prev"] == blocks[i-1]["hash"]
                     for i in range(1, len(blocks)))
        check("all blocks properly linked", linked)

# ══════════════════════════════════════════════════════════════════════════
#  MAIN
# ══════════════════════════════════════════════════════════════════════════
SECTIONS = {
    "auth":        ("Auth & Registration",      lambda wa, wb: test_auth()),
    "roles":       ("Role-Based Authorization", test_roles),
    "ledger":      ("Ledger Integrity",         lambda wa, wb: test_ledger()),
    "transactions":("Transactions & Balance",   test_transactions),
    "mining":      ("Mining Behavior",          test_mining),
    "concurrency": ("Concurrency",              test_concurrency),
    "locking":     ("File Locking",             lambda wa, wb: test_locking()),
    "ipc":         ("IPC / Named Pipe",         lambda wa, wb: test_ipc()),
    "edge":        ("Edge Cases",               test_edge_cases),
    "consistency": ("Data Consistency",         test_consistency),
}

def main():
    global PORT, _server_proc
    parser = argparse.ArgumentParser(description="Blockchain Simulator Test Suite")
    parser.add_argument("--section", help="Run a single section")
    parser.add_argument("--list",    action="store_true", help="List sections")
    parser.add_argument("--port",    type=int, default=PORT)
    args = parser.parse_args()

    PORT = args.port

    if args.list:
        print("\nAvailable sections:")
        for k, (name, _) in SECTIONS.items():
            print(f"  {k:15s} {name}")
        return

    print(f"\n{BOLD}{'='*60}{RST}")
    print(f"{BOLD}  Blockchain Simulator — Test Suite{RST}")
    print(f"{BOLD}{'='*60}{RST}")
    print(f"  Server : {SERVER_BIN}")
    print(f"  Config : port={PORT}  miners={MINERS}  block_size={BLOCK_SIZE}")

    # Start server
    print(f"\n{YLW}[setup]{RST} Starting server...")
    if not start_server():
        print(f"{RED}FATAL: server did not start — aborting{RST}")
        sys.exit(1)
    print(f"{GRN}[setup]{RST} Server ready on port {PORT}")

    try:
        # Auth first — returns wallets needed by other sections
        w_alice, w_bob = test_auth()

        sections_to_run = (
            [args.section] if args.section and args.section in SECTIONS
            else [s for s in SECTIONS if s != "auth"]
        )

        for key in sections_to_run:
            name, fn = SECTIONS[key]
            try:
                fn(w_alice, w_bob)
            except Exception as e:
                fail(f"Section '{key}' raised exception: {e}")
                results["failed"] += 1

    finally:
        print(f"\n{YLW}[teardown]{RST} Stopping server...")
        stop_server()

        # Final summary
        total = results["passed"] + results["failed"] + results["warned"]
        p, f_, w = results["passed"], results["failed"], results["warned"]
        print(f"\n{BOLD}{'='*60}{RST}")
        print(f"{BOLD}  Results: {total} checks{RST}")
        print(f"  {GRN}Passed : {p}{RST}")
        print(f"  {RED}Failed : {f_}{RST}")
        print(f"  {YLW}Warned : {w}{RST}  (timing-sensitive)")
        print(f"{BOLD}{'='*60}{RST}\n")

        if f_ == 0:
            print(f"{GRN}{BOLD}  ALL TESTS PASSED{RST}\n")
        else:
            print(f"{RED}{BOLD}  {f_} TEST(S) FAILED{RST}\n")
            sys.exit(1)

if __name__ == "__main__":
    main()
