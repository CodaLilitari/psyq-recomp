"""Unit tests for psyq-recomp's deterministic UDP & Relay netplay engine (runtime/net.c)
and Port 2 controller support (runtime/libpad.c, runtime/bios.c, runtime/sio0.c)."""
from __future__ import annotations

import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(HERE))

from cc import CC, EXE, EXTRA_FLAGS, WINDOWS  # noqa: E402
from test_emit import RUNTIME  # noqa: E402


NET_DRIVER_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "devices.h"
#include "net.h"

static void fail(const char *msg) {
    fprintf(stderr, "FAIL: %s\n", msg);
    exit(1);
}

static uint64_t board_value = 7;
static uint64_t board_state(void) { return board_value; }

/* What a build from before 29 December 2026 answers for the same program. */
static uint64_t older_identity(uint32_t entry) {
    uint64_t h = 14695981039346656037ull, words[] = {(uint64_t)1 << 32 | 1, entry, 0, 0};
    for (int i = 0; i < 4; i++) h = (h ^ words[i]) * 1099511628211ull;
    return h;
}

static int run_pair(int use_relay, uint16_t relay_port, int force_desync, int wrong_ident) {
    char err[256] = "";
    uint64_t ident = psx_net_identity(NULL, 0, NULL, 0, 0x80010000u);
    if (wrong_ident == 2) psx_gte_set_widescreen(3, 4);
    if (wrong_ident == 3) psx_net_extension(0x12345678u, board_state);
    uint64_t remote = psx_net_identity(NULL, 0, NULL, 0, 0x80010000u);
    if (wrong_ident == 1) remote ^= 1ull;
    if (wrong_ident == 4) remote = older_identity(0x80010000u);
    psx_net *host = NULL, *guest = NULL;
    if (use_relay) {
        char srv[64];
        snprintf(srv, sizeof srv, "127.0.0.1:%u", (unsigned)relay_port);
        host = psx_net_relay(srv, 4242u, 1, 2, 2, ident, err, sizeof err);
        if (!host) fail(err);
        guest = psx_net_relay(srv, 4242u, 0, 2, 2, remote, err, sizeof err);
        if (!guest) fail(err);
    } else {
        host = psx_net_host("127.0.0.1", 0, 2, 2, ident, err, sizeof err);
        if (!host) fail(err);
        char addr[64];
        snprintf(addr, sizeof addr, "127.0.0.1:%u", (unsigned)psx_net_listening(host));
        guest = psx_net_join(addr, remote, err, sizeof err);
        if (!guest) fail(err);
    }

    for (int step = 0; step < 600 && !(psx_net_ready(host) && psx_net_ready(guest)); step++) {
        int ok_h = psx_net_poll(host, 2);
        int ok_g = psx_net_poll(guest, 2);
        if (wrong_ident && !ok_g) {
            int refused = strstr(psx_net_status(guest), "different build") != NULL;
            psx_net_close(host);
            psx_net_close(guest);
            return refused ? 0 : 2;
        }
        if (!ok_h || !ok_g) fail("unexpected disconnect during handshake");
    }
    if (wrong_ident) fail("wrong identity was not refused");
    if (!psx_net_ready(host) || !psx_net_ready(guest)) fail("handshake timed out");
    if (psx_net_port(host) != 0 || psx_net_port(guest) != 1) fail("wrong player port assignment");

    unsigned delay = psx_net_delay(host);
    for (uint64_t f = 1; f <= 120; f++) {
        if (f % PSX_NET_CHECK_INTERVAL == 0) {
            uint64_t fp = 0xCAFE000000000000ull ^ (f * 0x9E3779B97F4A7C15ull);
            psx_net_fingerprint(host, f, fp);
            psx_net_fingerprint(guest, f, (force_desync && f == 60) ? (fp ^ 0xFFull) : fp);
        }
        psx_net_pad p1 = {(uint16_t)(0x0001u << (f % 16)), {0x80, 0x80, (uint8_t)(f & 0xFF), 0x80}};
        psx_net_pad p2 = {(uint16_t)(0x8000u >> (f % 16)), {0x80, (uint8_t)(f & 0xFF), 0x80, 0x80}};
        psx_net_local(host, f + delay, &p1);
        psx_net_local(guest, f + delay, &p2);
        psx_net_pad h_pads[PSX_NET_PORTS], g_pads[PSX_NET_PORTS];
        int got_h = 0, got_g = 0;
        for (int tries = 0; tries < 500 && !(got_h && got_g); tries++) {
            psx_net_poll(host, 2);
            psx_net_poll(guest, 2);
            if (!got_h) got_h = psx_net_frame(host, f, h_pads);
            if (!got_g) got_g = psx_net_frame(guest, f, g_pads);
        }
        if (!got_h || !got_g) fail("timed out waiting for frame inputs");
        if (memcmp(h_pads, g_pads, sizeof h_pads) != 0) fail("peer pad readings differed");
        if (f > delay) {
            uint64_t sent_f = f - delay;
            uint16_t exp1 = (uint16_t)(0x0001u << (sent_f % 16));
            uint16_t exp2 = (uint16_t)(0x8000u >> (sent_f % 16));
            if (h_pads[0].buttons != exp1 || h_pads[1].buttons != exp2) fail("wrong button payload");
        }
    }
    for (int step = 0; step < 150; step++) {
        psx_net_poll(guest, 2);
        psx_net_poll(host, 2);
        psx_net_stats hs_now;
        psx_net_get_stats(host, &hs_now);
        if (!force_desync && hs_now.checks_verified >= 4) break;
        if (force_desync && hs_now.desync_frame == 60) break;
    }
    psx_net_stats hs;
    psx_net_get_stats(host, &hs);
    if (hs.frames_played != 120) fail("unexpected frames_played");
    if (force_desync) {
        if (hs.desync_frame != 60) fail("desync at frame 60 was not detected");
    } else {
        if (hs.desync_frame != 0) fail("unexpected desync reported");
        if (hs.checks_verified < 4) fail("expected 4 verified fingerprint checks");
    }
    psx_net_close(host);
    psx_net_drain(guest, 50);
    psx_net_close(guest);
    return 0;
}

static int test_p2_libpad(void) {
    psx_cpu cpu;
    memset(&cpu, 0, sizeof cpu);
    psx_memory_reset();

    /* Default: P1 connected, P2 disconnected. */
    psx_pad_connected[0] = 1;
    psx_pad_connected[1] = 0;
    cpu.r[4] = 0x80010000u;
    cpu.r[5] = 0x80010040u;
    psx_libpad_init_direct(&cpu, 0);
    psx_libpad_start_com(&cpu, 0);
    cpu.r[4] = 0x00u; psx_libpad_get_state(&cpu, 0);
    if (cpu.r[2] != 6u) fail("P1 should be stable");
    cpu.r[4] = 0x10u; psx_libpad_get_state(&cpu, 0);
    if (cpu.r[2] != 0u) fail("P2 should be disconnected by default");

    /* Enable P2 (online / 2P mode): P2 becomes stable and delivers buttons + analog sticks. */
    psx_pad_connected[1] = 1;
    psx_pad_buttons[0] = PSX_PAD_START;
    psx_pad_buttons[1] = PSX_PAD_CROSS | PSX_PAD_RIGHT;
    psx_pad_sticks_p2[0] = 0x20u;
    psx_pad_sticks_p2[1] = 0x30u;
    psx_pad_sticks_p2[2] = 0x40u;
    psx_pad_sticks_p2[3] = 0x50u;
    psx_libpad_vblank();
    cpu.r[4] = 0x10u; psx_libpad_get_state(&cpu, 0);
    if (cpu.r[2] != 6u) fail("P2 should be stable when connected");
    cpu.r[4] = 0x10u; cpu.r[5] = 1u; cpu.r[6] = 0u;
    psx_libpad_set_main_mode(&cpu, 0);
    uint8_t buf1[8];
    psx_guest_read(0x80010040u, buf1, sizeof buf1);
    uint16_t exp_b = (uint16_t)~(PSX_PAD_CROSS | PSX_PAD_RIGHT);
    if (buf1[0] != 0x00u || buf1[1] != 0x73u) fail("P2 header mismatch");
    if (buf1[2] != (uint8_t)(exp_b & 0xFFu) || buf1[3] != (uint8_t)(exp_b >> 8)) fail("P2 buttons mismatch");
    if (buf1[4] != 0x20u || buf1[5] != 0x30u || buf1[6] != 0x40u || buf1[7] != 0x50u) fail("P2 sticks mismatch");

    /* State hash determinism: identical state hashes identically; a RAM change alters the hash. */
    uint64_t h1 = psx_net_state_hash(&cpu);
    uint64_t h2 = psx_net_state_hash(&cpu);
    if (h1 != h2) fail("state hash is not deterministic");
    psx_ram[0x1234] ^= 0x01u;
    uint64_t h3 = psx_net_state_hash(&cpu);
    if (h3 == h1) fail("state hash did not detect RAM bit flip");
    psx_net_extension(81u, board_state);
    uint64_t ha = psx_net_state_hash(&cpu);
    board_value++;
    if (ha == psx_net_state_hash(&cpu)) fail("external state was ignored");
    psx_net_extension(0, NULL);
    if (h3 != psx_net_state_hash(&cpu)) fail("external state was not detached");
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) fail("missing mode");
    if (!strcmp(argv[1], "direct")) return run_pair(0, 0, 0, 0);
    if (!strcmp(argv[1], "desync")) return run_pair(0, 0, 1, 0);
    if (!strcmp(argv[1], "projection")) return run_pair(0, 0, 0, 2);
    if (!strcmp(argv[1], "board")) return run_pair(0, 0, 0, 3);
    if (!strcmp(argv[1], "refused")) return run_pair(0, 0, 0, 1);
    if (!strcmp(argv[1], "older")) return run_pair(0, 0, 0, 4);
    if (!strcmp(argv[1], "relay") && argc >= 3) return run_pair(1, (uint16_t)atoi(argv[2]), 0, 0);
    if (!strcmp(argv[1], "p2")) return test_p2_libpad();
    fail("unknown mode");
    return 1;
}
"""


@unittest.skipUnless(CC, "needs a C11 compiler: gcc, clang, or $CC")
class NetplayRuntimeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="psyq-recomp-net-"))
        cls.addClassCleanup(shutil.rmtree, cls.tmp, ignore_errors=True)
        objs = []
        for name in RUNTIME + ["net.c", "game_none.c"]:
            src = ROOT / "runtime" / name
            obj = cls.tmp / (Path(name).stem + ".o")
            subprocess.run(
                [CC, "-std=c11", "-O1", "-fwrapv", *EXTRA_FLAGS, "-I", str(ROOT / "runtime"),
                 "-c", str(src), "-o", str(obj)],
                check=True,
            )
            objs.append(obj)
        driver = cls.tmp / "driver.c"
        driver.write_text(NET_DRIVER_C)
        cls.binary = cls.tmp / ("net_driver" + EXE)
        link = [CC, "-std=c11", "-O1", "-fwrapv", *EXTRA_FLAGS, "-I", str(ROOT / "runtime"),
                str(driver), *map(str, objs), "-o", str(cls.binary)]
        if WINDOWS:
            link.append("-lws2_32")
        subprocess.run(link, check=True)

    def _run(self, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.binary), *args],
            capture_output=True,
            text=True,
            env={**os.environ, **(env or {})},
            timeout=30,
        )

    def test_direct_udp_exchange_and_fingerprints(self):
        r = self._run("direct")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_direct_udp_with_simulated_lag_and_jitter(self):
        r = self._run("direct", env={"PSX_NET_LAG": "15:5"})
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_desync_detection(self):
        r = self._run("desync")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_mismatched_projection_refused_before_first_frame(self):
        r = self._run("projection")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_external_identity_refusal(self):
        r = self._run("board")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_a_runtime_that_draws_differently_is_refused(self):
        """The same functions, but another picture in video memory: refused, not out of step at the first check."""
        r = self._run("older")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_build_identity_refusal(self):
        r = self._run("refused")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_udp_relay_with_lag(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(0.05)
        port = sock.getsockname()[1]
        stop = threading.Event()
        relayed = [0]

        def relay_loop() -> None:
            slots: dict[int, list[tuple[str, int] | None]] = {}
            by_addr: dict[tuple[str, int], tuple[int, int]] = {}
            while not stop.is_set():
                try:
                    data, addr = sock.recvfrom(2048)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if len(data) >= 12 and data[:4] == b"PXRL":
                    code, role = struct.unpack_from("<IB", data, 4)
                    pair = slots.setdefault(code, [None, None])
                    pair[0 if role == 0 else 1] = addr
                    by_addr[addr] = (code, 0 if role == 0 else 1)
                elif len(data) >= 4 and data[:4] == b"PXNP":
                    info = by_addr.get(addr)
                    if info:
                        code, role = info
                        peer = slots[code][1 - role]
                        if peer:
                            sock.sendto(data, peer)
                            relayed[0] += 1

        t = threading.Thread(target=relay_loop, daemon=True)
        t.start()
        try:
            r = self._run("relay", str(port), env={"PSX_NET_LAG": "10:5"})
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertGreater(relayed[0], 20)
        finally:
            stop.set()
            sock.close()
            t.join(timeout=2)

    def test_port2_libpad_and_state_hash(self):
        r = self._run("p2")
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == "__main__":
    unittest.main()
