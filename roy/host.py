"""Run a Pulsar host on Roy and read a bonded Touch Plus controller's input.

`roy_session` loads roy/host.c into Roy's RAM over SWD and yields a `Host`.
Roy decrypts the controller's uplink and runs the orientation filter itself.
Each `Host.poll` reads the newest frame Roy wrote (inputs, orientation, link
counters) and answers connection requests. Bit-banged SWD costs about 230 µs
per 32-bit word, so a poll reads 21 words and the raw IMU ring is only drained
for recordings. The SteamVR service in nice_touch_service.py publishes frames
to the driver.
"""

import argparse
import contextlib
import fcntl
import json
import os
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable, Iterator
from dataclasses import dataclass
from pathlib import Path

from pulsar_link import (
    BEACON_PERIOD_US,
    connection_accept,
    connection_request,
    decrypt,
    legacy_iv,
)
from roy.pair import RoyLink, open_connection
from touch_plus_input import ControllerState, imu_sample


ROY_DIR = Path(__file__).resolve().parent
MAILBOX = 0x20010000
RING = MAILBOX + 0x80
RING_ENTRIES = 64
ENTRY_SIZE = 144
NOTIFICATIONS = MAILBOX + 0x2480
NOTIFICATION_SIZE = 36
IMU_RING = MAILBOX + 0x2B40
IMU_ENTRIES = 128
IMU_ENTRY_SIZE = 24
FRAMES = MAILBOX + 0x3740
FRAME_COUNT = 8
FRAME_SIZE = 104
FRAME_FORMAT = "<8I4f3f12s2I3f3f"
# Order of the raw notification bytes in a frame's input field: (id, size).
FRAME_INPUTS = ((4, 1), (0, 1), (9, 2), (3, 3), (2, 4))
MAGIC = 0x504C5352
CONNECTED_SLOT = 1
KEEPALIVE_PERIOD = 0.5
# vrserver's CRoyDongle takes this lock before it reflashes Roy. Holding it
# while our program runs stops SteamVR from reprogramming Roy underneath us.
VRSERVER_PROGRAM_LOCK = Path("/tmp/roy_dongle_program.lock")


class RoyBusy(RuntimeError):
    pass


class HostLink(RoyLink):
    def write_words(self, address: int, *words: int) -> None:
        values = " ".join(str(word) for word in words)
        self.command(f"write_memory {address:#x} 32 {{{values}}}")

    def read_words(self, address: int, count: int) -> list[int]:
        return self.read(address, count, 32)

    def read_bytes(self, address: int, count: int) -> bytes:
        """Read with 32-bit accesses, which cost a quarter of byte reads over SWD."""
        start = address & ~3
        words = (address + count - start + 3) // 4
        data = struct.pack(f"<{words}I", *self.read_words(start, words))
        return data[address - start:address - start + count]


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


@dataclass
class LinkStats:
    beacons: int = 0
    uplinks: int = 0
    mic_failed: int = 0
    crc_failed: int = 0
    last_uplink: int = 0
    imu_dropped: int = 0


class Host:
    def __init__(self, link: HostLink, bond: dict, *, log: Callable[[str], None] = print):
        self.link = link
        self.host_id = bond["host_id"]
        self.network_key = bytes.fromhex(bond["network_key"])
        self.device_key = bytes.fromhex(bond["device_key"])
        self.session_nonce = secrets.randbelow(1 << 16)
        self.timestamp_base = 1_000_000
        self.timestamp_adjust = 0
        self.log = log
        self.keepalive = 0
        self.next_keepalive = 0.0
        self.read_index = 0
        self.imu_index = 0
        self.frame_index = 0
        self.connected_uuid: int | None = None
        self.state = ControllerState()
        self.seen_counts: dict[int, bytes] = {}
        self.imu_count = 0
        self.stats = LinkStats()

    def start(self, firmware: Path) -> None:
        link = self.link
        link.command(f"reset halt; load_image {{{firmware}}} 0 elf")
        link.write_words(MAILBOX, 0, self.host_id, self.session_nonce, 0, 0, 0)
        link.write_words(MAILBOX + 0x34, 1 << CONNECTED_SLOT, self.timestamp_base, 0)
        link.write_words(MAILBOX + 0x40, *struct.unpack("<4I", self.device_key))
        link.write_words(MAILBOX + 0x5C, CONNECTED_SLOT, 0)
        link.write_words(MAILBOX + 0x68, 0)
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

        Roy slews to it by at most 10 µs per beacon (2 ms): the controller ignores
        timestamps that jump by more than 50 µs (see roy/host.c ADJUST_SLEW_PER_BEACON).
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

    def poll(self) -> Frame | None:
        """Read Roy's newest frame, or None if Roy has not written one since the last poll."""
        now = time.monotonic()
        if now >= self.next_keepalive:
            self.keepalive += 1
            self.link.write_words(MAILBOX + 0x0C, self.keepalive)
            status = self.link.read_words(MAILBOX + 0x3C, 1)[0]
            if status:
                raise RuntimeError(f"Roy host program stopped with status {status}")
            self.next_keepalive = now + KEEPALIVE_PERIOD
        count = self.link.read_words(MAILBOX + 0x64, 1)[0]
        if count == self.frame_index:
            return None
        raw = self.link.read_bytes(FRAMES + (count - 1) % FRAME_COUNT * FRAME_SIZE, FRAME_SIZE)
        received = time.monotonic()
        (index, beacons, uplinks, last_uplink, rx_count, imu_count, imu_timestamp, flags,
         qw, qx, qy, qz, rx, ry, rz, inputs, mic_failed, crc_failed,
         ax, ay, az, gx, gy, gz) = struct.unpack(FRAME_FORMAT, raw)
        if index != count:
            return None  # Roy lapped the ring during the read; try again
        self.frame_index = count
        s = self.stats
        s.beacons, s.uplinks, s.last_uplink, s.mic_failed, s.crc_failed = (
            beacons, uplinks, last_uplink, mic_failed, crc_failed)
        self.imu_count = imu_count

        if rx_count - self.read_index > RING_ENTRIES:
            self.read_index = rx_count - RING_ENTRIES
        while self.read_index < rx_count:
            entry = self.link.read_bytes(RING + self.read_index % RING_ENTRIES * ENTRY_SIZE, ENTRY_SIZE)
            self.read_index += 1
            self.handle(entry)

        at = 0
        for bit, (identifier, size) in enumerate(FRAME_INPUTS):
            data = inputs[at:at + size]
            at += size
            if inputs[11] >> bit & 1 and self.seen_counts.get(identifier) != data:
                self.seen_counts[identifier] = data
                self.state = self.state.update(identifier, data)
        return Frame(index, received, imu_timestamp, bool(flags & 1), (qw, qx, qy, qz), (rx, ry, rz),
                     (ax, ay, az), (gx, gy, gz))

    def drain_imu(self) -> list[ImuSample]:
        """Copy raw IMU samples from Roy's ring. Slow over SWD; for recordings only."""
        return self.read_imu(self.link.read_words(MAILBOX + 0x60, 1)[0])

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
            self.link.read_bytes(IMU_RING + start * IMU_ENTRY_SIZE, length * IMU_ENTRY_SIZE)
            for start, length in spans)
        samples = []
        for i in range(count):
            seq = struct.unpack_from("<I", raw, i * IMU_ENTRY_SIZE)[0]
            if seq != self.imu_index + i + 1:
                break  # Roy is writing this slot; read it next poll.
            samples.append(ImuSample(seq, received, raw[i * IMU_ENTRY_SIZE + 4:i * IMU_ENTRY_SIZE + 22]))
        self.imu_index += len(samples)
        return samples

    def handle(self, entry: bytes) -> None:
        beacon, _, address, offset = struct.unpack_from("<IBBH", entry)
        packet = entry[8:]
        header, length = packet[0], packet[1]
        if address - 1 == 0:
            self.handle_request(beacon, header, packet[3:3 + length], offset)

    def handle_request(self, beacon: int, header: int, ciphertext: bytes, offset: int) -> None:
        for delta in (0, -1, 1, -2, 2):
            iv = legacy_iv(self.timestamp(beacon + delta), self.session_nonce)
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
        self.log(
            f"beacon {beacon} (+{offset}us): connection request from {request.uuid:016x}, "
            f"type {request.device_type:08x}, CL v{request.cl_version}, slots {request.slots}")
        accept = connection_accept(request, CONNECTED_SLOT, use_device_nonce=False)
        self.link.command(f"write_memory {MAILBOX + 0x18:#x} 8 {{{' '.join(map(str, accept))}}}")
        self.link.write_words(MAILBOX + 0x28, len(accept))
        self.link.write_words(MAILBOX + 0x14, 6)
        self.connected_uuid = request.uuid

    def summary(self) -> str:
        s = self.stats
        return (f"{s.beacons} beacons, {s.uplinks} uplinks decrypted (latest at beacon {s.last_uplink}), "
                f"{s.mic_failed} MIC failures, {s.crc_failed} CRC failures, {self.imu_count} IMU samples")


def build_firmware(directory: Path) -> Path:
    firmware = directory / "host.elf"
    subprocess.run([
        "clang", "--target=arm-none-eabi", "-mcpu=cortex-m4", "-mthumb", "-mfloat-abi=hard",
        "-mfpu=fpv4-sp-d16", "-fno-math-errno", "-O2", "-ffreestanding",
        "-fno-builtin", "-Wall", "-Wextra", "-Werror", "-nostdlib", "-fuse-ld=lld",
        f"-Wl,-T,{ROY_DIR / 'host.ld'}", str(ROY_DIR / "host.c"), "-o", str(firmware),
    ], check=True)
    return firmware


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
def roy_session(bond: dict, *, log: Callable[[str], None] = print) -> Iterator[Host]:
    """Load the host program into Roy and yield it. Roy returns to its stock image on exit."""
    with program_lock(), tempfile.TemporaryDirectory(prefix="nice-touch-host-") as temporary:
        firmware = build_firmware(Path(temporary))
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            port = reservation.getsockname()[1]
        openocd = [
            "openocd", "-c", f"gdb_port disabled; tcl_port {port}; telnet_port disabled",
            "-c", "bindto 127.0.0.1", "-f", str(ROY_DIR / "swd.cfg"), "-c", "init",
        ]
        with tempfile.TemporaryFile() as openocd_log:
            process = subprocess.Popen(openocd, stdout=openocd_log, stderr=openocd_log)
            try:
                with open_connection(process, port) as connection:
                    host = Host(HostLink(connection), bond, log=log)
                    try:
                        host.start(firmware)
                        yield host
                    finally:
                        with contextlib.suppress(ConnectionError, RuntimeError, OSError):
                            host.link.command("reset run")
            except (ConnectionError, RuntimeError) as error:
                openocd_log.seek(0)
                lines = openocd_log.read().decode(errors="replace").splitlines()
                raise RuntimeError(f"{error}\n" + "\n".join(lines[-8:])) from error
            finally:
                process.terminate()
                process.wait(timeout=5)


def load_bond(path: Path) -> dict:
    bond = json.loads(path.read_text())
    if not bond.get("confirmed"):
        raise ValueError(f"{path} is not a confirmed bond")
    return bond


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("bond", type=Path, help="confirmed bond file from roy.pair")
    parser.add_argument("--duration", type=float, default=30, help="seconds to run the host")
    parser.add_argument("--watch", action="store_true", help="print the decoded controller state as it changes")
    parser.add_argument("--imu", action="store_true", help="print every raw IMU sample (slows polling)")
    parser.add_argument("--orientation", action="store_true", help="print Roy's orientation estimate twice a second")
    parser.add_argument("--record", type=Path, help="write every IMU sample to this file as JSON lines")
    args = parser.parse_args()
    if not 0 < args.duration <= 600:
        parser.error("duration must be greater than zero and at most 600 seconds")
    bond = load_bond(args.bond)

    def log(message: str) -> None:
        print(message, flush=True)

    record = args.record.open("w") if args.record else None
    try:
        with roy_session(bond, log=log) as host:
            log("Roy is beaconing. Wake the controller with any button.")
            start = time.monotonic()
            end = start + args.duration
            next_summary = start + 5
            next_orientation = start
            before = host.state
            while time.monotonic() < end:
                frame = host.poll()
                if frame is None:
                    time.sleep(0.001)
                    continue
                changed, before = host.state != before, host.state
                samples = host.drain_imu() if args.imu or record else []
                for sample in samples:
                    if args.imu:
                        timestamp, axes = imu_sample(sample.data)
                        log(f"imu {sample.seq} {timestamp} {axes}")
                    if record:
                        record.write(json.dumps({
                            "seq": sample.seq, "t": round(sample.received - start, 4),
                            "data": sample.data.hex(), "buttons": sorted(host.state.buttons)}) + "\n")
                if args.watch and changed:
                    log(f"{time.monotonic() - start:8.3f}s {host.state.describe()}")
                if args.orientation and time.monotonic() >= next_orientation:
                    next_orientation = time.monotonic() + 0.5
                    log(f"{time.monotonic() - start:8.3f}s valid {frame.orientation_valid} q "
                        f"{' '.join(f'{c:+.3f}' for c in frame.q)} rate {' '.join(f'{c:+.2f}' for c in frame.rate)}")
                if time.monotonic() >= next_summary:
                    log(host.summary())
                    next_summary += 5
            log(host.summary())
    except (RuntimeError, RoyBusy, ValueError) as error:
        sys.exit(str(error))
    finally:
        if record:
            record.close()


if __name__ == "__main__":
    main()
