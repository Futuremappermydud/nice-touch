"""Keep the Touch Plus IR LED pulses inside XRService's controller-camera exposure.

The controller fires its LEDs on its own clock, which follows the beacon timestamps
Roy sends (period 33,333 µs, a 19 µs pulse centred on d = -9 µs, modulo the period,
by default; cmd 0x28 sets {period, ontime, d}, and on-time 0 turns the LEDs off). XRService exposes the controller cameras for 37 µs every
1/30 s. The two must line up to within about ±10 µs, so:

- `SyncLine` borrows vrserver's handle on the `nrf_time_sync` GPIO (driver_cv holds
  the line; Roy is not running its firmware, so driver_cv leaves it alone).
- `TimeSync` raises the line between two CLOCK_MONOTONIC_RAW reads. Roy timestamps
  the edge in hardware (roy/host.c `time_sync_poll`). A least-squares fit maps host
  time to beacon time.
- `ExposureFeed` reads the exposure times the nice_touch driver taps from driver_cv
  (steamvr/src/exposure_tap.h).
- `PhaseLock` sets the beacon timestamp adjustment so that the LED pulse centre falls
  on the exposure centre, plus a trim in µs read from a file (for calibration).
"""

import ctypes
import fcntl
import math
import os
import struct
import subprocess
import time
from collections import deque
from pathlib import Path

LED_PERIOD_US = 33_333
LED_CENTRE_US = -9.0  # default d (Elk 0x16e84); d is the pulse centre, start = d - ontime/2 (0x156f6)
EXPOSURE_FILE = Path("/dev/shm/nice-touch-exposure")
EXPOSURE_MAGIC = 0x5845544E
GPIOHANDLE_SET_LINE_VALUES = 0xC040B409
SYS_PIDFD_GETFD = 438


def raw_now() -> float:
    return time.clock_gettime(time.CLOCK_MONOTONIC_RAW)


class SyncLine:
    """vrserver's line handle for nrf_time_sync, borrowed with pidfd_getfd."""

    def __init__(self) -> None:
        self.fd: int | None = None
        self.pid: int | None = None
        self.next_check = 0.0

    def _vrserver(self) -> int | None:
        try:
            return int(subprocess.check_output(["pgrep", "-x", "vrserver"]).split()[0])
        except (subprocess.CalledProcessError, ValueError, IndexError):
            return None

    def ready(self) -> bool:
        now = time.monotonic()
        if now < self.next_check:
            return self.fd is not None
        self.next_check = now + 5
        pid = self._vrserver()
        if pid == self.pid and self.fd is not None:
            return True
        self.close()  # never keep a dead vrserver's line: the next one needs it
        if pid is None:
            return False
        handles = []
        for entry in os.listdir(f"/proc/{pid}/fd"):
            try:
                if os.readlink(f"/proc/{pid}/fd/{entry}") == "anon_inode:gpio-linehandle":
                    handles.append(int(entry))
            except OSError:
                pass
        if len(handles) != 1:
            return False
        libc = ctypes.CDLL(None, use_errno=True)
        pidfd = os.pidfd_open(pid)
        try:
            fd = libc.syscall(SYS_PIDFD_GETFD, pidfd, handles[0], 0)
        finally:
            os.close(pidfd)
        if fd < 0:
            return False
        self.fd, self.pid = fd, pid
        return True

    def set(self, value: int) -> None:
        fcntl.ioctl(self.fd, GPIOHANDLE_SET_LINE_VALUES, bytes([value]) + bytes(63))

    def close(self) -> None:
        if self.fd is not None:
            os.close(self.fd)
        self.fd = self.pid = None


class TimeSync:
    """Fit beacon time (µs, without the adjustment) against CLOCK_MONOTONIC_RAW."""

    PERIOD = 0.1
    WINDOW = 20.0
    MAX_SAMPLES = 400

    def __init__(self, host, line: SyncLine, log) -> None:
        self.host = host
        self.line = line
        self.log = log
        self.samples: deque[tuple[float, float, float]] = deque(maxlen=self.MAX_SAMPLES)
        self.pending: tuple[int, float, float] | None = None
        self.next_strobe = 0.0
        self.fit: tuple[float, float, float] | None = None  # (t_ref, beacon_ref, µs per s)
        self.residual_us = math.inf
        self.lost = 0

    def step(self) -> None:
        now = raw_now()
        if self.pending is not None:
            if now - self.pending[1] < 0.004:
                return
            seq0, t0, t1 = self.pending
            self.pending = None
            seq, beacon, cycles, _ = self.host.read_sync()
            self.line.set(0)
            if seq == (seq0 + 1) & 0xFFFFFFFF:
                self.samples.append(((t0 + t1) / 2, self.host.raw_timestamp(beacon, cycles), t1 - t0))
                self._refit()
            else:
                self.lost += 1
            return
        if now < self.next_strobe or not self.line.ready():
            return
        self.next_strobe = now + self.PERIOD
        self.line.set(0)
        seq0 = self.host.read_sync()[0]
        t0 = raw_now()
        self.line.set(1)
        t1 = raw_now()
        self.pending = (seq0, t0, t1)

    def _refit(self) -> None:
        newest = self.samples[-1][0]
        recent = [s for s in self.samples if newest - s[0] <= self.WINDOW]
        if len(recent) < 10:
            return
        # Keep the strobes that bracketed the edge most tightly.
        widths = sorted(s[2] for s in recent)
        limit = max(widths[len(widths) // 2] * 1.5, 5e-6)
        good = [s for s in recent if s[2] <= limit]
        t_ref = sum(s[0] for s in good) / len(good)
        b_ref = sum(s[1] for s in good) / len(good)
        stt = sum((s[0] - t_ref) ** 2 for s in good)
        if stt <= 0:
            return
        rate = sum((s[0] - t_ref) * (s[1] - b_ref) for s in good) / stt
        self.fit = (t_ref, b_ref, rate)
        errors = [s[1] - (b_ref + rate * (s[0] - t_ref)) for s in good]
        self.residual_us = math.sqrt(sum(e * e for e in errors) / len(errors))

    def beacon_at(self, t: float) -> float | None:
        if self.fit is None:
            return None
        t_ref, b_ref, rate = self.fit
        return b_ref + rate * (t - t_ref)


class ExposureFeed:
    def __init__(self, path: Path = EXPOSURE_FILE) -> None:
        self.path = path
        self.map = None

    def latest(self) -> tuple[float, float, float] | None:
        """(start, end, received) of the newest exposure, CLOCK_MONOTONIC_RAW seconds."""
        if self.map is None:
            try:
                with open(self.path, "rb") as f:
                    import mmap
                    self.map = mmap.mmap(f.fileno(), 16 + 64 * 32, prot=mmap.PROT_READ)
            except (OSError, ValueError):
                return None
        magic, _, count = struct.unpack_from("<IIQ", self.map, 0)
        if magic != EXPOSURE_MAGIC or count == 0:
            return None
        start, end, received, _ = struct.unpack_from("<4d", self.map, 16 + 32 * ((count - 1) % 64))
        return start, end, received


class PhaseLock:
    PERIOD = 0.1

    def __init__(self, host, log, trim_file: Path) -> None:
        self.host = host
        self.log = log
        self.trim_file = trim_file
        self.line = SyncLine()
        self.sync = TimeSync(host, self.line, log)
        self.exposure = ExposureFeed()
        self.next_update = 0.0
        self.next_report = 0.0
        self.adjust = 0
        self.trim = 0.0
        self.locked = False

    def _read_trim(self) -> float:
        try:
            return float(self.trim_file.read_text().split()[0])
        except (OSError, ValueError, IndexError):
            return 0.0

    def step(self) -> None:
        self.sync.step()
        now = raw_now()
        if now < self.next_update or self.sync.pending is not None:
            return
        self.next_update = now + self.PERIOD
        exposure = self.exposure.latest()
        if exposure is None or self.sync.fit is None or now - exposure[2] > 1.0:
            if self.locked:
                self.log("LED phase lock lost (no exposure times or clock fit)")
                self.locked = False
            return
        start, end, _ = exposure
        centre = (start + end) / 2
        frames = math.ceil((now - centre) * 30)
        centre += frames / 30  # the next exposure; the period is exactly 1/30 s
        beacon = self.sync.beacon_at(centre)
        self.trim = self._read_trim()
        desired = LED_CENTRE_US + self.trim - beacon
        # Choose the equivalent adjustment nearest the current one.
        delta = (desired - self.adjust + LED_PERIOD_US / 2) % LED_PERIOD_US - LED_PERIOD_US / 2
        adjust = round(self.adjust + delta)
        if adjust != self.adjust or not self.locked:
            self.host.set_timestamp_adjust(adjust)
            self.adjust = adjust
        if not self.locked:
            self.log(f"LED phase locked: adjust {adjust} µs, clock fit residual {self.sync.residual_us:.1f} µs")
            self.locked = True
        if now >= self.next_report:
            self.next_report = now + 30
            _, _, rate = self.sync.fit
            self.log(f"LED phase: adjust {self.adjust} µs, trim {self.trim:g} µs, beacon clock "
                     f"{(rate / 1e6 - 1) * 1e6:+.2f} ppm, fit residual {self.sync.residual_us:.1f} µs, "
                     f"{len(self.sync.samples)} strobes, {self.sync.lost} lost")

    def close(self) -> None:
        self.line.close()
