"""Listen for a waking Quest Touch Plus while Roy runs Valve's stock firmware.

Loads roy/stock_probe.c into the running stock image (memory writes only; Roy is never
halted) and drives it: three MPSL timeslots per probe cycle send two Pulsar beacons 2 ms apart
on a seek channel and listen for the connection request a seeking Touch Plus answers with.
See docs/controller-switching.md.

    python3 -m roy.stock_probe --seconds 60          # test: print probe and Frame link stats

Stop nice-touch.service first when testing by hand; it also uses Roy's SWD port.
"""

from __future__ import annotations

import argparse
import secrets
import struct
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

from pulsar.link import connection_request, decrypt, legacy_iv
from roy import stock_timeslots as st
from roy.openocd import RoyLink, build_firmware

STATE = 0x2001D900
ENTRY = 0x0081DB80  # Code RAM alias of the stub's first instruction
MAGIC = 0x45425250
RESUME = STATE + 0x1B4
STOCK_MPSL = (0x10580, 0x18948, 0x189BE, 0x18A00)  # open, request, close, count_set
STOCK_SESSION_TABLE = 0x200003B0

FREQUENCIES = (4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 30, 32, 34, 36, 38, 40, 42,
               44, 46, 48, 50, 52, 54, 56, 58, 60, 62, 64, 66, 68, 70, 72, 74, 76, 78)
SEEK_CHANNELS = (0, 17, 36)

PERIOD_US = 24000      # two-beacon bursts every 24 ms got an answer in nearly every seek window
TX_AT_US = 50          # beacon on air this long after its slot's START (TXEN 40 µs earlier)
BEACON_SLOT_US = 200   # the beacon ends ~162 µs in; the stub stops 25 µs before the slot ends
# Measured 2026-12-08: a request ends 256 ± 2 µs into a slot C that starts 4330 µs after A
# (TX_AT 60), i.e. 4586 µs after A's START, and lasts ~164 µs on air.
C_OFFSET_US = 4350
C_SLOT_US = 290
IDLE_LIMIT_US = 3_000_000  # without a keepalive for this long, the stub ends its sessions
PAUSED_PERIOD_US = 1_000_000  # slot cadence while paused: keeps the sessions, costs ~0.15% airtime

# Live BLE connection structs of the stock SDC (docs/stock-roy-coexistence-handoff.md).
CONN_BASE = 0x20002D10
CONN_SIZE = 0x388
CONN_SLOTS = 4
CONN_NEXT_EVENT = 0x308
CONN_RX_PACKETS = 0x120


@dataclass
class Heard:
    controller_id: int | None  # None: a valid packet that didn't decrypt
    cycle: int
    end_us: int


@dataclass
class Stats:
    cycles: int
    starts: tuple[int, int, int]
    locked: int
    corrected: int
    blocked: int
    cancelled: int
    heard: int
    crc_failed: int
    other_address: int
    done: bool
    errors: tuple[int, int, int]
    overrun: int
    idle_signals: int


def build(directory: Path) -> Path:
    return build_firmware("stock_probe.c", "stock_probe.ld", directory / "stock_probe.elf", "-std=c11", "-Os", "-fropi")


def beacon(channel: int, nonce: int, timestamp: int) -> bytes:
    """S0, LENGTH, S1 (not on air), then roy/host.cpp build_beacon's empty connection layer."""
    return (bytes((4, 16, 0, 0xF8, 0xFF, 0xFF, 0xFF, 0xFF, channel, nonce & 0xFF, nonce >> 8))
            + timestamp.to_bytes(6, "little") + bytes((0, 0, 0)))


class WakeProbe:
    """The stub in Roy's RAM. All methods are SWD memory accesses on a live stock image."""

    def __init__(self, link: RoyLink, bond: dict, *, period_us: int = PERIOD_US,
                 beacon_slot_us: int = BEACON_SLOT_US, c_slot_us: int = C_SLOT_US,
                 c_offset_us: int = C_OFFSET_US):
        if period_us < 4000:
            raise ValueError("MPSL grants normal requests only ~4000 µs ahead")
        self.link = link
        self.host_id = bond["host_id"]
        self.network_key = bytes.fromhex(bond["network_key"])
        self.period_us: int | None = period_us
        self.slots = (beacon_slot_us, c_slot_us, c_offset_us)
        self.nonce = secrets.randbelow(1 << 16)
        self.timestamp_high = 1  # bits 32-47 of every beacon timestamp
        self.keepalive = 0
        self.heard = 0

    def start(self, firmware: Path) -> None:
        link = self.link
        st.verify_image(link)
        st.claim_heap(link, st.WAKE_PROBE_HEAP)
        if self.running():
            self.stop()
        link.command(f"load_image {{{firmware}}} {st.DATA_ALIAS:#x} elf")
        hop = (self.host_id & 0xFF) % 11 + 5
        radio = (3, 0, 0, 4, 1, 0x00100108, 0x01040028, self.host_id, self.host_id,
                 0x030201F0, 0x504, 0, 0x02, 3, 0x108421, 0xFFFFFF, 1)
        frequencies = b"".join(bytes(FREQUENCIES[(seek + n * hop) % 37] for n in range(3))
                               for seek in SEEK_CHANNELS) + b"\0\0\0"
        timestamp = self.timestamp_high << 32
        beacons = b"".join(beacon((seek + n * hop) % 37, self.nonce, timestamp + 2000 * n)
                           for seek in SEEK_CHANNELS for n in range(2))
        header = struct.pack("<IiiIII", 0, 0, 0, 0, 0, IDLE_LIMIT_US)
        beacon_slot, c_slot, c_offset = self.slots
        timing = struct.pack("<II3II", self.period_us or PAUSED_PERIOD_US, c_offset, beacon_slot, beacon_slot, c_slot, TX_AT_US)
        config = header + timing + struct.pack("<17I", *radio) + frequencies + beacons
        assert len(config) == 0xF8, hex(len(config))
        # The stub takes the MPSL entry points from the host (app/stock_image.h finds them in
        # other builds; st.verify_image limits this tool to the stock one).
        links = struct.pack("<5I", *(address | 1 for address in STOCK_MPSL), STOCK_SESSION_TABLE)
        config += bytes(0x248 - len(config)) + links
        self._write(STATE, config + bytes(0x280 - len(config)))
        st.call_in_thread(link, "wdt_thread_id", ENTRY, RESUME)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            magic, setup, code = link.read_words(STATE, 3)
            if magic == MAGIC:
                return
            if setup:
                raise RuntimeError(f"wake probe setup failed at step {setup} (MPSL error {code - (1 << 32) if code >> 31 else code})")
            time.sleep(0.02)
        raise RuntimeError("the wake probe didn't start (wdt_thread_id didn't run it)")

    def set_period(self, period_us: int | None) -> None:
        """Listen with a burst every period_us, or pause (None): the sessions stay open, the
        radio is left alone and the slots come once a second. Takes effect within a cycle."""
        if period_us is not None and period_us < 4000:
            raise ValueError("MPSL grants normal requests only ~4000 µs ahead")
        paused = period_us is None
        self.link.write_words(STATE + 0x18, PAUSED_PERIOD_US if paused else period_us)
        self.link.write_words(STATE + 0x244, int(paused))
        self.period_us = None if paused else period_us

    def cycles(self) -> int:
        return self.link.read_words(STATE + 0x128, 1)[0]

    def running(self) -> bool:
        magic, = self.link.read_words(STATE, 1)
        done, = self.link.read_words(STATE + 0x190, 1)
        return magic == MAGIC and not done

    def poll(self) -> list[Heard]:
        """Keep the stub alive and return connection requests heard since the last poll."""
        self.keepalive += 1
        self.link.write_words(STATE + 0x10, self.keepalive)
        heard, = self.link.read_words(STATE + 0x148, 1)
        if heard == self.heard:
            return []
        self.heard = heard
        cycle, _, end_us = self.link.read_words(STATE + 0x14C, 3)
        packet = self.link.read_bytes(STATE + 0x158, 48)
        stamp, = self.link.read_words(STATE + 0x23C, 1)
        return [Heard(self.identify(packet, stamp), cycle, end_us)]

    def identify(self, packet: bytes, stamp: int) -> int | None:
        header, length = packet[0], packet[1]
        ciphertext = packet[3:3 + min(length, 45)]
        first = (self.timestamp_high << 32) | stamp
        # The request is bound to the interval that carries it: two beacons after the first.
        for timestamp in (first + 4000, first + 2000, first + 6000, first):
            plaintext = decrypt(self.network_key, header, ciphertext, counter=0,
                                iv=legacy_iv(timestamp, self.nonce))
            if plaintext is not None:
                try:
                    return connection_request(plaintext).uuid
                except ValueError:
                    return None
        return None

    def stats(self) -> Stats:
        w = self.link.read_words(STATE + 0x128, 34)
        signed = lambda x: x - (1 << 32) if x >> 31 else x
        return Stats(cycles=w[0], starts=tuple(w[1:4]), locked=w[4], corrected=w[5], blocked=w[6],
                     cancelled=w[7], heard=w[8], crc_failed=w[24], other_address=w[25], done=bool(w[26]),
                     errors=tuple(signed(x) for x in self.link.read_words(STATE + 0x1A4, 3)),
                     overrun=self.link.read_words(STATE + 0x1B0, 1)[0],
                     idle_signals=self.link.read_words(STATE + 0x240, 1)[0])

    def stop(self, timeout: float = 1.0) -> None:
        """End the sessions at their next START. They stay open but idle; the next start()
        closes them."""
        self.link.write_words(STATE + 0x0C, 1)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.link.read_words(STATE + 0x190, 1)[0]:
                return
            time.sleep(0.02)

    def _write(self, address: int, data: bytes) -> None:
        words = struct.unpack(f"<{len(data) // 4}I", data)
        for at in range(0, len(words), 32):
            self.link.write_words(address + 4 * at, *words[at:at + 32])


def link_rates(link: RoyLink, seconds: float = 1.0) -> dict[int, float]:
    """Packets received per second on each live Frame BLE link (SDC per-link counter)."""
    def sample():
        return {k: link.read_words(CONN_BASE + k * CONN_SIZE + CONN_RX_PACKETS, 1)[0] for k in range(CONN_SLOTS)}, \
               {k: link.read_words(CONN_BASE + k * CONN_SIZE + CONN_NEXT_EVENT, 1)[0] for k in range(CONN_SLOTS)}
    counts0, events0 = sample()
    t0 = time.monotonic()
    time.sleep(seconds)
    counts1, events1 = sample()
    dt = time.monotonic() - t0
    return {k: round(((counts1[k] - counts0[k]) & 0xFFFFFFFF) / dt) for k in range(CONN_SLOTS)
            if events1[k] != events0[k]}


def main() -> None:
    from roy.host import load_bond, program_lock
    from roy.openocd import openocd_session
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--seconds", type=float, default=30)
    parser.add_argument("--period", type=int, default=PERIOD_US, help="µs between probe bursts")
    parser.add_argument("--beacon-slot", type=int, default=BEACON_SLOT_US)
    parser.add_argument("--c-slot", type=int, default=C_SLOT_US)
    parser.add_argument("--c-offset", type=int, default=C_OFFSET_US)
    parser.add_argument("--bond", type=Path,
                        default=Path.home() / ".local/state/nice-touch/right-touch-plus.bond.json")
    args = parser.parse_args()
    bond = load_bond(args.bond)
    with program_lock(), openocd_session() as connection, tempfile.TemporaryDirectory() as temp:
        link = RoyLink(connection)
        firmware = build(Path(temp))
        print("Frame links before (packets/s per link):", link_rates(link, 2), flush=True)
        probe = WakeProbe(link, bond, period_us=args.period, beacon_slot_us=args.beacon_slot,
                          c_slot_us=args.c_slot, c_offset_us=args.c_offset)
        probe.start(firmware)
        print(f"probe running: a burst every {args.period} µs", flush=True)
        start = time.monotonic()
        next_report = start
        try:
            while time.monotonic() - start < args.seconds:
                for heard in probe.poll():
                    who = f"{heard.controller_id:016x}" if heard.controller_id else "undecrypted packet"
                    print(f"{time.monotonic() - start:6.1f} s  HEARD {who} (cycle {heard.cycle}, "
                          f"ends {heard.end_us} µs into slot C)", flush=True)
                if time.monotonic() >= next_report:
                    next_report += 3
                    s = probe.stats()
                    print(f"{time.monotonic() - start:6.1f} s  cycles {s.cycles} starts {s.starts} "
                          f"locked {s.locked} corrected {s.corrected} blocked {s.blocked} cancelled {s.cancelled} "
                          f"overrun {s.overrun} idle {s.idle_signals} crc-failed {s.crc_failed} other {s.other_address} "
                          f"errors {s.errors} done {s.done}", flush=True)
                    print("        Frame links:", link_rates(link, 0.5), flush=True)
                time.sleep(0.1)
        finally:
            probe.stop()
            print("stopped; Frame links after:", link_rates(link, 2), flush=True)


if __name__ == "__main__":
    main()
