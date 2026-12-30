/* psyq-recomp runtime: deterministic 2-player UDP & Relay netplay engine (runtime/net.h).
 *
 * Wire format ("PXNP", version 1, all multi-byte integers little-endian):
 *   Header (8 bytes): "PXNP" (4), version (1), type (1), sender port (1), block count (1)
 *   HELLO    (1): header + identity (8)
 *   WELCOME  (2): header + assigned_port (1) + players (1) + delay (1) + 0 (1) + identity (8)
 *   READINGS (3): header + known[0..1] (8) + fp_frame (4) + fp_hash (8) + desync_frame (4)
 *                 followed by 0..2 input blocks:
 *                   port (1), count (1), reserved (2), first_frame (4),
 *                   count * 6 bytes: buttons (u16), sticks[0..3] (u8 x 4)
 *   BYE      (4): header
 *   FULL     (5): header
 *   REFUSED  (6): header
 *
 * Relay registration ("PXRL", 12 bytes, sent directly to lobby_server.py):
 *   "PXRL" (4), room_code (u32 LE), role (u8: 0=host, 1=guest), reserved (3)
 *
 * Simulated internet latency & jitter:
 *   Set environment variable PSX_NET_LAG=MS or PSX_NET_LAG=MS:JITTER (one-way ms, max 2000).
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET net_socket;
#define NO_SOCKET INVALID_SOCKET
#define close_socket closesocket
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int net_socket;
#define NO_SOCKET (-1)
#define close_socket close
#endif

#include "devices.h"
#include "net.h"

enum {
    MAGIC = 0x504E5850u,        /* "PXNP" little-endian */
    RELAY_MAGIC = 0x4C525850u,  /* "PXRL" little-endian */
    VERSION = 1,
    HELLO = 1, WELCOME = 2, READINGS = 3, BYE = 4, FULL = 5, REFUSED = 6,
    HEADER = 8,
    READINGS_HEAD = HEADER + 4 * PSX_NET_PORTS + 4 + 8 + 4,   /* 32 bytes */
    RING = 512,
    PER_BLOCK = 48,
    CHECKS = 32,
    HELD = 256,
    HELLO_MS = 250,
    RELAY_MS = 500,
    RESEND_MS = 16,
    KEEPALIVE_MS = 200,
    SILENCE_MS = 15000,
    JOIN_TIMEOUT_MS = 60000,
};

static const psx_net_pad neutral = {0, {0x80, 0x80, 0x80, 0x80}};

typedef struct peer {
    struct sockaddr_storage address;
    socklen_t length;
    int joined;
    uint64_t heard;
    uint64_t acked[PSX_NET_PORTS];
} peer;

struct held {
    uint64_t due;
    struct sockaddr_storage address;
    socklen_t length;
    unsigned size;
    uint8_t data[1024];
};

struct psx_net {
    net_socket s;
    unsigned short listening;
    int hosting, ready, over, changed;
    int relay;
    uint32_t relay_room;
    struct sockaddr_storage relay_addr;
    socklen_t relay_len;
    unsigned port, players, delay;
    uint64_t identity, started, hello, sent, relay_sent;
    peer peers[PSX_NET_PORTS];
    psx_net_pad pad[PSX_NET_PORTS][RING];
    uint64_t known[PSX_NET_PORTS];
    uint64_t given[RING];
    uint64_t newest_at[PSX_NET_PORTS];
    unsigned rtt;
    uint64_t fingerprint_frame, fingerprint, desync;
    uint64_t frames_played, stall_frames, checks_verified;
    struct {
        uint64_t frame;
        uint64_t hash[PSX_NET_PORTS];
        uint8_t have;
        uint8_t counted;
    } checks[CHECKS];
    unsigned lag, jitter;
    uint32_t lag_seed;
    uint64_t lag_last;
    struct held *held;
    unsigned held_first, held_count;
    char status[160];
};

/* ---- wire encoding & monotonic clock --------------------------------------------------------- */

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint16_t get16(const uint8_t *p) { return (uint16_t)((unsigned)p[0] | ((unsigned)p[1] << 8)); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) | ((uint32_t)get16(p + 2) << 16); }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32); }

static void put_header(uint8_t *p, unsigned type, unsigned sender, unsigned blocks) {
    put32(p, MAGIC);
    p[4] = VERSION;
    p[5] = (uint8_t)type;
    p[6] = (uint8_t)sender;
    p[7] = (uint8_t)blocks;
}

static uint64_t widen(uint32_t low, uint64_t ref) {
    uint64_t high = ref & ~0xFFFFFFFFull;
    uint64_t a = high | low;
    if (a + 0x80000000ull < ref) return a + 0x100000000ull;
    if (ref + 0x80000000ull < a && high) return a - 0x100000000ull;
    return a;
}

static uint64_t now_ms(void) {
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
#endif
}

static void send_now(psx_net *n, const struct sockaddr_storage *to, socklen_t length,
                     const uint8_t *data, size_t size) {
    (void)sendto(n->s, (const char *)data, (int)size, 0, (const struct sockaddr *)to, length);
}

static void send_held(psx_net *n, uint64_t now, int all) {
    while (n->held_count) {
        struct held *h = &n->held[n->held_first];
        if (!all && h->due > now) break;
        send_now(n, &h->address, h->length, h->data, h->size);
        n->held_first = (n->held_first + 1u) % HELD;
        n->held_count--;
    }
}

static void send_to(psx_net *n, const peer *to, const uint8_t *data, size_t size) {
    if (!n->lag && !n->jitter) {
        send_now(n, &to->address, to->length, data, size);
        return;
    }
    if (!n->held && !(n->held = malloc(HELD * sizeof *n->held))) return;
    if (n->held_count == HELD || size > sizeof n->held[0].data) send_held(n, 0, 1);
    if (size > sizeof n->held[0].data) {
        send_now(n, &to->address, to->length, data, size);
        return;
    }
    uint64_t due = now_ms() + n->lag;
    if (n->jitter) {
        n->lag_seed = n->lag_seed * 1664525u + 1013904223u;
        due += (n->lag_seed >> 8) % (n->jitter + 1u);
    }
    if (due < n->lag_last) due = n->lag_last;
    n->lag_last = due;
    struct held *h = &n->held[(n->held_first + n->held_count) % HELD];
    h->due = due;
    h->address = to->address;
    h->length = to->length;
    h->size = (unsigned)size;
    memcpy(h->data, data, size);
    n->held_count++;
}

static void send_relay_register(psx_net *n) {
    if (!n->relay) return;
    uint8_t pkt[12];
    put32(pkt, RELAY_MAGIC);
    put32(pkt + 4, n->relay_room);
    pkt[8] = n->hosting ? 0u : 1u;
    pkt[9] = pkt[10] = pkt[11] = 0u;
    send_now(n, &n->relay_addr, n->relay_len, pkt, sizeof pkt);
}

static int same_address(const struct sockaddr_storage *a, const struct sockaddr_storage *b) {
    if (a->ss_family != b->ss_family || a->ss_family != AF_INET) return 0;
    const struct sockaddr_in *x = (const struct sockaddr_in *)a, *y = (const struct sockaddr_in *)b;
    return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
}

static void set_status(psx_net *n, const char *text) {
    snprintf(n->status, sizeof n->status, "%s", text);
}

static void end_session(psx_net *n, const char *why) {
    if (!n->over) set_status(n, why);
    n->over = 1;
}

static void start_rings(psx_net *n) {
    for (unsigned p = 0; p < PSX_NET_PORTS; p++) {
        for (unsigned f = 0; f <= n->delay; f++) n->pad[p][f % RING] = neutral;
        n->known[p] = n->delay;
    }
}

static int network_up(char *error, size_t size) {
#ifdef _WIN32
    static int up;
    WSADATA data;
    if (!up && WSAStartup(MAKEWORD(2, 2), &data)) {
        snprintf(error, size, "no network (WSAStartup)");
        return 0;
    }
    up = 1;
#else
    (void)error;
    (void)size;
#endif
    return 1;
}

static int parse_host_port(const char *address, unsigned short default_port,
                           struct sockaddr_storage *out_addr, socklen_t *out_len,
                           int *out_loopback, char *error, size_t size) {
    char host[256];
    const char *colon = strrchr(address, ':');
    unsigned long port = default_port;
    size_t length = colon ? (size_t)(colon - address) : strlen(address);
    if (colon) {
        char *end = NULL;
        port = strtoul(colon + 1, &end, 10);
        if (!colon[1] || *end || !port || port > 65535) {
            snprintf(error, size, "%s: expected HOST or HOST:PORT", address);
            return 0;
        }
    }
    if (!length || length >= sizeof host) {
        snprintf(error, size, "%s: expected HOST or HOST:PORT", address);
        return 0;
    }
    memcpy(host, address, length);
    host[length] = 0;
    if (!network_up(error, size)) return 0;
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    char service[8];
    snprintf(service, sizeof service, "%lu", port);
    struct addrinfo *found = NULL;
    if (getaddrinfo(host, service, &hints, &found) || !found) {
        snprintf(error, size, "cannot resolve %s", host);
        return 0;
    }
    memset(out_addr, 0, sizeof *out_addr);
    memcpy(out_addr, found->ai_addr, found->ai_addrlen);
    *out_len = (socklen_t)found->ai_addrlen;
    const struct sockaddr_in *to = (const struct sockaddr_in *)(const void *)found->ai_addr;
    *out_loopback = (ntohl(to->sin_addr.s_addr) >> 24) == 127u;
    freeaddrinfo(found);
    return 1;
}

static psx_net *open_socket(const char *address, unsigned short port, char *error, size_t size) {
    if (!network_up(error, size)) return NULL;
    struct sockaddr_in any;
    memset(&any, 0, sizeof any);
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = htons(port);
    if (address) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        struct addrinfo *found = NULL;
        if (getaddrinfo(address, NULL, &hints, &found) || !found) {
            snprintf(error, size, "cannot resolve %s", address);
            return NULL;
        }
        any.sin_addr = ((const struct sockaddr_in *)(const void *)found->ai_addr)->sin_addr;
        freeaddrinfo(found);
    }
    psx_net *n = calloc(1, sizeof *n);
    if (!n) {
        snprintf(error, size, "out of memory");
        return NULL;
    }
    n->s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (n->s == NO_SOCKET || bind(n->s, (struct sockaddr *)&any, sizeof any)) {
        snprintf(error, size, "cannot bind UDP port %u%s%s", (unsigned)port,
                 address ? " on " : "", address ? address : "");
        if (n->s != NO_SOCKET) close_socket(n->s);
        free(n);
        return NULL;
    }
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(n->s, FIONBIO, &on);
#else
    fcntl(n->s, F_SETFL, fcntl(n->s, F_GETFL, 0) | O_NONBLOCK);
#endif
    struct sockaddr_in bound;
    socklen_t length = sizeof bound;
    if (!getsockname(n->s, (struct sockaddr *)&bound, &length)) n->listening = ntohs(bound.sin_port);
    n->started = now_ms();
    const char *lag = getenv("PSX_NET_LAG");
    if (lag && *lag) {
        char *end = NULL;
        unsigned long ms = strtoul(lag, &end, 10);
        unsigned long jitter = (*end == ':') ? strtoul(end + 1, &end, 10) : 0;
        if (ms <= 2000u && jitter <= 2000u && !*end) {
            n->lag = (unsigned)ms;
            n->jitter = (unsigned)jitter;
            n->lag_seed = 1u;
        }
    }
    return n;
}

/* ---- public session constructors ------------------------------------------------------------- */

psx_net *psx_net_host(const char *address, unsigned short port, unsigned players, unsigned delay,
                      uint64_t identity, char *error, size_t size) {
    if (players < 2 || players > PSX_NET_PORTS || delay < 1 || delay > 30) {
        snprintf(error, size, "players must be 2..%u and delay 1..30 frames", PSX_NET_PORTS);
        return NULL;
    }
    psx_net *n = open_socket(address, port, error, size);
    if (!n) return NULL;
    n->hosting = 1;
    n->players = players;
    n->delay = delay;
    n->identity = identity;
    start_rings(n);
    snprintf(n->status, sizeof n->status, "waiting for player 2 on UDP port %u", (unsigned)n->listening);
    return n;
}

psx_net *psx_net_join(const char *address, uint64_t identity, char *error, size_t size) {
    struct sockaddr_storage target;
    socklen_t target_len = 0;
    int loopback = 0;
    if (!parse_host_port(address, PSX_NET_DEFAULT_PORT, &target, &target_len, &loopback, error, size))
        return NULL;
    psx_net *n = open_socket(loopback ? "127.0.0.1" : NULL, 0, error, size);
    if (!n) return NULL;
    n->peers[0].address = target;
    n->peers[0].length = target_len;
    n->peers[0].joined = 1;
    n->peers[0].heard = n->started;
    n->identity = identity;
    snprintf(n->status, sizeof n->status, "joining %s", address);
    return n;
}

psx_net *psx_net_relay(const char *server_address, uint32_t room_code, int is_host, unsigned players,
                       unsigned delay, uint64_t identity, char *error, size_t size) {
    if (is_host && (players < 2 || players > PSX_NET_PORTS || delay < 1 || delay > 30)) {
        snprintf(error, size, "players must be 2..%u and delay 1..30 frames", PSX_NET_PORTS);
        return NULL;
    }
    struct sockaddr_storage target;
    socklen_t target_len = 0;
    int loopback = 0;
    if (!parse_host_port(server_address, PSX_NET_DEFAULT_RELAY_PORT, &target, &target_len,
                         &loopback, error, size))
        return NULL;
    psx_net *n = open_socket(loopback ? "127.0.0.1" : NULL, 0, error, size);
    if (!n) return NULL;
    n->relay = 1;
    n->relay_room = room_code;
    n->relay_addr = target;
    n->relay_len = target_len;
    n->identity = identity;
    if (is_host) {
        n->hosting = 1;
        n->players = players;
        n->delay = delay;
        start_rings(n);
        snprintf(n->status, sizeof n->status, "waiting in relay room %u", (unsigned)room_code);
    } else {
        n->peers[0].address = target;
        n->peers[0].length = target_len;
        n->peers[0].joined = 1;
        n->peers[0].heard = n->started;
        snprintf(n->status, sizeof n->status, "joining relay room %u", (unsigned)room_code);
    }
    send_relay_register(n);
    n->relay_sent = n->started;
    return n;
}

/* ---- accessors & frame ring ------------------------------------------------------------------ */

unsigned short psx_net_listening(const psx_net *n) { return n->listening; }
int psx_net_ready(const psx_net *n) { return n->ready; }
unsigned psx_net_port(const psx_net *n) { return n->port; }
unsigned psx_net_players(const psx_net *n) { return n->players; }
unsigned psx_net_delay(const psx_net *n) { return n->delay; }
uint64_t psx_net_desync(const psx_net *n) { return n->desync; }
const char *psx_net_status(const psx_net *n) { return n->status; }
unsigned psx_net_rtt(const psx_net *n) { return n->rtt; }
void psx_net_note_stall(psx_net *n) { if (n) n->stall_frames++; }

void psx_net_local(psx_net *n, uint64_t frame, const psx_net_pad *pad) {
    uint64_t *known = &n->known[n->port];
    if (frame != *known + 1) return;
    n->pad[n->port][frame % RING] = *pad;
    n->given[frame % RING] = now_ms();
    *known = frame;
    n->changed = 1;
}

double psx_net_ahead(const psx_net *n, uint64_t frame) {
    if (!n->ready || !n->rtt) return 0.0;
    uint64_t now = now_ms();
    double ahead = 0.0;
    for (unsigned p = 0; p < n->players; p++) {
        if (p == n->port || n->known[p] <= n->delay) continue;
        double there = (double)(n->known[p] - n->delay) +
                       ((double)n->rtt / 2.0 + (double)(now - n->newest_at[p])) * 0.06;
        if ((double)frame - there > ahead) ahead = (double)frame - there;
    }
    return ahead;
}

int psx_net_frame(psx_net *n, uint64_t frame, psx_net_pad pads[PSX_NET_PORTS]) {
    if (!n->ready) return 0;
    for (unsigned p = 0; p < PSX_NET_PORTS; p++) {
        if (p >= n->players) {
            pads[p] = neutral;
            continue;
        }
        if (n->known[p] < frame || frame + RING <= n->known[p]) return 0;
        pads[p] = n->pad[p][frame % RING];
    }
    if (frame > n->frames_played) n->frames_played = frame;
    return 1;
}

/* ---- sending --------------------------------------------------------------------------------- */

static size_t encode_block(const psx_net *n, uint8_t *at, unsigned port, uint64_t acked) {
    uint64_t first = acked + 1, last = n->known[port];
    if (last < first) return 0;
    if (last - first >= PER_BLOCK) last = first + PER_BLOCK - 1;
    at[0] = (uint8_t)port;
    at[1] = (uint8_t)(last - first + 1);
    put16(at + 2, 0);
    put32(at + 4, (uint32_t)first);
    uint8_t *p = at + 8;
    for (uint64_t f = first; f <= last; f++, p += 6) {
        const psx_net_pad *r = &n->pad[port][f % RING];
        put16(p, r->buttons);
        p[2] = r->sticks[0];
        p[3] = r->sticks[1];
        p[4] = r->sticks[2];
        p[5] = r->sticks[3];
    }
    return (size_t)(p - at);
}

static void send_readings(psx_net *n, peer *to, unsigned to_port) {
    uint8_t packet[READINGS_HEAD + PSX_NET_PORTS * (8u + 6u * PER_BLOCK)];
    unsigned blocks = 0;
    size_t size = READINGS_HEAD;
    for (unsigned q = 0; q < n->players && q < PSX_NET_PORTS; q++) {
        if (q == to_port || (!n->hosting && q != n->port)) continue;
        size_t made = encode_block(n, packet + size, q, to->acked[q]);
        if (made) {
            size += made;
            blocks++;
        }
    }
    put_header(packet, READINGS, n->port, blocks);
    for (unsigned q = 0; q < PSX_NET_PORTS; q++) put32(packet + HEADER + 4u * q, (uint32_t)n->known[q]);
    size_t fp_off = HEADER + 4u * PSX_NET_PORTS;
    put32(packet + fp_off, (uint32_t)n->fingerprint_frame);
    put64(packet + fp_off + 4, n->fingerprint);
    put32(packet + fp_off + 12, (uint32_t)n->desync);
    send_to(n, to, packet, size);
}

static int behind(const psx_net *n, const peer *to, unsigned to_port) {
    for (unsigned q = 0; q < n->players && q < PSX_NET_PORTS; q++) {
        if (q == to_port || (!n->hosting && q != n->port)) continue;
        if (to->acked[q] < n->known[q]) return 1;
    }
    return 0;
}

static void send_welcome(psx_net *n, unsigned port);

static void send_due(psx_net *n, uint64_t now) {
    if (n->relay && (!n->relay_sent || now - n->relay_sent >= RELAY_MS)) {
        send_relay_register(n);
        n->relay_sent = now;
    }
    if (n->hosting) {
        if (!n->ready) {
            if (!n->hello || now - n->hello >= 1000u) {
                for (unsigned p = 1; p < n->players; p++)
                    if (n->peers[p].joined) send_welcome(n, p);
                n->hello = now;
            }
            return;
        }
        int resend = now - n->sent >= RESEND_MS;
        int keep_alive = now - n->sent >= KEEPALIVE_MS;
        for (unsigned p = 1; p < n->players; p++) {
            peer *g = &n->peers[p];
            if (g->joined && (keep_alive || n->changed || (resend && behind(n, g, p)) || n->desync))
                send_readings(n, g, p);
        }
        if (n->changed || resend || keep_alive) n->sent = now;
    } else if (!n->ready) {
        if (!n->hello || now - n->hello >= HELLO_MS) {
            uint8_t packet[HEADER + 8];
            put_header(packet, HELLO, 0, 0);
            put64(packet + HEADER, n->identity);
            send_to(n, &n->peers[0], packet, sizeof packet);
            n->hello = now;
        }
        return;
    } else if (now - n->sent >= KEEPALIVE_MS || n->changed ||
               (now - n->sent >= RESEND_MS && behind(n, &n->peers[0], PSX_NET_PORTS))) {
        send_readings(n, &n->peers[0], PSX_NET_PORTS);
        n->sent = now;
    }
    n->changed = 0;
}

/* ---- fingerprints ---------------------------------------------------------------------------- */

static void check_fingerprint(psx_net *n, unsigned port, uint64_t frame, uint64_t hash) {
    if (!frame) return;
    unsigned slot = CHECKS, oldest = 0;
    for (unsigned i = 0; i < CHECKS; i++) {
        if (n->checks[i].have && n->checks[i].frame == frame) slot = i;
        if (n->checks[i].frame < n->checks[oldest].frame) oldest = i;
    }
    if (slot == CHECKS) {
        slot = oldest;
        if (n->checks[slot].frame > frame) return;
        memset(&n->checks[slot], 0, sizeof n->checks[slot]);
        n->checks[slot].frame = frame;
    }
    n->checks[slot].hash[port] = hash;
    n->checks[slot].have |= (uint8_t)(1u << port);
    for (unsigned p = 0; p < PSX_NET_PORTS; p++) {
        if (p != port && (n->checks[slot].have >> p & 1u) && n->checks[slot].hash[p] != hash &&
            (!n->desync || frame < n->desync)) {
            n->desync = frame;
            char text[128];
            snprintf(text, sizeof text, "desync at frame %llu", (unsigned long long)frame);
            set_status(n, text);
            n->changed = 1;
        }
    }
    uint8_t all_mask = (uint8_t)((1u << n->players) - 1u);
    if (!n->checks[slot].counted && (n->checks[slot].have & all_mask) == all_mask) {
        n->checks[slot].counted = 1;
        n->checks_verified++;
    }
}

void psx_net_fingerprint(psx_net *n, uint64_t frame, uint64_t hash) {
    n->fingerprint_frame = frame;
    n->fingerprint = hash;
    n->changed = 1;
    if (n->hosting) check_fingerprint(n, 0, frame, hash);
}

static int last_fingerprint_verified(const psx_net *n) {
    if (!n->fingerprint_frame) return 1;
    uint8_t all_mask = (uint8_t)((1u << n->players) - 1u);
    for (unsigned i = 0; i < CHECKS; i++) {
        if (n->checks[i].frame == n->fingerprint_frame &&
            (n->checks[i].have & all_mask) == all_mask)
            return 1;
    }
    return 0;
}

/* ---- receiving ------------------------------------------------------------------------------- */

static void send_welcome(psx_net *n, unsigned port) {
    uint8_t packet[HEADER + 12];
    put_header(packet, WELCOME, 0, 0);
    packet[HEADER] = (uint8_t)port;
    packet[HEADER + 1] = (uint8_t)n->players;
    packet[HEADER + 2] = (uint8_t)n->delay;
    packet[HEADER + 3] = 0;
    put64(packet + HEADER + 4, n->identity);
    send_to(n, &n->peers[port], packet, sizeof packet);
}

static void handle_hello(psx_net *n, const uint8_t *data, size_t size,
                         const struct sockaddr_storage *from, socklen_t length) {
    peer stranger;
    memset(&stranger, 0, sizeof stranger);
    memcpy(&stranger.address, from, length);
    stranger.length = length;
    for (unsigned p = 1; p < n->players; p++) {
        if (n->peers[p].joined && same_address(&n->peers[p].address, from)) {
            send_welcome(n, p);
            return;
        }
    }
    uint8_t answer[HEADER];
    if (size < HEADER + 8 || get64(data + HEADER) != n->identity) {
        put_header(answer, REFUSED, 0, 0);
        send_to(n, &stranger, answer, sizeof answer);
        return;
    }
    unsigned port = 1;
    while (port < n->players && n->peers[port].joined) port++;
    if (port == n->players) {
        put_header(answer, FULL, 0, 0);
        send_to(n, &stranger, answer, sizeof answer);
        return;
    }
    n->peers[port] = stranger;
    n->peers[port].joined = 1;
    n->peers[port].heard = now_ms();
    for (unsigned q = 0; q < PSX_NET_PORTS; q++) n->peers[port].acked[q] = n->delay;
    send_welcome(n, port);
    unsigned joined = 1;
    for (unsigned p = 1; p < n->players; p++) joined += (unsigned)n->peers[p].joined;
    if (joined == n->players) {
        n->ready = 1;
        snprintf(n->status, sizeof n->status, "ONLINE P1 (delay %u)", n->delay);
    }
}

static void handle_readings(psx_net *n, peer *from, unsigned from_port, const uint8_t *data, size_t size) {
    if (size < READINGS_HEAD) return;
    for (unsigned q = 0; q < PSX_NET_PORTS; q++) {
        uint64_t ack = widen(get32(data + HEADER + 4u * q), from->acked[q]);
        if (ack > from->acked[q] && ack <= n->known[q]) {
            if (q == n->port && ack > n->delay && ack + RING > n->known[q] && n->given[ack % RING]) {
                uint64_t took = now_ms() - n->given[ack % RING];
                if (took < 5000u)
                    n->rtt = n->rtt ? (unsigned)((7u * n->rtt + (unsigned)took + 4u) / 8u) : (unsigned)took;
            }
            from->acked[q] = ack;
        }
    }
    size_t fp_off = HEADER + 4u * PSX_NET_PORTS;
    uint32_t fp_raw = get32(data + fp_off);
    if (n->hosting && fp_raw) {
        uint64_t fp_frame = widen(fp_raw, n->known[n->port]);
        check_fingerprint(n, from_port, fp_frame, get64(data + fp_off + 4));
    }
    uint32_t desync = get32(data + fp_off + 12);
    if (!n->hosting && desync) {
        uint64_t frame = widen(desync, n->known[n->port]);
        if (!n->desync || frame < n->desync) {
            n->desync = frame;
            char text[128];
            snprintf(text, sizeof text, "desync at frame %llu", (unsigned long long)frame);
            set_status(n, text);
        }
    }
    if (!n->desync) {
        snprintf(n->status, sizeof n->status, "ONLINE P%u %ums", n->port + 1u, n->rtt);
    }
    const uint8_t *at = data + READINGS_HEAD, *end = data + size;
    for (unsigned b = 0; b < data[7]; b++) {
        if ((size_t)(end - at) < 8u) return;
        unsigned port = at[0], count = at[1];
        if ((size_t)(end - at) < 8u + 6u * count || port >= n->players) return;
        if ((n->hosting && port != from_port) || (!n->hosting && port == n->port)) return;
        uint64_t first = widen(get32(at + 4), n->known[port]);
        const uint8_t *r = at + 8;
        for (unsigned i = 0; i < count; i++, r += 6) {
            uint64_t frame = first + i;
            if (frame != n->known[port] + 1) continue;
            psx_net_pad p;
            p.buttons = get16(r);
            p.sticks[0] = r[2];
            p.sticks[1] = r[3];
            p.sticks[2] = r[4];
            p.sticks[3] = r[5];
            n->pad[port][frame % RING] = p;
            n->known[port] = frame;
            n->newest_at[port] = now_ms();
        }
        at += 8u + 6u * count;
    }
}

static void receive_all(psx_net *n) {
    uint8_t data[2048];
    for (;;) {
        struct sockaddr_storage from;
        socklen_t length = sizeof from;
        int got = (int)recvfrom(n->s, (char *)data, sizeof data, 0, (struct sockaddr *)&from, &length);
        if (got < (int)HEADER) {
            if (got < 0) return;
            continue;
        }
        size_t size = (size_t)got;
        if (get32(data) != MAGIC || data[4] != VERSION) continue;
        unsigned type = data[5], sender = data[6];
        if (n->hosting) {
            if (type == HELLO) {
                handle_hello(n, data, size, &from, length);
                continue;
            }
            if (sender == 0 || sender >= n->players || !n->peers[sender].joined ||
                !same_address(&n->peers[sender].address, &from))
                continue;
            peer *g = &n->peers[sender];
            g->heard = now_ms();
            if (type == READINGS) handle_readings(n, g, sender, data, size);
            else if (type == BYE) end_session(n, "player 2 left");
            continue;
        }
        if (!same_address(&n->peers[0].address, &from)) continue;
        n->peers[0].heard = now_ms();
        if (type == WELCOME && size >= HEADER + 12 && !n->ready) {
            if (get64(data + HEADER + 4) != n->identity) {
                end_session(n, "the host runs a different build, or only one of you plays in widescreen");
                continue;
            }
            n->port = data[HEADER];
            n->players = data[HEADER + 1];
            n->delay = data[HEADER + 2];
            if (n->port < 1 || n->port >= n->players || n->players > PSX_NET_PORTS ||
                n->delay < 1 || n->delay > 30) {
                end_session(n, "host sent unsupported session parameters");
                continue;
            }
            start_rings(n);
            for (unsigned q = 0; q < PSX_NET_PORTS; q++) n->peers[0].acked[q] = n->delay;
            n->ready = 1;
            snprintf(n->status, sizeof n->status, "ONLINE P%u (delay %u)", n->port + 1u, n->delay);
        } else if (type == READINGS && n->ready) {
            handle_readings(n, &n->peers[0], 0, data, size);
        } else if (type == BYE) {
            end_session(n, "host left");
        } else if (type == FULL) {
            end_session(n, "host session is full");
        } else if (type == REFUSED) {
            end_session(n, "the host runs a different build, or only one of you plays in widescreen");
        }
    }
}

int psx_net_poll(psx_net *n, unsigned ms) {
    if (!n || n->over) return 0;
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(n->s, &ready);
    struct timeval wait = {(long)(ms / 1000u), (long)(ms % 1000u) * 1000};
    select((int)n->s + 1, &ready, NULL, NULL, &wait);
    receive_all(n);
    uint64_t now = now_ms();
    send_due(n, now);
    send_held(n, now, 0);
    if (n->hosting) {
        for (unsigned p = 1; p < n->players; p++) {
            if (n->peers[p].joined && now - n->peers[p].heard > SILENCE_MS) {
                end_session(n, "player 2 timed out (15s silence)");
            }
        }
    } else if (n->ready && now - n->peers[0].heard > SILENCE_MS) {
        end_session(n, "host timed out (15s silence)");
    } else if (!n->ready && now - n->started > JOIN_TIMEOUT_MS) {
        end_session(n, "no response from host for 60s");
    }
    return !n->over;
}

void psx_net_drain(psx_net *n, unsigned max_ms) {
    if (!n || n->over || !n->ready) return;
    uint64_t start = now_ms();
    n->changed = 1;
    while (!n->over && (now_ms() - start) < max_ms) {
        psx_net_poll(n, 5);
        if (n->hosting && n->held_count == 0) {
            int all_acked = 1;
            for (unsigned p = 1; p < n->players; p++)
                if (n->peers[p].joined && behind(n, &n->peers[p], p)) all_acked = 0;
            if (all_acked && last_fingerprint_verified(n)) break;
        }
    }
}

void psx_net_get_stats(const psx_net *n, psx_net_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!n) return;
    out->frames_played = n->frames_played;
    out->stall_frames = n->stall_frames;
    out->checks_verified = n->checks_verified;
    out->desync_frame = n->desync;
    out->rtt_ms = n->rtt;
    out->delay = n->delay;
    out->port = n->port;
    out->players = n->players;
    out->hosting = n->hosting;
    out->relay = n->relay;
    out->room_code = n->relay_room;
}

void psx_net_report(const psx_net *n, FILE *out) {
    if (!n || !out) return;
    fprintf(out, "netplay: slot P%u (%s, %s", n->port + 1u, n->hosting ? "host" : "guest",
            n->relay ? "relay" : "direct");
    if (n->relay) fprintf(out, " room %u", (unsigned)n->relay_room);
    fprintf(out, "), delay %u frames, rtt %u ms, frames %llu, stalls %llu, checks %llu, desync ",
            n->delay, n->rtt, (unsigned long long)n->frames_played,
            (unsigned long long)n->stall_frames, (unsigned long long)n->checks_verified);
    if (n->desync) fprintf(out, "frame %llu\n", (unsigned long long)n->desync);
    else fprintf(out, "none\n");
}

void psx_net_close(psx_net *n) {
    if (!n) return;
    uint8_t packet[HEADER];
    put_header(packet, BYE, n->port, 0);
    for (unsigned i = 0; i < 3; i++)
        for (unsigned p = 0; p < PSX_NET_PORTS; p++)
            if (n->peers[p].joined) send_now(n, &n->peers[p].address, n->peers[p].length, packet, sizeof packet);
    send_held(n, 0, 1);
    close_socket(n->s);
    free(n->held);
    free(n);
}

/* ---- deterministic identity and state fingerprint ---- */
static uint64_t extra_identity;
static uint64_t (*extra_state)(void);

void psx_net_extension(uint64_t identity, uint64_t (*state)(void)) {
    extra_identity = identity;
    extra_state = state;
}

static uint64_t fnv_u64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

/* What the runtime itself leaves behind for the same program and the same buttons, be it one pixel of video memory
 * or one cycle. Count it up with every such change. Otherwise builds from before and after connect, for their
 * function tables are the same, and are out of step at the first check. */
enum { RUNTIME_WORLD = 3 };          /* 2: the drawing rules of 29 December 2026; 3: a triangle's starting corner */

uint64_t psx_net_identity(const psx_function *funcs, unsigned func_count,
                          const psx_overlay *const *overlays, unsigned overlay_count,
                          uint32_t entry) {
    uint64_t h = 14695981039346656037ull;
    /* Expanded projection changes guest coordinates and can also change game RAM.
     * Compare it before frame one, even for builds with identical function tables. */
    int num, den;
    psx_gte_get_widescreen(&num, &den);
    h = fnv_u64(h, ((uint64_t)(uint32_t)num << 32) | (uint32_t)den);
    if (psx_memory_ram_4mb() || psx_gpu_vram_2mb())
        h = fnv_u64(h, ((uint64_t)(uint32_t)psx_memory_ram_4mb() << 1) | (uint64_t)(uint32_t)psx_gpu_vram_2mb());
    if (extra_identity) h = fnv_u64(h, extra_identity);
    h = fnv_u64(h, RUNTIME_WORLD);
    h = fnv_u64(h, entry);
    h = fnv_u64(h, func_count);
    for (unsigned i = 0; i < func_count; i++) h = fnv_u64(h, funcs[i].address);
    h = fnv_u64(h, overlay_count);
    for (unsigned i = 0; i < overlay_count; i++) {
        const psx_overlay *ov = overlays[i];
        if (!ov) continue;
        h = fnv_u64(h, ((uint64_t)ov->base << 32) | ov->function_count);
        for (unsigned j = 0; j < ov->function_count; j++) h = fnv_u64(h, ov->functions[j].address);
    }
    return h ? h : 1ull;
}

uint64_t psx_net_state_hash(const psx_cpu *c) {
    uint64_t h = 14695981039346656037ull;
    size_t ram_len = psx_ram_size();
    for (size_t i = 0; i < ram_len; i += 8) {
        uint64_t w;
        memcpy(&w, psx_ram + i, 8);
        h = fnv_u64(h, w);
    }
    if (c) {
        for (int i = 0; i < 32; i++) h = fnv_u64(h, c->r[i]);
        h = fnv_u64(h, ((uint64_t)c->hi << 32) | c->lo);
        for (int i = 0; i < 32; i++) h = fnv_u64(h, c->cop0[i]);
        h = fnv_u64(h, c->cycles);
    }
    h = fnv_u64(h, psx_frames);
    h = fnv_u64(h, psx_gpu_vram_hash());
    if (extra_state) h = fnv_u64(h, extra_state());
    return h ? h : 1ull;
}
