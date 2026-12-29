/* psyq-recomp runtime: deterministic 2-player online netplay over UDP & NAT-friendly Relay.
 *
 * Every player runs the full recompiled PlayStation machine. Because virtual time, devices,
 * BIOS, GTE, and CPU-side VRAM rendering are deterministic functions of the disc and per-frame
 * controller inputs, exchanging only 6-byte controller readings per frame keeps every peer
 * synchronized bit-for-bit. Periodic 64-bit state fingerprints (2 MB RAM + CPU registers +
 * 1 MB VRAM by default, plus registered board state) check for divergence every 30 frames.
 *
 * Supports two transports on the same wire protocol ("PXNP"):
 *   - Direct P2P: host binds a UDP port (default 7845), guest joins HOST[:PORT].
 *   - UDP Relay: both peers register with a zero-dependency lobby/relay server (default 7847)
 *     via 12-byte "PXRL" registration packets for a shared numeric room code; the relay
 *     forwards "PXNP" datagrams verbatim so neither player needs router port forwarding.
 *
 * No SDL dependency: shared cleanly by runtime/play.c, runtime/headless.c, and unit tests.
 *
 * SPDX-License-Identifier: Apache-2.0 (with the project's AI Attribution Addendum)
 */
#ifndef PSX_NET_H
#define PSX_NET_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "psx.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PSX_NET_PORTS 2
#define PSX_NET_DEFAULT_PORT 7845
#define PSX_NET_DEFAULT_RELAY_PORT 7847
#define PSX_NET_CHECK_INTERVAL 30

/* One PlayStation controller's reading (6 bytes on the wire). */
typedef struct psx_net_pad {
    uint16_t buttons;      /* PSX_PAD_* bitmask (1 = pressed) */
    uint8_t sticks[4];     /* RX, RY, LX, LY (0x80 centred) */
} psx_net_pad;

typedef struct psx_net_stats {
    uint64_t frames_played;
    uint64_t stall_frames;
    uint64_t checks_verified;
    uint64_t desync_frame;
    unsigned rtt_ms;
    unsigned delay;
    unsigned port;
    unsigned players;
    int hosting;
    int relay;
    uint32_t room_code;
} psx_net_stats;

typedef struct psx_net psx_net;

/* Optional board-specific compatibility stamp and extra deterministic state,
 * installed by the game's initialization before the connection handshake. */
void psx_net_extension(uint64_t identity, uint64_t (*state)(void));

/* Direct P2P Host/Join. `address` for host may be NULL (all interfaces) or e.g. "127.0.0.1".
 * `port` may be 0 (ephemeral OS port). `delay` is 1..30 frames. `identity` is the 64-bit build
 * digest peers must share. Returns NULL on failure with message in `error`. */
psx_net *psx_net_host(const char *address, unsigned short port, unsigned players, unsigned delay,
                      uint64_t identity, char *error, size_t size);
psx_net *psx_net_join(const char *address, uint64_t identity, char *error, size_t size);

/* NAT-friendly UDP Relay Host/Join through tools/lobby_server.py (`server_address` is HOST or
 * HOST:PORT, default port 7847). `is_host` = 1 registers role 0 (Player 1), 0 registers role 1
 * (Player 2) for `room_code`. */
psx_net *psx_net_relay(const char *server_address, uint32_t room_code, int is_host, unsigned players,
                       unsigned delay, uint64_t identity, char *error, size_t size);

unsigned short psx_net_listening(const psx_net *n);
int psx_net_ready(const psx_net *n);
unsigned psx_net_port(const psx_net *n);       /* 0 = Player 1, 1 = Player 2 */
unsigned psx_net_players(const psx_net *n);
unsigned psx_net_delay(const psx_net *n);

/* Submit this machine's local controller reading for `frame` (typically current_frame + delay). */
void psx_net_local(psx_net *n, uint64_t frame, const psx_net_pad *pad);

/* Retrieve all players' synchronized readings for `frame` (1 if ready, 0 if still waiting). */
int psx_net_frame(psx_net *n, uint64_t frame, psx_net_pad pads[PSX_NET_PORTS]);
void psx_net_note_stall(psx_net *n);

/* Adaptive time-sync metrics: smoothed RTT (ms) and estimated frame lead ahead of remote peer. */
unsigned psx_net_rtt(const psx_net *n);
double psx_net_ahead(const psx_net *n, uint64_t frame);

/* Poll network for up to `ms` milliseconds, receiving packets and sending due/held datagrams.
 * Returns 1 while active, 0 once the session has ended (BYE, refusal, or timeout). */
int psx_net_poll(psx_net *n, unsigned ms);

/* Flush pending held/unacked packets and final fingerprints before closing a bounded run. */
void psx_net_drain(psx_net *n, unsigned max_ms);

/* Periodic 64-bit full-machine state fingerprint reporting and desync status. */
void psx_net_fingerprint(psx_net *n, uint64_t frame, uint64_t hash);
uint64_t psx_net_desync(const psx_net *n);

/* Human-readable session status (for window title / logs) and summary statistics. */
const char *psx_net_status(const psx_net *n);
void psx_net_get_stats(const psx_net *n, psx_net_stats *out);
void psx_net_report(const psx_net *n, FILE *out);

/* Send BYE (3x) and release socket resources. */
void psx_net_close(psx_net *n);

/* Deterministic 64-bit build identity (code table + overlays + entry point + GTE projection, and the count of
 * changes to the runtime's own behaviour, RUNTIME_WORLD in net.c) and full-machine state hash (2 MB RAM +
 * CPU registers + COP0 + frame counter + 1 MB VRAM + GPU state). */
uint64_t psx_net_identity(const psx_function *funcs, unsigned func_count,
                          const psx_overlay *const *overlays, unsigned overlay_count,
                          uint32_t entry);
uint64_t psx_net_state_hash(const psx_cpu *c);

#ifdef __cplusplus
}
#endif
#endif
