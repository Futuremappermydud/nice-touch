"""Probe a bonded Touch Plus controller’s radio link, input, timing and IMU.

`roy_session` loads roy/host.cpp into Roy's RAM over SWD and yields a `Host`.
Roy decrypts the controller's uplink and runs the orientation filter itself.
Each `Host.poll` reads the newest frame Roy wrote (inputs, orientation, link
counters) and answers connection requests. The SteamVR service uses hardware SPI
for frame reads, with SWD as a fallback. The raw IMU ring is drained only for
recordings.
"""

import argparse
import contextlib
import fcntl
import json
import os
import secrets
import struct
import sys
import tempfile
import time
from collections.abc import Callable, Iterator
from dataclasses import dataclass
from pathlib import Path

from pulsar.link import (
    BEACON_PERIOD_US,
    connection_accept,
    connection_request,
    decrypt,
    legacy_iv,
)
from pulsar.touch_input import ControllerState, imu_sample
from roy.openocd import RoyLink, build_firmware, openocd_session
from roy.spi import SECONDARY, SpiFrames


MAILBOX = 0x20010000
SECONDARY_OFFSET = 0x5000
RING = MAILBOX + 0x80
RING_ENTRIES = 64
ENTRY_SIZE = 144
RX_TIMESTAMPS = MAILBOX + 0x4858
RX_WINDOWS = MAILBOX + 0x4A58
RX_TIMING = MAILBOX + 0x4A7C
RX_SLOTS = 5
BLE_SCAN = MAILBOX + 0x4ACC
BLE_TARGET = struct.Struct("<6s2xII6sBB")
PROBE = MAILBOX + 0x4B04  # probe_period, probe_burst, probe_bursts (roy/host.cpp probe mode)
NOTIFICATIONS = MAILBOX + 0x2480
NOTIFICATION_SIZE = 36
IMU_RING = MAILBOX + 0x2B40
IMU_ENTRIES = 128
IMU_ENTRY_SIZE = 24
FRAMES = MAILBOX + 0x3740
FRAME_COUNT = 8
FRAME_SIZE = 104
FRAME_FORMAT = "<8I4f3f12s2I3f3f"
# An SPI reply carries the endpoint's newest frame, then imu_count, imu_first and
# imu_entries, then the raw IMU entries after the ones the request said the host has,
# at most SPI_IMU_TAIL (roy/host.cpp spi_reply).
SPI_IMU_TAIL = 32
SPI_PAYLOAD = FRAME_SIZE + 12 + SPI_IMU_TAIL * IMU_ENTRY_SIZE
# Order of the raw notification bytes in a frame's input field: (id, size).
FRAME_INPUTS = ((4, 1), (0, 1), (9, 2), (3, 3), (2, 4))
MAGIC = 0x504C5352
CONNECTED_SLOT = 1
SECONDARY_SLOT = 3  # leave room for two slots per controller
# Downlink: one transport-layer register frame that Roy repeats in the next beacons
# (roy/host.cpp dl_*). See docs/led-phase-lock.md "Downlink".
DL_MASK = MAILBOX + 0x4284
DL_REMAINING = MAILBOX + 0x4288
DL_HEADER = MAILBOX + 0x4290  # dl_data follows the 4 header bytes
DOWNLINK_MAX = 32
DOWNLINK_REPEAT = 16  # beacons; the controller ignores the repeats
# The controller drops a frame whose register, sequence and direction all match the
# previous one, so every sender on the Frame takes sequence numbers from this counter.
DOWNLINK_SEQ_FILE = Path("/tmp/nice-touch-downlink-seq")
KEEPALIVE_PERIOD = 0.5
# vrserver's CRoyDongle takes this lock before it reflashes Roy. Holding it
# while our program runs stops SteamVR from reprogramming Roy underneath us.
VRSERVER_PROGRAM_LOCK = Path("/tmp/roy_dongle_program.lock")


class RoyBusy(RuntimeError):
    pass


def next_downlink_seq() -> int:
    try:
        seq = (int(DOWNLINK_SEQ_FILE.read_text()) + 1) & 0xF
    except (OSError, ValueError):
        seq = 0
    DOWNLINK_SEQ_FILE.write_text(str(seq))
    return seq


def send_register(link: RoyLink, register: int, data: bytes = b"", *, read: bool = False,
                  slot: int = CONNECTED_SLOT, repeat: int = DOWNLINK_REPEAT) -> int:
    """Queue a register read or write to the connected controller and return its sequence number.

    Roy carries it in the next `repeat` beacons, replacing any frame still queued.
    """
    if len(data) > DOWNLINK_MAX:
        raise ValueError(f"at most {DOWNLINK_MAX} data bytes")
    seq = next_downlink_seq()
    link.write_words(DL_REMAINING, 0)
    link.write_words(DL_MASK, 1 << slot, 0, len(data))
    frame = bytes([register, seq | (0x10 if read else 0), 0, 0]) + data
    frame += bytes(-len(frame) % 4)
    link.write_words(DL_HEADER, *struct.unpack(f"<{len(frame) // 4}I", frame))
    link.write_words(DL_REMAINING, repeat)
    return seq


@dataclass(frozen=True)
class ImuSample:
    seq: int
    received: float  # time.monotonic() when the host read it
    data: bytes


@dataclass(frozen=True)
class Frame:
    index: int
    received: float          # time.monotonic() when the host read it
    imu_timestamp: int       # controller µs of the newest IMU sample
    orientation_valid: bool
    q: tuple[float, float, float, float]
    rate: tuple[float, float, float]
    accel: tuple[float, float, float]  # newest IMU sample, controller frame, g
    gyro: tuple[float, float, float]   # newest IMU sample, controller frame, rad/s (raw, not bias-corrected)
    # Every raw IMU sample since the previous frame, oldest first. Empty when frames
    # come over SWD, which carries only the newest sample.
    samples: tuple["ImuSample", ...] = ()


@dataclass
class LinkStats:
    beacons: int = 0
    uplinks: int = 0
    mic_failed: int = 0
    crc_failed: int = 0
    last_uplink: int = 0
    imu_dropped: int = 0


class Host:
    def __init__(self, link: RoyLink, bond: dict, *, log: Callable[[str], None] = print,
                 second_bond: dict | None = None):
        self.link = link
        self.host_id = bond["host_id"]
        self.network_key = bytes.fromhex(bond["network_key"])
        self.device_key = bytes.fromhex(bond["device_key"])
        self.controller_id = int(bond["controller_id"], 16) if "controller_id" in bond else None
        self.second: Host | None = None
        self.endpoint_offset = 0
        if second_bond is not None:
            second = Host(link, second_bond, log=log)
            if (second.host_id, second.network_key) != (self.host_id, self.network_key):
                raise ValueError("both controllers must be paired to the same Pulsar host and network key")
            if self.controller_id is None or second.controller_id is None or self.controller_id == second.controller_id:
                raise ValueError("two distinct controller IDs are required")
            self.second = second
            second.endpoint_offset = SECONDARY_OFFSET
        self.session_nonce = secrets.randbelow(1 << 16)
        self.timestamp_base = 1_000_000
        self.timestamp_adjust = 0
        self.log = log
        self.keepalive = 0
        self.next_keepalive = 0.0
        self.read_index = 0
        self.imu_index = 0
        self.frame_index = 0
        self.spi_frames: SpiFrames | None = None
        self.spi_failures = 0
        self.connected_uuid: int | None = None
        self.state = ControllerState()
        self.seen_counts: dict[int, bytes] = {}
        self.imu_count = 0
        self.stats = LinkStats()
        self.accepting = True  # False: log connection requests, don't answer them
        self.requests: list[tuple[float, int, int, int]] = []  # time, beacon, offset, uuid

    def start(self, firmware: Path, windows: tuple[tuple[int, int], ...] = (),
              ble_targets: tuple[bytes, ...] = (), probe: tuple[int, int] = (0, 0)) -> None:
        link = self.link
        link.command(f"reset halt; load_image {{{firmware}}} 0 elf")
        link.write_words(MAILBOX, 0, self.host_id, self.session_nonce, 0, 0, 0)
        link.write_words(MAILBOX + 0x34, 1 << CONNECTED_SLOT, self.timestamp_base, 0)
        link.write_words(MAILBOX + 0x40, *struct.unpack("<4I", self.device_key))
        link.write_words(MAILBOX + 0x5C, CONNECTED_SLOT, 0)
        link.write_words(MAILBOX + 0x68, 0)
        secondary = MAILBOX + SECONDARY_OFFSET
        if self.second is None:
            link.write_words(secondary + 0x5C, 0)
        else:
            link.write_words(secondary + 0x40, *struct.unpack("<4I", self.second.device_key))
            link.write_words(secondary + 0x5C, SECONDARY_SLOT)
            link.write_words(MAILBOX + 0x34, (1 << CONNECTED_SLOT) | (1 << SECONDARY_SLOT))
        link.write_words(RX_WINDOWS, len(windows), *(edge for window in windows for edge in window))
        link.write_words(BLE_SCAN, len(ble_targets))
        link.write_words(PROBE, *probe, 0)
        for index, addr in enumerate(ble_targets):
            link.write_words(BLE_SCAN + 4 + BLE_TARGET.size * index, *struct.unpack("<2I", addr + b"\0\0"))
        link.command("reg sp 0x20020000; reg xpsr 0x01000000; resume 0x20002000")
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            if link.read_words(MAILBOX, 1)[0] == MAGIC:
                return
            time.sleep(0.02)
        raise RuntimeError("Roy host program did not start")

    def timestamp(self, beacon: int) -> int:
        return self.timestamp_base + beacon * BEACON_PERIOD_US + self.timestamp_adjust

    def set_timestamp_adjust(self, adjust_us: int) -> None:
        """Set the target shift of beacon timestamps, which moves the controller's IR LED phase.

        Once a controller has been accepted, Roy slews by at most 10 µs per beacon
        because the controller ignores jumps over 50 µs.
        """
        self.timestamp_adjust = int(adjust_us)
        self.link.write_words(MAILBOX + 0x68, self.timestamp_adjust & 0xFFFFFFFF)

    def read_sync(self) -> tuple[int, int, int, int]:
        """The latest time-sync edge: (seq, beacon, cycles after its TX deadline, its timestamp low word)."""
        beacon, cycles, timestamp, seq = self.link.read_words(MAILBOX + 0x70, 4)
        if cycles & 0x80000000:
            cycles -= 1 << 32
        return seq, beacon, cycles, timestamp

    def raw_timestamp(self, beacon: int, cycles: int = 0) -> float:
        """Beacon-clock µs at `cycles` (64 MHz) after beacon's TX deadline, without timestamp_adjust."""
        return self.timestamp_base + beacon * BEACON_PERIOD_US + cycles / 64.0

    def poll(self, *, accept_connections: bool = True) -> Frame | None:
        """Read Roy's newest frame, or None if Roy has not written one since the last poll."""
        now = time.monotonic()
        if not self.endpoint_offset and now >= self.next_keepalive:
            self.keepalive += 1
            self.link.write_words(MAILBOX + 0x0C, self.keepalive)
            status = self.link.read_words(MAILBOX + 0x3C, 1)[0]
            if status:
                raise RuntimeError(f"Roy host program stopped with status {status}")
            self.next_keepalive = now + KEEPALIVE_PERIOD
        raw = None
        if self.spi_frames is not None:
            try:
                raw = self.spi_frames.read(self.imu_index)
                if self.spi_failures or self.frame_index == 0:
                    self.log("Reading Roy frames over SPI")
                self.spi_failures = 0
            except OSError as error:
                self.spi_failures += 1
                if self.spi_failures == 3:
                    self.log(f"Roy SPI unavailable; reading frames over SWD: {error}")
                    self.spi_frames = None
        if raw is None:
            count = self.link.read_words(MAILBOX + self.endpoint_offset + 0x64, 1)[0]
            if count == self.frame_index:
                return None
            raw = self.link.read_bytes(FRAMES + self.endpoint_offset + (count - 1) % FRAME_COUNT * FRAME_SIZE, FRAME_SIZE)
        else:
            count, = struct.unpack_from("<I", raw)
            if count == self.frame_index:
                return None
        received = time.monotonic()
        tail = raw[FRAME_SIZE:]
        (index, beacons, uplinks, last_uplink, rx_count, imu_count, imu_timestamp, flags,
         qw, qx, qy, qz, rx, ry, rz, inputs, mic_failed, crc_failed,
         ax, ay, az, gx, gy, gz) = struct.unpack(FRAME_FORMAT, raw[:FRAME_SIZE])
        if index != count:
            return None  # Roy lapped the ring during the read; try again
        self.frame_index = count
        samples = tuple(self.read_imu_tail(tail, received)) if tail else ()
        s = self.stats
        s.beacons, s.uplinks, s.last_uplink, s.mic_failed, s.crc_failed = (
            beacons, uplinks, last_uplink, mic_failed, crc_failed)
        self.imu_count = imu_count

        if self.endpoint_offset:
            # Only the primary endpoint scans the shared connection-request ring.
            self.read_index = rx_count
        if rx_count - self.read_index > RING_ENTRIES:
            self.read_index = rx_count - RING_ENTRIES
        while self.read_index < rx_count:
            slot = self.read_index % RING_ENTRIES
            entry = self.link.read_bytes(RING + slot * ENTRY_SIZE, ENTRY_SIZE)
            self.read_index += 1
            if accept_connections:
                self.handle(entry, slot)

        at = 0
        for bit, (identifier, size) in enumerate(FRAME_INPUTS):
            data = inputs[at:at + size]
            at += size
            if inputs[11] >> bit & 1 and self.seen_counts.get(identifier) != data:
                self.seen_counts[identifier] = data
                self.state = self.state.update(identifier, data)
        return Frame(index, received, imu_timestamp, bool(flags & 1), (qw, qx, qy, qz), (rx, ry, rz),
                     (ax, ay, az), (gx, gy, gz), samples)

    def send_register(self, register: int, data: bytes = b"", *, read: bool = False,
                      repeat: int = DOWNLINK_REPEAT) -> int:
        return send_register(self.link, register, data, read=read,
                             slot=SECONDARY_SLOT if self.endpoint_offset else CONNECTED_SLOT,
                             repeat=repeat)

    def downlink_busy(self) -> bool:
        """True while Roy is still repeating the last register frame."""
        return self.link.read_words(DL_REMAINING, 1)[0] != 0

    def notification(self, identifier: int) -> tuple[int, bytes]:
        """How many notifications with this ID Roy has received, and the newest one's data."""
        raw = self.link.read_bytes(NOTIFICATIONS + self.endpoint_offset + identifier * NOTIFICATION_SIZE, NOTIFICATION_SIZE)
        count, _, length = struct.unpack_from("<IIB", raw)
        return count, raw[12:12 + min(length, NOTIFICATION_SIZE - 12)]

    def read_imu_tail(self, tail: bytes, received: float) -> list[ImuSample]:
        """The samples in an SPI reply's IMU tail that this host has not returned yet."""
        imu_count, first, entries = struct.unpack_from("<3I", tail)
        if imu_count < self.imu_index:  # Roy restarted
            self.imu_index = 0
            return []
        if self.imu_index < first:
            if self.imu_index:  # not the first read
                self.stats.imu_dropped += first - self.imu_index
            self.imu_index = first
        samples = []
        for k in range(self.imu_index - first, min(entries, SPI_IMU_TAIL)):
            at = 12 + k * IMU_ENTRY_SIZE
            seq, = struct.unpack_from("<I", tail, at)
            if seq != self.imu_index + 1:
                break  # Roy was writing this slot; it comes in the next reply.
            samples.append(ImuSample(seq, received, tail[at + 4:at + 22]))
            self.imu_index += 1
        return samples

    def drain_imu(self) -> list[ImuSample]:
        """Copy raw IMU samples from Roy's ring. Slow over SWD; for recordings only."""
        return self.read_imu(self.link.read_words(MAILBOX + self.endpoint_offset + 0x60, 1)[0])

    def read_imu(self, imu_count: int) -> list[ImuSample]:
        if imu_count < self.imu_index:  # Roy restarted
            self.imu_index = 0
        if imu_count - self.imu_index > IMU_ENTRIES - 8:
            skipped = imu_count - (IMU_ENTRIES - 8) - self.imu_index
            self.stats.imu_dropped += skipped
            self.imu_index += skipped
        if imu_count == self.imu_index:
            return []
        received = time.monotonic()
        first = self.imu_index % IMU_ENTRIES
        count = imu_count - self.imu_index
        spans = [(first, min(count, IMU_ENTRIES - first))]
        if spans[0][1] < count:
            spans.append((0, count - spans[0][1]))
        raw = b"".join(
            self.link.read_bytes(IMU_RING + self.endpoint_offset + start * IMU_ENTRY_SIZE, length * IMU_ENTRY_SIZE)
            for start, length in spans)
        samples = []
        for i in range(count):
            seq = struct.unpack_from("<I", raw, i * IMU_ENTRY_SIZE)[0]
            if seq != self.imu_index + i + 1:
                break  # Roy is writing this slot; read it next poll.
            samples.append(ImuSample(seq, received, raw[i * IMU_ENTRY_SIZE + 4:i * IMU_ENTRY_SIZE + 22]))
        self.imu_index += len(samples)
        return samples

    def handle(self, entry: bytes, slot: int) -> None:
        beacon, _, address, offset = struct.unpack_from("<IBBH", entry)
        packet = entry[8:]
        header, length = packet[0], packet[1]
        if address - 1 == 0:
            lo, hi = self.link.read_words(RX_TIMESTAMPS + slot * 8, 2)
            timestamp = lo | hi << 32
            self.handle_request(beacon, timestamp, header, packet[3:3 + length], offset)

    def handle_request(self, beacon: int, timestamp: int, header: int, ciphertext: bytes, offset: int) -> None:
        # The phase target may be milliseconds away from the time Roy actually sent.
        # Keep the neighboring-beacon retries for requests on an interval boundary.
        candidates = (timestamp, *(self.timestamp(beacon + delta) for delta in (0, -1, 1, -2, 2)))
        for candidate in dict.fromkeys(candidates):
            iv = legacy_iv(candidate, self.session_nonce)
            plaintext = decrypt(self.network_key, header, ciphertext, counter=0, iv=iv)
            if plaintext is not None:
                break
        else:
            self.log(f"beacon {beacon}: connection request did not decrypt ({len(ciphertext)} bytes)")
            return
        try:
            request = connection_request(plaintext)
        except ValueError as error:
            self.log(f"beacon {beacon}: {error}")
            return
        endpoint = self
        slot = CONNECTED_SLOT
        if self.second is not None:
            if request.uuid == self.second.controller_id:
                endpoint = self.second
                slot = SECONDARY_SLOT
            elif request.uuid != self.controller_id:
                return
            # Give the current accept its full repeat window. Controllers retry requests.
            if self.link.read_words(MAILBOX + 0x14, 1)[0]:
                return
        self.log(
            f"beacon {beacon} (+{offset}us): connection request from {request.uuid:016x}, "
            f"type {request.device_type:08x}, CL v{request.cl_version}, slots {request.slots}")
        self.requests.append((time.monotonic(), beacon, offset, request.uuid))
        if not self.accepting:
            return
        accept = connection_accept(request, slot, use_device_nonce=False)
        self.link.command(f"write_memory {MAILBOX + 0x18:#x} 8 {{{' '.join(map(str, accept))}}}")
        self.link.write_words(MAILBOX + 0x28, len(accept))
        self.link.write_words(MAILBOX + 0x14, 6)
        endpoint.connected_uuid = request.uuid

    def ble_scan_summary(self, target_count: int) -> Iterator[str]:
        for index in range(target_count):
            raw = self.link.read_bytes(BLE_SCAN + 4 + BLE_TARGET.size * index, BLE_TARGET.size)
            addr, directed, other, target, header, channel = BLE_TARGET.unpack(raw)
            line = f"{addr[::-1].hex(':')}: {directed} directed, {other} other advertisements"
            if directed:
                addr_type = "random" if header & 0x80 else "public"
                line += f", last directed to {target[::-1].hex(':')} ({addr_type}) on channel {channel}"
            yield line
        valid, = self.link.read_words(BLE_SCAN + 4 + 2 * BLE_TARGET.size, 1)
        yield f"BLE scanner: {valid} CRC-valid packets total"

    def radio_timing(self) -> Iterator[str]:
        words = self.link.read_words(RX_TIMING, RX_SLOTS * 4)
        for slot in range(RX_SLOTS):
            count, first, last, largest = words[slot * 4:slot * 4 + 4]
            if count:
                yield (f"slot {slot}: {count} CRC-valid packets, approx. {first}–{last} µs "
                       f"after beacon, largest payload {largest} bytes")
            else:
                yield f"slot {slot}: no CRC-valid packets"

    def summary(self) -> str:
        s = self.stats
        return (f"{s.beacons} beacons, {s.uplinks} uplinks decrypted (latest at beacon {s.last_uplink}), "
                f"{s.mic_failed} MIC failures, {s.crc_failed} CRC failures, {self.imu_count} IMU samples"
                + (f", {s.imu_dropped} missed" if s.imu_dropped else ""))


@contextlib.contextmanager
def program_lock() -> Iterator[None]:
    fd = os.open(VRSERVER_PROGRAM_LOCK, os.O_RDWR | os.O_CREAT, 0o666)
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise RoyBusy("another process is programming or hosting Roy") from None
        yield
    finally:
        os.close(fd)


@contextlib.contextmanager
def roy_session(bond: dict, *, log: Callable[[str], None] = print,
                spi_device: Path | None = None, second_bond: dict | None = None,
                windows: tuple[tuple[int, int], ...] = (),
                ble_targets: tuple[bytes, ...] = (), probe: tuple[int, int] = (0, 0)) -> Iterator[Host]:
    """Load the host program into Roy and yield it. Roy returns to its stock image on exit."""
    with (
        program_lock(),
        tempfile.TemporaryDirectory(prefix="nice-touch-host-") as temporary,
        contextlib.ExitStack() as stack,
    ):
        spi_frames = None
        if spi_device is not None:
            try:
                spi_frames = SpiFrames(spi_device, SPI_PAYLOAD)
                stack.callback(spi_frames.close)
            except OSError as error:
                log(f"Could not open {spi_device}; reading Roy frames over SWD: {error}")
        spi_flags = ("-DROY_SPI_FRAMES",) if spi_frames else ()
        firmware = build_firmware(
            "host.cpp", "host.ld", Path(temporary) / "host.elf",
            "-mfloat-abi=hard", "-mfpu=fpv4-sp-d16", "-fno-math-errno", "-O2", *spi_flags)
        with openocd_session() as connection:
            host = Host(RoyLink(connection), bond, log=log, second_bond=second_bond)
            host.spi_frames = spi_frames
            if spi_frames is not None and host.second is not None:
                host.second.spi_frames = SpiFrames(spi_device, SPI_PAYLOAD, SECONDARY)
                stack.callback(host.second.spi_frames.close)
            try:
                host.start(firmware, windows, ble_targets, probe)
                yield host
            finally:
                with contextlib.suppress(ConnectionError, RuntimeError, OSError):
                    host.link.command("reset run")


def load_bond(path: Path) -> dict:
    bond = json.loads(path.read_text())
    if not bond.get("confirmed"):
        raise ValueError(f"{path} is not a confirmed bond")
    return bond


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("bond", type=Path, help="confirmed bond file from build/nice-touch-pair")
    parser.add_argument("--second-bond", type=Path, help="second controller bonded to the same Pulsar network")
    parser.add_argument("--radio-timing", action="store_true", help="report packet timing by slot")
    parser.add_argument("--rx-window", action="append", default=[], metavar="BEGIN:END",
                        help="only listen during this interval in µs after each beacon (repeat up to four times)")
    parser.add_argument("--scan-ble", action="append", default=[], metavar="MAC",
                        help="sample advertisements from this controller in the final gap (up to two addresses)")
    parser.add_argument("--duration", type=float, default=30, help="seconds to run the host")
    parser.add_argument("--watch", action="store_true", help="print the decoded controller state as it changes")
    parser.add_argument("--imu", action="store_true", help="print every raw IMU sample (slows polling)")
    parser.add_argument("--orientation", action="store_true", help="print Roy's orientation estimate twice a second")
    parser.add_argument("--record", type=Path, help="write every IMU sample to this file as JSON lines")
    args = parser.parse_args()
    if not 0 < args.duration <= 600:
        parser.error("duration must be greater than zero and at most 600 seconds")
    windows = []
    for value in args.rx_window:
        try:
            begin, end = map(int, value.split(":"))
        except ValueError:
            parser.error("--rx-window expects BEGIN:END in microseconds")
        if not 0 <= begin < end <= 1850 or end - begin <= 60:
            parser.error("--rx-window must last more than 60 µs and lie within 0–1850 µs")
        windows.append((begin, end))
    windows.sort()
    if len(windows) > 4 or any(a[1] >= b[0] for a, b in zip(windows, windows[1:])):
        parser.error("specify up to four receive windows separated by gaps")
    ble_targets = []
    for value in args.scan_ble:
        try:
            addr = bytes.fromhex(value.replace(":", ""))
        except ValueError:
            parser.error("--scan-ble expects a Bluetooth MAC address")
        if len(addr) != 6:
            parser.error("--scan-ble expects a Bluetooth MAC address")
        ble_targets.append(addr[::-1])
    if ble_targets and (len(ble_targets) > 2 or not windows or windows[-1][1] > 1550):
        parser.error("--scan-ble requires explicit windows ending by 1550 µs and at most two addresses")
    bond = load_bond(args.bond)

    def log(message: str) -> None:
        print(message, flush=True)

    record = args.record.open("w") if args.record else None
    try:
        second_bond = load_bond(args.second_bond) if args.second_bond else None
        with roy_session(bond, log=log, second_bond=second_bond, windows=tuple(windows),
                         ble_targets=tuple(ble_targets)) as host:
            log("Roy is beaconing. Wake the bonded controllers with any button.")
            start = time.monotonic()
            end = start + args.duration
            next_summary = start + 5
            next_orientation = start
            endpoints = [("primary", host)]
            if host.second is not None:
                endpoints.append(("secondary", host.second))
            while time.monotonic() < end:
                got_frame = False
                now = time.monotonic()
                for name, endpoint in endpoints:
                    before = endpoint.state
                    frame = endpoint.poll()
                    if frame is None:
                        continue
                    got_frame = True
                    prefix = f"{name} " if host.second else ""
                    samples = endpoint.drain_imu() if args.imu or record else []
                    for sample in samples:
                        if args.imu:
                            timestamp, axes = imu_sample(sample.data)
                            log(f"{prefix}imu {sample.seq} {timestamp} {axes}")
                        if record:
                            entry = {
                                "seq": sample.seq, "t": round(sample.received - start, 4),
                                "data": sample.data.hex(), "buttons": sorted(endpoint.state.buttons),
                            }
                            if host.second:
                                entry["controller"] = f"{endpoint.controller_id:016x}"
                            record.write(json.dumps(entry) + "\n")
                    if args.watch and endpoint.state != before:
                        log(f"{now - start:8.3f}s {prefix}{endpoint.state.describe()}")
                    if args.orientation and now >= next_orientation:
                        log(f"{now - start:8.3f}s {prefix}valid {frame.orientation_valid} q "
                            f"{' '.join(f'{c:+.3f}' for c in frame.q)} rate "
                            f"{' '.join(f'{c:+.2f}' for c in frame.rate)}")
                if now >= next_orientation:
                    next_orientation = now + 0.5
                if now >= next_summary:
                    for name, endpoint in endpoints:
                        log(f"{name}: {endpoint.summary()}" if host.second else endpoint.summary())
                    next_summary += 5
                if not got_frame:
                    time.sleep(0.001)
            for name, endpoint in endpoints:
                log(f"{name}: {endpoint.summary()}" if host.second else endpoint.summary())
            if args.radio_timing:
                for line in host.radio_timing():
                    log(line)
            if ble_targets:
                for line in host.ble_scan_summary(len(ble_targets)):
                    log(line)
    except (RuntimeError, RoyBusy, ValueError) as error:
        sys.exit(str(error))
    finally:
        if record:
            record.close()


if __name__ == "__main__":
    main()
