"""Host a bonded Touch Plus on Roy and publish it to the nice_touch SteamVR driver.

Runs alongside SteamVR (see steamvr/nice-touch.service). While it runs, Roy is
hosting the Quest controller and the Frame's own controllers cannot connect;
stopping the service returns Roy to its stock firmware within a few seconds.

The state block layout is steamvr/src/shared_state.h.
"""

import argparse
import mmap
import os
import signal
import struct
import sys
import time
import zlib
from pathlib import Path

from pulsar.touch_input import ControllerState
from roy.host import Frame, RoyBusy, load_bond, roy_session
from service.imu_fusion import ClockMap
from service.phase_lock import PhaseLock

STATE_MAGIC = 0x3153544E
STATE_FORMAT = "<8I2d4f3f4f4xQ3f3fI4x"
STATE_SIZE = struct.calcsize(STATE_FORMAT)
assert STATE_SIZE == 136
STANDARD_GRAVITY = 9.80665

CONNECTED = 1
ORIENTATION_VALID = 2
# Bit layouts of the Buttons and Touches enums in steamvr/src/shared_state.h. These differ
# from the notification bits in pulsar/touch_input.py.
BUTTON_BITS = {"a": 0, "b": 1, "stick": 2, "system": 3}
TOUCH_BITS = {"a": 0, "b": 1, "stick": 2, "thumbrest": 3, "trigger": 4, "trigger2": 5}
LINK_TIMEOUT_BEACONS = 100  # 200 ms without an uplink means the controller is gone
DEFAULT_BOND = Path.home() / ".local/state/nice-touch/right-touch-plus.bond.json"
# Text file holding a trim in µs for the LED phase lock (service/phase_lock.py): positive values
# make the LED pulse land later relative to the camera exposure.
PHASE_TRIM_FILE = Path("/dev/shm/nice-touch-right-phase")


def bits(names: frozenset[str], table: dict[str, int]) -> int:
    return sum(1 << table[name] for name in names if name in table)


class Publisher:
    def __init__(self, path: Path, hand: int):
        self.path = path
        self.hand = hand
        self.seq = 0
        fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
        try:
            os.ftruncate(fd, STATE_SIZE)
            self.map = mmap.mmap(fd, STATE_SIZE)
        finally:
            os.close(fd)

    def publish(self, *, connected: bool, state: ControllerState, frame: Frame,
                sample_time: float, serial: int, imu_timestamp: int) -> None:
        self.seq = (self.seq + 1) & 0xFFFFFFFF
        flags = (CONNECTED if connected else 0) | (ORIENTATION_VALID if connected and frame.orientation_valid else 0)
        battery = 255 if state.battery is None else state.battery
        fields = [
            STATE_MAGIC, self.seq, flags, bits(state.buttons, BUTTON_BITS), bits(state.touches, TOUCH_BITS),
            battery, self.hand, 0, sample_time, time.monotonic(), *frame.q, *frame.rate,
            state.trigger, state.grip, state.stick_x, state.stick_y, serial,
            *(a * STANDARD_GRAVITY for a in frame.accel), *frame.gyro, imu_timestamp & 0xFFFFFFFF,
        ]
        block = bytearray(struct.pack(STATE_FORMAT, *fields))
        struct.pack_into("<I", block, 28, zlib.crc32(block))
        self.map[:] = block

    def close(self) -> None:
        # Leave a disconnected block so the driver drops the controller at once.
        block = bytearray(STATE_SIZE)
        struct.pack_into("<3I", block, 0, STATE_MAGIC, self.seq + 1, 0)
        struct.pack_into("<d", block, 40, time.monotonic())
        struct.pack_into("<I", block, 28, zlib.crc32(block))
        self.map[:] = block
        self.map.close()


class Stop(Exception):
    pass


def run(bond_path: Path, publisher: Publisher, log) -> None:
    bond = load_bond(bond_path)
    serial = int(bond["controller_id"], 16)
    with roy_session(bond, log=log) as host:
        log(f"Roy is hosting controller {bond['controller_id']}")
        clock = ClockMap()
        phase = PhaseLock(host, log, PHASE_TRIM_FILE)
        try:
            serve(host, phase, clock, publisher, serial, log)
        finally:
            phase.close()


def serve(host, phase: PhaseLock, clock: ClockMap, publisher: Publisher, serial: int, log) -> None:
    was_connected = False
    next_summary = time.monotonic() + 60
    while True:
        phase.step()
        frame = host.poll()
        if frame is None:
            time.sleep(0.0005)
            continue
        stats = host.stats
        connected = stats.uplinks > 0 and stats.beacons - stats.last_uplink < LINK_TIMEOUT_BEACONS
        if connected != was_connected:
            log("controller connected" if connected else "controller disconnected")
            was_connected = connected
        sample_time = clock.convert(frame.imu_timestamp, frame.received)
        publisher.publish(connected=connected, state=host.state, frame=frame,
                          sample_time=sample_time, serial=serial, imu_timestamp=frame.imu_timestamp)
        if time.monotonic() >= next_summary:
            log(host.summary())
            next_summary += 60


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--bond", type=Path, default=DEFAULT_BOND, help="confirmed bond file from roy.pair")
    parser.add_argument("--state", type=Path, default=Path("/dev/shm/nice-touch-right"),
                        help="shared state file the driver reads")
    parser.add_argument("--hand", choices=("left", "right"), default="right")
    args = parser.parse_args()

    def log(message: str) -> None:
        print(message, flush=True)

    def stop(signum, frame):
        raise Stop()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    publisher = Publisher(args.state, 1 if args.hand == "right" else 0)
    try:
        while True:
            try:
                run(args.bond, publisher, log)
            except (RuntimeError, RoyBusy, OSError, ConnectionError) as error:
                log(f"Roy session ended: {error}")
                time.sleep(3)
    except Stop:
        log("stopping; Roy returns to its stock firmware")
    except ValueError as error:
        sys.exit(str(error))
    finally:
        publisher.close()


if __name__ == "__main__":
    main()
