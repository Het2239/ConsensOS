CC      = gcc
CFLAGS  = -Wall -Wextra -pthread -I server/
LDFLAGS = -pthread

# ── Source files ───────────────────────────────────────────────────────────
SERVER_SRCS = server/server.c  \
              server/auth.c    \
              server/mempool.c \
              server/miner.c   \
              server/ledger.c  \
              server/handler.c \
              server/hash.c

CLIENT_SRCS = client/client.c

# ── Object files (compiled into build/) ────────────────────────────────────
SERVER_OBJS = $(patsubst %.c, build/%.o, $(SERVER_SRCS))
CLIENT_OBJS = $(patsubst %.c, build/%.o, $(CLIENT_SRCS))

# ── Targets ────────────────────────────────────────────────────────────────
.PHONY: all clean rebuild run-server run-client test

all: server/server client/client

# ── Binaries ───────────────────────────────────────────────────────────────
server/server: $(SERVER_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^
	@echo "[make] server built  →  $@"

client/client: $(CLIENT_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^
	@echo "[make] client built  →  $@"

# ── Generic rule: compile any .c under server/ or client/ into build/ ──────
build/server/%.o: server/%.c | build/server
	$(CC) $(CFLAGS) -c -o $@ $<

build/client/%.o: client/%.c | build/client
	$(CC) $(CFLAGS) -c -o $@ $<

# ── Create build directories automatically ─────────────────────────────────
build/server:
	@mkdir -p build/server

build/client:
	@mkdir -p build/client

# ── Convenience targets ────────────────────────────────────────────────────
rebuild: clean all

# default: port=8891, miners=3, block_size=3, difficulty=2
run-server: server/server
	@mkdir -p data
	./server/server 8891 3 3 2

run-client: client/client
	./client/client 127.0.0.1 8891

test: all
	python3 test_suite.py

clean:
	@rm -rf build/
	@rm -f  server/server client/client
	@rm -f  data/ledger.dat data/users.dat
	@rm -f  /tmp/bc_tx_pipe
	@echo "[make] cleaned"
