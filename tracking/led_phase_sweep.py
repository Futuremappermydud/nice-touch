"""Diagnostic: sweep the LED phase trim and watch whether XRService tracks the Touch Plus.

Needs nice-touch.service running with the phase lock (phase_lock.py), the nice_touch
driver feeding XRService, the headset worn and the controller in view. For each trim
it reports how many XRService poses were fresh and the controller-tracking log lines.

    python3 tracking/led_phase_sweep.py --start -400 --stop 400 --step 15
"""

import argparse
import glob
import os
import re
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from vr_block_queue import BlockQueues, READ_LATEST  # noqa: E402

TRIM_FILE = Path("/dev/shm/nice-touch-right-phase")
INTERESTING = re.compile(r"ContrBlobStats|ContrTotalBlobStats|ContrLedsStats|ootstrap|LED Mahalanobis|"
                         r"Hard Resetting|UNINITIALIZED|neighbor|streaming paused|Disable processing")


def xrservice_log() -> str:
    return max(glob.glob(os.path.expanduser("~/.local/share/Steam/logs/XRService-*.log")), key=os.path.getmtime)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--start", type=float, default=-400)
    parser.add_argument("--stop", type=float, default=400)
    parser.add_argument("--step", type=float, default=15)
    parser.add_argument("--dwell", type=float, default=1.5)
    parser.add_argument("--device", type=int, default=1)
    parser.add_argument("--settle", type=float, default=4.0,
                        help="seconds to wait at the first trim (Roy slews 5 ms/s)")
    args = parser.parse_args()

    queues = BlockQueues()
    pose = queues.connect(f"/xrservice/controller_{args.device}/pose")
    log_path = xrservice_log()
    log = open(log_path, errors="replace")
    log.seek(0, os.SEEK_END)
    original = TRIM_FILE.read_text() if TRIM_FILE.exists() else "0\n"
    try:
        trim = args.start
        while trim <= args.stop:
            TRIM_FILE.write_text(f"{trim:g}\n")
            # The lock applies the trim within 0.1 s; Roy slews 10 µs per 2 ms beacon.
            time.sleep(args.settle if trim == args.start else 0.3)
            log.read()  # discard lines from before the trim took effect
            fresh = reads = 0
            last = None
            end = time.monotonic() + args.dwell
            while time.monotonic() < end:
                block = queues.read(pose, 144, READ_LATEST)
                reads += 1
                if block:
                    t = struct.unpack_from("<d", block, 8)[0]
                    now = time.clock_gettime(time.CLOCK_MONOTONIC_RAW)
                    if t > 0 and now - t < 0.1:
                        fresh += 1
                        last = struct.unpack_from("<3d", block, 48)
                time.sleep(0.02)
            counts: dict[str, int] = {}
            for line in log.read().splitlines():
                m = INTERESTING.search(line)
                if m:
                    counts[m.group(0)] = counts.get(m.group(0), 0) + 1
            where = "" if last is None else " p=%.3f %.3f %.3f" % last
            print(f"trim {trim:+7.1f}: fresh poses {fresh:3d}/{reads}{where} {counts}", flush=True)
            trim += args.step
    finally:
        TRIM_FILE.write_text(original)
        queues.close()


if __name__ == "__main__":
    main()
