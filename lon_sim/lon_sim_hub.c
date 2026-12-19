/*
 * lon_sim_hub.c
 *
 * Copyright (c) 2026 Sylvain Pastor
 * SPDX-License-Identifier: MIT
 * See LICENSE file for details.
 *
 * Title:   LON Virtual Channel Hub
 * Purpose: Emulates a shared LON channel for simulated LON Stack DX nodes
 *          running on the same machine (see lon_sim_link.c).
 * Notes:   Nodes connect to a Unix domain socket (SOCK_SEQPACKET).  Every
 *          frame received from a node is forwarded to all other connected
 *          nodes.  Faults can be injected per delivery (loss, corruption)
 *          and per frame (fixed delay), with a reproducible random seed.
 *
 *          Usage: lon_sim_hub [options]
 *            -s PATH  socket path (default: $LON_SIM_SOCKET or
 *                     /tmp/lon-sim-hub.sock)
 *            -l PCT   loss probability per delivery, in percent
 *            -c PCT   corruption probability per delivery, in percent
 *            -d MS    delay applied to every frame, in milliseconds
 *            -S SEED  random seed (default: time based)
 *            -v       log frames; -vv also dumps them in hexadecimal
 *            -h       show help
 */

#define _GNU_SOURCE

#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "lon_sim/lon_sim_proto.h"

#define MAX_NODES 64               // Maximum number of connected nodes
#define MAX_PENDING_FRAMES 1024    // Maximum number of delayed frames
#define DROP_LOG_INTERVAL_MS 1000  // Minimum interval between two "not reading" logs

// Connected node
typedef struct {
    int fd;                        // Socket, -1 if the slot is free
    unsigned long serial;          // Connection serial number (never reused)
    bool hasUid;                   // HELLO received
    uint8_t uid[LON_SIM_UID_LEN];  // Unique ID announced by the node
    unsigned long txFrames;        // Frames sent by the node
    unsigned long rxFrames;        // Frames delivered to the node
    unsigned long dropped;         // Frames dropped because the node is not reading
    uint64_t lastDropLogMs;        // Last "not reading" log, to limit the log rate
} Node;

// Frame waiting for its delivery time
typedef struct {
    uint64_t dueMs;              // Delivery time
    unsigned long senderSerial;  // Serial number of the sender
    unsigned long frameNum;      // Frame number, for logs
    size_t len;                  // Message length (type byte + LPDU)
    uint8_t msg[LON_SIM_MAX_MSG_LEN];
} PendingFrame;

// Hub configuration
static struct {
    const char *socketPath;
    double lossPct;
    double corruptPct;
    unsigned int delayMs;
    unsigned int seed;
    int verbose;
} config;

// Hub statistics
static struct {
    unsigned long frames;
    unsigned long deliveries;
    unsigned long lost;
    unsigned long corrupted;
    unsigned long overflows;
    unsigned long invalid;
} stats;

static Node nodes[MAX_NODES];
static PendingFrame pending[MAX_PENDING_FRAMES];
static size_t pendingHead = 0;
static size_t pendingCount = 0;
static unsigned long nextSerial = 1;
static uint64_t startMs = 0;
static volatile sig_atomic_t stopRequested = 0;

/*
 * Returns a monotonic time in milliseconds.
 */
static uint64_t NowMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/*
 * Prints a log line prefixed with the time elapsed since start.
 */
static void Log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void Log(const char *format, ...)
{
    uint64_t elapsed = NowMs() - startMs;
    va_list args;

    printf("[%5llu.%03llu] ", (unsigned long long)(elapsed / 1000),
            (unsigned long long)(elapsed % 1000));
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

/*
 * Formats the identity of a node for logs.
 */
static const char *NodeName(const Node *node)
{
    static char name[2][48];
    static int slot = 0;
    char *out = name[slot];
    slot ^= 1;

    if (node->hasUid) {
        snprintf(out, sizeof(name[0]), "%02X:%02X:%02X:%02X:%02X:%02X", node->uid[0],
                node->uid[1], node->uid[2], node->uid[3], node->uid[4], node->uid[5]);
    } else {
        snprintf(out, sizeof(name[0]), "node#%lu", node->serial);
    }
    return out;
}

/*
 * Returns true with the given probability, in percent.
 */
static bool Chance(double pct)
{
    if (pct <= 0.0) {
        return false;
    }
    return (double)rand() / ((double)RAND_MAX + 1.0) * 100.0 < pct;
}

/*
 * Prints an LPDU in hexadecimal.
 */
static void DumpHex(const uint8_t *data, size_t len)
{
    printf("              ");
    for (size_t i = 0; i < len; i++) {
        printf("%02X%s", data[i],
                (i % 16 == 15 && i + 1 < len) ? "\n              " : " ");
    }
    putchar('\n');
    fflush(stdout);
}

/*
 * Closes a node connection.
 */
static void RemoveNode(Node *node, const char *reason)
{
    Log("%s disconnected (%s), %lu sent, %lu received, %lu dropped", NodeName(node),
            reason, node->txFrames, node->rxFrames, node->dropped);
    close(node->fd);
    node->fd = -1;
}

/*
 * Delivers a frame to all connected nodes except its sender, applying the
 * loss and corruption faults per delivery.
 */
static void DeliverFrame(const PendingFrame *frame)
{
    uint8_t copy[LON_SIM_MAX_MSG_LEN];
    unsigned int delivered = 0, lost = 0, corrupted = 0;

    for (int i = 0; i < MAX_NODES; i++) {
        Node *node = &nodes[i];
        const uint8_t *msg = frame->msg;

        if (node->fd < 0 || node->serial == frame->senderSerial) {
            continue;
        }
        if (Chance(config.lossPct)) {
            lost++;
            stats.lost++;
            continue;
        }
        if (Chance(config.corruptPct)) {
            // Flip one random bit of the LPDU (header, NPDU or CRC)
            size_t lpduLen = frame->len - 1;
            size_t bit = (size_t)rand() % (lpduLen * 8);
            memcpy(copy, frame->msg, frame->len);
            copy[1 + bit / 8] ^= (uint8_t)(1u << (bit % 8));
            msg = copy;
            corrupted++;
            stats.corrupted++;
        }
        if (send(node->fd, msg, frame->len, MSG_DONTWAIT | MSG_NOSIGNAL) !=
                (ssize_t)frame->len) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                uint64_t now = NowMs();
                stats.overflows++;
                node->dropped++;
                if (now - node->lastDropLogMs >= DROP_LOG_INTERVAL_MS) {
                    Log("%s not reading, %lu frame(s) dropped so far", NodeName(node),
                            node->dropped);
                    node->lastDropLogMs = now;
                }
            } else {
                RemoveNode(node, strerror(errno));
            }
            continue;
        }
        node->rxFrames++;
        delivered++;
        stats.deliveries++;
    }

    if (config.verbose >= 1 && (lost || corrupted)) {
        Log("frame #%lu: delivered to %u node(s), %u lost, %u corrupted", frame->frameNum,
                delivered, lost, corrupted);
    }
}

/*
 * Delivers the delayed frames whose time has come.
 */
static void DeliverDueFrames(void)
{
    uint64_t now = NowMs();

    while (pendingCount > 0 && pending[pendingHead].dueMs <= now) {
        DeliverFrame(&pending[pendingHead]);
        pendingHead = (pendingHead + 1) % MAX_PENDING_FRAMES;
        pendingCount--;
    }
}

/*
 * Returns the poll() timeout until the next delayed frame is due.
 */
static int PollTimeout(void)
{
    uint64_t now;

    if (pendingCount == 0) {
        return -1;
    }
    now = NowMs();
    if (pending[pendingHead].dueMs <= now) {
        return 0;
    }
    return (int)(pending[pendingHead].dueMs - now);
}

/*
 * Handles a FRAME received from a node.
 */
static void HandleFrame(Node *sender, const uint8_t *msg, size_t len)
{
    size_t lpduLen = len - 1;
    PendingFrame *frame;

    if (lpduLen < LON_SIM_MIN_LPDU_LEN || lpduLen > LON_SIM_MAX_LPDU_LEN) {
        stats.invalid++;
        Log("%s sent an invalid LPDU length %zu, ignored", NodeName(sender), lpduLen);
        return;
    }
    if (pendingCount == MAX_PENDING_FRAMES) {
        stats.overflows++;
        Log("delay queue full, frame from %s dropped", NodeName(sender));
        return;
    }

    sender->txFrames++;
    stats.frames++;
    frame = &pending[(pendingHead + pendingCount) % MAX_PENDING_FRAMES];
    frame->dueMs = NowMs() + config.delayMs;
    frame->senderSerial = sender->serial;
    frame->frameNum = stats.frames;
    frame->len = len;
    memcpy(frame->msg, msg, len);
    pendingCount++;

    if (config.verbose >= 1) {
        Log("frame #%lu from %s, LPDU %zu bytes, CRC %s", frame->frameNum,
                NodeName(sender), lpduLen,
                LonSimCrcValid(&msg[1], lpduLen) ? "ok" : "BAD");
        if (config.verbose >= 2) {
            DumpHex(&msg[1], lpduLen);
        }
    }
}

/*
 * Reads and handles one message from a node.
 */
static void HandleNodeMessage(Node *node)
{
    uint8_t msg[LON_SIM_MAX_MSG_LEN + 1];
    ssize_t len = recv(node->fd, msg, sizeof(msg), MSG_DONTWAIT);

    if (len < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            RemoveNode(node, strerror(errno));
        }
        return;
    }
    if (len == 0) {
        RemoveNode(node, "closed");
        return;
    }
    if ((size_t)len > LON_SIM_MAX_MSG_LEN) {
        stats.invalid++;
        Log("%s sent an oversized message, ignored", NodeName(node));
        return;
    }

    switch (msg[0]) {
    case LON_SIM_MSG_HELLO:
        if (len != LON_SIM_HELLO_LEN || msg[1] != LON_SIM_PROTO_VERSION) {
            RemoveNode(node, "invalid HELLO or protocol version");
            return;
        }
        memcpy(node->uid, &msg[2], LON_SIM_UID_LEN);
        node->hasUid = true;
        Log("node#%lu is %s", node->serial, NodeName(node));
        for (int i = 0; i < MAX_NODES; i++) {
            if (&nodes[i] != node && nodes[i].fd >= 0 && nodes[i].hasUid &&
                    memcmp(nodes[i].uid, node->uid, LON_SIM_UID_LEN) == 0) {
                Log("WARNING: unique ID %s is used by several nodes", NodeName(node));
                break;
            }
        }
        break;
    case LON_SIM_MSG_FRAME:
        HandleFrame(node, msg, (size_t)len);
        break;
    default:
        stats.invalid++;
        Log("%s sent an unknown message type 0x%02X, ignored", NodeName(node), msg[0]);
        break;
    }
}

/*
 * Accepts a new node connection.
 */
static void AcceptNode(int listenFd)
{
    int fd = accept4(listenFd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);

    if (fd < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            Log("accept() failed: %s", strerror(errno));
        }
        return;
    }
    for (int i = 0; i < MAX_NODES; i++) {
        if (nodes[i].fd < 0) {
            memset(&nodes[i], 0, sizeof(nodes[i]));
            nodes[i].fd = fd;
            nodes[i].serial = nextSerial++;
            Log("node#%lu connected", nodes[i].serial);
            return;
        }
    }
    Log("too many nodes (%d), connection refused", MAX_NODES);
    close(fd);
}

/*
 * Creates the listening socket, removing a stale socket file if no hub is
 * running on it.
 */
static int OpenListenSocket(void)
{
    struct sockaddr_un addr;
    int fd;

    if (strlen(config.socketPath) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "lon_sim_hub: socket path too long: %s\n", config.socketPath);
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, config.socketPath);

    // Refuse to start if another hub is already listening
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        fprintf(stderr, "lon_sim_hub: another hub is already running on %s\n",
                config.socketPath);
        close(fd);
        return -1;
    }
    if (fd >= 0) {
        close(fd);
    }
    unlink(config.socketPath);

    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "lon_sim_hub: socket() failed: %s\n", strerror(errno));
        return -1;
    }
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 16) < 0) {
        fprintf(stderr, "lon_sim_hub: cannot listen on %s: %s\n", config.socketPath,
                strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void OnSignal(int sig)
{
    (void)sig;
    stopRequested = 1;
}

static void Usage(FILE *out)
{
    fprintf(out,
            "Usage: lon_sim_hub [options]\n"
            "Virtual LON channel hub for simulated LON Stack DX nodes.\n"
            "\n"
            "  -s PATH  socket path (default: $%s or %s)\n"
            "  -l PCT   loss probability per delivery, in percent (0-100)\n"
            "  -c PCT   corruption probability per delivery, in percent (0-100)\n"
            "  -d MS    delay applied to every frame, in milliseconds\n"
            "  -S SEED  random seed (default: time based)\n"
            "  -v       log frames; -vv also dumps them in hexadecimal\n"
            "  -h       show this help\n",
            LON_SIM_SOCKET_ENV, LON_SIM_DEFAULT_SOCKET);
}

static bool ParsePercent(const char *text, double *value)
{
    char *end;
    double v = strtod(text, &end);
    if (*text == '\0' || *end != '\0' || v < 0.0 || v > 100.0) {
        return false;
    }
    *value = v;
    return true;
}

static bool ParseUnsigned(const char *text, unsigned int *value)
{
    char *end;
    unsigned long v;
    if (*text == '\0' || *text == '-') {
        return false;
    }
    v = strtoul(text, &end, 0);
    if (*end != '\0' || v > 0xFFFFFFFFul) {
        return false;
    }
    *value = (unsigned int)v;
    return true;
}

int main(int argc, char *argv[])
{
    const char *socketEnv = getenv(LON_SIM_SOCKET_ENV);
    bool seedGiven = false;
    struct sigaction sa;
    int listenFd;
    int opt;

    config.socketPath = (socketEnv && *socketEnv) ? socketEnv : LON_SIM_DEFAULT_SOCKET;
    while ((opt = getopt(argc, argv, "s:l:c:d:S:vh")) != -1) {
        switch (opt) {
        case 's':
            config.socketPath = optarg;
            break;
        case 'l':
            if (!ParsePercent(optarg, &config.lossPct)) {
                fprintf(stderr, "lon_sim_hub: invalid loss percentage '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'c':
            if (!ParsePercent(optarg, &config.corruptPct)) {
                fprintf(stderr, "lon_sim_hub: invalid corruption percentage '%s'\n",
                        optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'd':
            if (!ParseUnsigned(optarg, &config.delayMs) || config.delayMs > 60000) {
                fprintf(stderr, "lon_sim_hub: invalid delay '%s' (0-60000 ms)\n", optarg);
                return EXIT_FAILURE;
            }
            break;
        case 'S':
            if (!ParseUnsigned(optarg, &config.seed)) {
                fprintf(stderr, "lon_sim_hub: invalid seed '%s'\n", optarg);
                return EXIT_FAILURE;
            }
            seedGiven = true;
            break;
        case 'v':
            config.verbose++;
            break;
        case 'h':
            Usage(stdout);
            return EXIT_SUCCESS;
        default:
            Usage(stderr);
            return EXIT_FAILURE;
        }
    }
    if (optind < argc) {
        Usage(stderr);
        return EXIT_FAILURE;
    }
    if (!seedGiven) {
        config.seed = (unsigned int)time(NULL) ^ (unsigned int)getpid();
    }
    srand(config.seed);

    for (int i = 0; i < MAX_NODES; i++) {
        nodes[i].fd = -1;
    }
    listenFd = OpenListenSocket();
    if (listenFd < 0) {
        return EXIT_FAILURE;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = OnSignal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    startMs = NowMs();
    Log("LON virtual channel hub listening on %s", config.socketPath);
    Log("loss %.2f%%, corruption %.2f%%, delay %u ms, seed %u", config.lossPct,
            config.corruptPct, config.delayMs, config.seed);

    while (!stopRequested) {
        struct pollfd fds[1 + MAX_NODES];
        Node *polled[1 + MAX_NODES];
        nfds_t count = 0;
        int ready;

        fds[count].fd = listenFd;
        fds[count].events = POLLIN;
        polled[count++] = NULL;
        for (int i = 0; i < MAX_NODES; i++) {
            if (nodes[i].fd >= 0) {
                fds[count].fd = nodes[i].fd;
                fds[count].events = POLLIN;
                polled[count++] = &nodes[i];
            }
        }

        ready = poll(fds, count, PollTimeout());
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            Log("poll() failed: %s", strerror(errno));
            break;
        }
        for (nfds_t i = 0; i < count && ready > 0; i++) {
            if (fds[i].revents == 0) {
                continue;
            }
            if (polled[i] == NULL) {
                AcceptNode(listenFd);
            } else if (polled[i]->fd >= 0) {
                if (fds[i].revents & POLLIN) {
                    HandleNodeMessage(polled[i]);
                } else {
                    RemoveNode(polled[i], "hang up");
                }
            }
        }
        DeliverDueFrames();
    }

    for (int i = 0; i < MAX_NODES; i++) {
        if (nodes[i].fd >= 0) {
            close(nodes[i].fd);
        }
    }
    close(listenFd);
    unlink(config.socketPath);
    Log("stopped: %lu frames, %lu deliveries, %lu lost, %lu corrupted, %lu dropped, "
        "%lu invalid",
            stats.frames, stats.deliveries, stats.lost, stats.corrupted, stats.overflows,
            stats.invalid);
    return EXIT_SUCCESS;
}
