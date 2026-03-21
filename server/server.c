/*
 * server.c — fservd: firmware/config file distribution server
 *
 * Usage: fservd -d <serve_dir> [-p <port>] [-v]
 *
 * Listens for TCP connections and serves files from <serve_dir>.
 * Supports full file transfer and delta transfer (only changed blocks).
 * Uses thread-per-connection with a bounded connection limit.
 *
 * Design assumptions:
 *   - Up to 20 concurrent test stations on a factory LAN
 *   - Files are firmware images / config files (64KB–4MB)
 *   - Trusted network, no encryption needed
 */

#include "protocol.h"
#include "handler.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define MAX_ACTIVE_CONNECTIONS 32
#define LISTEN_BACKLOG MAX_ACTIVE_CONNECTIONS
#define SHUTDOWN_WAIT_SEC 5
#define CLIENT_TIMEOUT_SEC 5   /* Idle receive timeout per connection */

/* Global state */
static volatile sig_atomic_t g_shutdown = 0;
static atomic_int active_connections = 0;

/* Thread argument — passed to each worker thread */
struct thread_arg {
    int         client_fd;
    const char  *serve_dir;
    char        client_addr[64];
};

/* ----------------------------------------------------------------
 * Signal handler: set shutdown flag on SIGINT / SIGTERM
 * ---------------------------------------------------------------- */
static void signal_handler(int sig)
{
    (void)sig;
    g_shutdown = 1;
}

static void install_signal_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Ignore SIGPIPE — handle write errors in send_all instead */
    signal(SIGPIPE, SIG_IGN);
}

/* ----------------------------------------------------------------
 * Worker thread: handle one client, then clean up
 * ---------------------------------------------------------------- */
static void *client_thread(void *arg)
{
    struct thread_arg *ta = (struct thread_arg *)arg;

    LOG_INFO("client connected: %s (active: %d)",
             ta->client_addr, atomic_load(&active_connections));

    handle_client(ta->client_fd, ta->serve_dir);

    close(ta->client_fd);
    atomic_fetch_sub(&active_connections, 1);

    LOG_INFO("client disconnected: %s (active: %d)",
             ta->client_addr, atomic_load(&active_connections));

    free(ta);
    return NULL;
}

/* ----------------------------------------------------------------
 * Usage
 * ---------------------------------------------------------------- */
static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s -d <serve_dir> [-p <port>] [-v]\n"
            "\n"
            "  -d DIR   Directory to serve files from (required)\n"
            "  -p PORT  Listen port (default: %d)\n"
            "  -v       Verbose logging\n",
            prog, DEFAULT_PORT);
}

/* ================================================================
 * Main
 * ================================================================ */
int main(int argc, char *argv[])
{
    const char *serve_dir = NULL;
    int port = DEFAULT_PORT;
    int opt;

    while ((opt = getopt(argc, argv, "d:p:vh")) != -1) {
        switch (opt) {
        case 'd':
            serve_dir = optarg;
            break;
        case 'p':
            port = atoi(optarg);
            if (port <= 0 || port > 65535) {
                fprintf(stderr, "Invalid port: %s\n", optarg);
                return 1;
            }
            break;
        case 'v':
            g_verbose = 1;
            break;
        case 'h':
        default:
            usage(argv[0]);
            return (opt == 'h') ? 0 : 1;
        }
    }

    if (!serve_dir) {
        fprintf(stderr, "Error: -d <serve_dir> is required\n");
        usage(argv[0]);
        return 1;
    }

    /* Verify serve_dir exists and is a directory */
    struct stat st;
    if (stat(serve_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Error: '%s' is not a valid directory\n", serve_dir);
        return 1;
    }

    /* Initialize CRC32 table */
    crc32_init();

    /* Install signal handlers */
    install_signal_handlers();

    /* Create listening socket */
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        LOG_ERR("socket: %s", strerror(errno));
        return 1;
    }

    int reuse = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons((uint16_t)port);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        LOG_ERR("bind: %s", strerror(errno));
        close(listen_fd);
        return 1;
    }

    if (listen(listen_fd, LISTEN_BACKLOG) < 0) {
        LOG_ERR("listen: %s", strerror(errno));
        close(listen_fd);
        return 1;
    }

    LOG_INFO("fservd listening on port %d, serving '%s'", port, serve_dir);

    /* Accept loop */
    struct pollfd pfd;
    pfd.fd = listen_fd;
    pfd.events = POLLIN;

    while (!g_shutdown) {
        int pret = poll(&pfd, 1, 1000);  /* 1 second timeout */
        if (pret < 0) {
            if (errno == EINTR)
                continue;
            LOG_ERR("poll: %s", strerror(errno));
            break;
        }
        if (pret == 0)
            continue;  /* Timeout — check g_shutdown and loop */

        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr,
                               &client_len);
        if (client_fd < 0) {
            if (errno == EINTR)
                continue;
            LOG_ERR("accept: %s", strerror(errno));
            continue;
        }

        /* Check connection limit */
        int current = atomic_load(&active_connections);
        if (current >= MAX_ACTIVE_CONNECTIONS) {
            LOG_WARN("max active connections (%d) reached, rejecting client",
                     MAX_ACTIVE_CONNECTIONS);
            send_error(client_fd, "server busy, try again later");
            close(client_fd);
            continue;
        }

        /* Set receive timeout so idle clients cannot pin threads forever */
        struct timeval tv = { .tv_sec = CLIENT_TIMEOUT_SEC, .tv_usec = 0 };
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        /* Prepare thread argument */
        struct thread_arg *ta = malloc(sizeof(*ta));
        if (!ta) {
            LOG_ERR("malloc failed for thread arg");
            close(client_fd);
            continue;
        }
        ta->client_fd = client_fd;
        ta->serve_dir = serve_dir;
        inet_ntop(AF_INET, &client_addr.sin_addr, ta->client_addr,
                  sizeof(ta->client_addr));

        atomic_fetch_add(&active_connections, 1);

        /* Spawn detached thread */
        pthread_t tid;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

        if (pthread_create(&tid, &attr, client_thread, ta) != 0) {
            LOG_ERR("pthread_create: %s", strerror(errno));
            atomic_fetch_sub(&active_connections, 1);
            close(client_fd);
            free(ta);
        }
        pthread_attr_destroy(&attr);
    }

    LOG_INFO("shutting down (waiting for %d active connections)...",
             atomic_load(&active_connections));

    /* Wait for in-progress transfers to finish (up to SHUTDOWN_WAIT_SEC) */
    for (int i = 0; i < SHUTDOWN_WAIT_SEC * 10; i++) {
        if (atomic_load(&active_connections) == 0)
            break;
        usleep(100000);  /* 100ms */
    }

    int remaining = atomic_load(&active_connections);
    if (remaining > 0)
        LOG_WARN("exiting with %d connections still active", remaining);

    close(listen_fd);
    LOG_INFO("fservd stopped");
    return 0;
}
