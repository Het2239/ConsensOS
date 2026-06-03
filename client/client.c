#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define RBUF 4096

static int  sock_fd;
static char logged_role[16]    = {0};
static char logged_wallet[128] = {0};
static int  logged_in          = 0;

/* -- send a line to server ───────────────────────────── */
static void send_cmd(const char *cmd)
{
    write(sock_fd, cmd, strlen(cmd));
    write(sock_fd, "\n", 1);
}

/* -- read lines from server until a sentinel ─────────── */
static void recv_print(void)
{
    char buf[RBUF];
    while (1) {
        memset(buf, 0, sizeof(buf));
        ssize_t n = read(sock_fd, buf, sizeof(buf) - 1);
        if (n <= 0) { printf("[disconnected]\n"); exit(0); }
        printf("%s", buf);

        if (strstr(buf, "END\n") ||
            (strncmp(buf, "OK",  2) != 0 &&
             strncmp(buf, "ERR", 3) != 0))
            break;
        if (strncmp(buf, "OK chain",      8)  == 0) continue;
        if (strncmp(buf, "OK tx verified",14)  == 0) continue;
        if (strncmp(buf, "OK verifying",  12)  == 0) continue;
        break;
    }
}

/* ============================================================
   check_notifications() — non-blocking drain of server-pushed
   messages.  Called before every menu display.
   Uses select() with zero timeout (I/O multiplexing).

   The server sends "NOTIFY tx_id=<id> elapsed=<s> block=#<n>"
   when a miner commits a block containing the client's tx.
   ============================================================ */
static void check_notifications(void)
{
    while (1) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_fd, &rfds);
        struct timeval tv = {0, 0};   /* non-blocking poll */

        int ret = select(sock_fd + 1, &rfds, NULL, NULL, &tv);
        if (ret <= 0) break;          /* nothing available  */

        char buf[RBUF];
        memset(buf, 0, sizeof(buf));
        ssize_t n = read(sock_fd, buf, sizeof(buf) - 1);
        if (n <= 0) { printf("[disconnected]\n"); exit(0); }

        if (strncmp(buf, "NOTIFY", 6) == 0) {
            /* parse fields from "NOTIFY tx_id=<id> elapsed=<f> block=#<i>" */
            char   tx_id[128] = {0};
            double elapsed    = 0.0;
            int    block_idx  = -1;
            sscanf(buf, "NOTIFY tx_id=%127s elapsed=%lf block=#%d",
                   tx_id, &elapsed, &block_idx);

            printf("\n");
            printf("  +--------------------------------------------------+\n");
            printf("  |  *** TRANSACTION CONFIRMED! ***                  |\n");
            printf("  +--------------------------------------------------+\n");
            printf("  |  tx_id  : %.48s  |\n", tx_id);
            printf("  |  block  : #%-44d |\n", block_idx);
            printf("  |  time   : %.2f seconds from submission%*s|\n",
                   elapsed, (int)(18 - (elapsed >= 10 ? 5 : 4)), " ");
            printf("  +--------------------------------------------------+\n\n");
        } else {
            /* generic server message */
            printf("\n[server notification]\n%s\n", buf);
        }
    }
}

/* -- menus ───────────────────────────────────────────── */
static void print_menu(void)
{
    printf("\n==============================\n");
    printf("   Blockchain Simulator\n");
    printf("==============================\n");

    if (!logged_in) {
        printf("  1. Register\n");
        printf("  2. Login\n");
        printf("  5. View blockchain\n");
        printf("  6. Verify transaction by ID\n");
        printf("  0. Exit\n");
    } else {
        printf("  Logged in : %s  [%s]\n", logged_role,
               strcmp(logged_role, "guest") == 0 ? "no wallet" : "has wallet");
        printf("  Wallet    : %s\n", logged_wallet);
        printf("------------------------------\n");
        printf("  3. Send coins (enter wallet address)\n");
        printf("  4. View my balance\n");
        printf("  5. View blockchain\n");
        printf("  6. Verify transaction by ID\n");
        printf("  7. Lookup wallet by username\n");
        printf("  8. Verify Merkle inclusion proof\n");
        printf("  9. Logout\n");
        if (strcmp(logged_role, "miner") == 0)
            printf("  M. View mempool stats\n");
        if (strcmp(logged_role, "user")  == 0 ||
            strcmp(logged_role, "miner") == 0)
            printf("  F. Faucet (claim %.0f testnet coins)\n", (double)100.0);
        printf("  0. Exit\n");
    }
    printf("==============================\n");
    printf("Choice: ");
    fflush(stdout);
}

static void do_register(void)
{
    char username[64], password[64], role[16];
    printf("Username  : "); scanf("%63s", username);
    printf("Password  : "); scanf("%63s", password);
    printf("Role (guest/user/miner): "); scanf("%15s", role);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "REGISTER %s %s %s", username, password, role);
    send_cmd(cmd);
    recv_print();
}

static void do_login(void)
{
    char username[64], password[64];
    printf("Username : "); scanf("%63s", username);
    printf("Password : "); scanf("%63s", password);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "LOGIN %s %s", username, password);
    send_cmd(cmd);

    char resp[RBUF];
    memset(resp, 0, sizeof(resp));
    read(sock_fd, resp, sizeof(resp) - 1);
    printf("%s", resp);

    if (strncmp(resp, "OK", 2) == 0) {
        logged_in = 1;
        char *rp = strstr(resp, "role=");
        char *wp = strstr(resp, "wallet=");
        if (rp) sscanf(rp, "role=%15s",   logged_role);
        if (wp) sscanf(wp, "wallet=%127s", logged_wallet);
    }
}

static void do_submit(void)
{
    char to_wallet[128];
    double amount;
    printf("To wallet : "); scanf("%127s", to_wallet);
    printf("Amount    : "); scanf("%lf",   &amount);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "SUBMIT %s %.6f", to_wallet, amount);
    send_cmd(cmd);

    /* -- read server's immediate ACK ------------------------- */
    char resp[RBUF];
    memset(resp, 0, sizeof(resp));
    ssize_t n = read(sock_fd, resp, sizeof(resp) - 1);
    if (n <= 0) { printf("[disconnected]\n"); exit(0); }
    printf("%s", resp);

    /* rejected outright — nothing more to wait for */
    if (strncmp(resp, "ERR", 3) == 0)
        return;

    /* -- Live status ticker: block until NOTIFY or timeout --- */
    printf("\n");
    printf("  +--------------------------------------------------+\n");
    printf("  |  Transaction submitted — waiting for miners...  |\n");
    printf("  +--------------------------------------------------+\n");

    const int TIMEOUT_S = 120;
    int elapsed = 0;

    while (elapsed < TIMEOUT_S) {
        /* phase message changes as time progresses */
        const char *phase;
        if      (elapsed <  3) phase = "Queued in mempool                  ";
        else if (elapsed < 10) phase = "Miner picked up your transaction   ";
        else if (elapsed < 30) phase = "PoW nonce search in progress...    ";
        else                   phase = "Mining (difficulty may be high)    ";

        printf("\r  ⏳  %3ds  |  %s", elapsed, phase);
        fflush(stdout);

        /* select with 1-second timeout — wakes immediately on NOTIFY */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_fd, &rfds);
        struct timeval tv = {1, 0};
        int ret = select(sock_fd + 1, &rfds, NULL, NULL, &tv);

        if (ret > 0) {
            /* server pushed a message — read it */
            char buf[RBUF];
            memset(buf, 0, sizeof(buf));
            ssize_t nb = read(sock_fd, buf, sizeof(buf) - 1);
            if (nb <= 0) { printf("\n[disconnected]\n"); exit(0); }

            if (strncmp(buf, "NOTIFY", 6) == 0) {
                /* parse: NOTIFY tx_id=<id> elapsed=<f> block=#<n> */
                char   tx_id[128] = {0};
                double el         = 0.0;
                int    blk        = -1;
                sscanf(buf, "NOTIFY tx_id=%127s elapsed=%lf block=#%d",
                       tx_id, &el, &blk);

                printf("\r");   /* clear the ticker line */
                printf("  +--------------------------------------------------+\n");
                printf("  |         *** TRANSACTION CONFIRMED! ***           |\n");
                printf("  +--------------------------------------------------+\n");
                printf("  |  tx_id  : %.32s  |\n", tx_id);
                printf("  |  block  : #%-44d |\n", blk);
                printf("  |  time   : %-43.2fs |\n", el);
                printf("  |  to     : %.32s  |\n", to_wallet);
                printf("  |  amount : %-43.6f |\n", amount);
                printf("  +--------------------------------------------------+\n\n");
            } else {
                /* unexpected server message — print as-is */
                printf("\n  [server] %s\n", buf);
            }
            return;
        }

        /* select timed out for this second — increment and loop */
        elapsed++;
    }

    /* timed out */
    printf("\n\n");
    printf("  +--------------------------------------------------+\n");
    printf("  |  ✗ No confirmation received in %3ds             |\n",
           TIMEOUT_S);
    printf("  |  Your transaction may still be pending.         |\n");
    printf("  |  Use option 6 (Verify transaction) to check.   |\n");
    printf("  +--------------------------------------------------+\n\n");
}


static void do_balance(void)
{
    send_cmd("BALANCE");
    recv_print();
}

static void do_faucet(void)
{
    send_cmd("FAUCET");
    recv_print();
}

static void do_view_chain(void)
{
    send_cmd("VIEW_CHAIN");
    char buf[RBUF];
    while (1) {
        memset(buf, 0, sizeof(buf));
        ssize_t n = read(sock_fd, buf, sizeof(buf) - 1);
        if (n <= 0) break;
        printf("%s", buf);
        if (strstr(buf, "\nEND\n") || strcmp(buf, "END\n") == 0) break;
    }
}

static void do_verify(void)
{
    char tx_id[128];
    printf("Transaction ID: "); scanf("%127s", tx_id);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "VERIFY %s", tx_id);
    send_cmd(cmd);
    recv_print();
}

static void do_mempool_stats(void)
{
    send_cmd("MEMPOOL_STATS");
    recv_print();
}

/* lookup a user's wallet by username -- useful before submitting */
static void do_lookup(void)
{
    char username[64];
    printf("Username to look up: "); scanf("%63s", username);

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "LOOKUP %s", username);
    send_cmd(cmd);

    char resp[RBUF];
    memset(resp, 0, sizeof(resp));
    ssize_t n = read(sock_fd, resp, sizeof(resp) - 1);
    if (n <= 0) { printf("[disconnected]\n"); exit(0); }

    if (strncmp(resp, "OK wallet=", 10) == 0) {
        /* parse wallet= from response */
        char wallet[128] = {0};
        sscanf(resp + 3, "wallet=%127s", wallet);
        /* strip trailing spaces from sscanf */
        wallet[strcspn(wallet, " \t\n")] = '\0';
        printf("\n  Full wallet address of '%s':\n", username);
        printf("  %s\n", wallet);
        printf("\n  Copy the above address when sending coins.\n\n");
    } else {
        printf("%s", resp);
    }
}

static void do_verify_merkle(void)
{
    char tx_id[128];
    printf("Enter tx_id to verify: "); scanf("%127s", tx_id);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "VERIFY_MERKLE %s", tx_id);
    send_cmd(cmd);

    char resp[4096];
    memset(resp, 0, sizeof(resp));
    ssize_t n = read(sock_fd, resp, sizeof(resp) - 1);
    if (n <= 0) { printf("[disconnected]\n"); exit(0); }
    printf("%s", resp);
}

/* ══════════════════════════════════════════════════════
   main
   Usage: ./client <server_ip> <port>
   ══════════════════════════════════════════════════════ */
int main(int argc, char *argv[])
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <server_ip> <port>\n", argv[0]);
        return 1;
    }

    sock_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (sock_fd < 0) { perror("socket"); return 1; }

    struct sockaddr_in srv;
    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port   = htons(atoi(argv[2]));
    inet_pton(AF_INET, argv[1], &srv.sin_addr);

    if (connect(sock_fd, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
        perror("connect"); return 1;
    }

    /* print server welcome */
    char buf[RBUF];
    memset(buf, 0, sizeof(buf));
    read(sock_fd, buf, sizeof(buf) - 1);
    printf("%s", buf);

    int choice;
    char choice_str[8];
    while (1) {
        /* drain any push notifications before showing the menu */
        check_notifications();

        print_menu();

        /* read choice — may be digit or 'F' */
        if (scanf("%7s", choice_str) != 1) break;
        choice = atoi(choice_str);

        /* handle letter choices */
        if (choice_str[0] == 'f' || choice_str[0] == 'F') {
            if (logged_in &&
                (strcmp(logged_role, "user")  == 0 ||
                 strcmp(logged_role, "miner") == 0))
                do_faucet();
            continue;
        }
        if (choice_str[0] == 'm' || choice_str[0] == 'M') {
            if (logged_in && strcmp(logged_role, "miner") == 0)
                do_mempool_stats();
            continue;
        }

        switch (choice) {
            case 0:
                send_cmd("QUIT");
                recv_print();
                close(sock_fd);
                return 0;
            case 1: do_register();                          break;
            case 2: do_login();                             break;
            case 3: if (logged_in) do_submit();             break;
            case 4: if (logged_in) do_balance();            break;
            case 5:                do_view_chain();         break;
            case 6:                do_verify();             break;
            case 7: if (logged_in) do_lookup();             break;
            case 8:                do_verify_merkle();      break;
            case 9:
                logged_in = 0;
                memset(logged_role,   0, sizeof(logged_role));
                memset(logged_wallet, 0, sizeof(logged_wallet));
                printf("Logged out.\n");
                break;
            default: printf("Invalid choice.\n");
        }
    }

    close(sock_fd);
    return 0;
}
