#!/usr/bin/env python3
# Run on the Frame from ~/nice-touch: PYTHONPATH=. python3 tracking/mpsl_dump.py [N]
"""Snapshot MPSL's scheduler RAM in the stock Roy image (memory reads only, Roy keeps running):
user table 0x200012d8 (32 x 32 B), per-user blocks 0x200016d8 (64 B each), scheduler state
0x20001758, with RTC0 COUNTER before and after each snapshot. Prints words that change."""
import sys, time
from roy.host import program_lock
from roy.openocd import RoyLink, openocd_session
BASE, END = 0x200012d8, 0x20001800
RTC0 = 0x4000B504
N = int(sys.argv[1]) if len(sys.argv) > 1 else 6
with program_lock(), openocd_session() as c:
    link = RoyLink(c)
    snaps = []
    for _ in range(N):
        r0, = link.read_words(RTC0, 1)
        words = link.read_words(BASE, (END - BASE) // 4)
        r1, = link.read_words(RTC0, 1)
        snaps.append((r0, r1, words))
        time.sleep(0.003)
    print("RTC0 per snapshot:", [(a, b) for a, b, _ in snaps])
    # Scheduler users: callback, context, start (RTC ticks), ?, duration (ticks), id/priority, flags.
    for u in range(32):
        e = snaps[-1][2][u * 8:(u + 1) * 8]
        if not e[0]:
            continue
        durations = sorted({s[2][u * 8 + 4] for s in snaps})
        print(f"user {u:2}: callback {e[0]:#07x} context {e[1]:#010x} start {e[2]:#08x} +0c {e[3]:#x} "
              f"duration {durations} ticks = {[round(d * 1e6 / 32768) for d in durations]} us +14 {e[5]:#010x} flags {e[6]:#x}")
    if "--raw" not in sys.argv:
        raise SystemExit
    first = snaps[0][2]
    for i, w in enumerate(first):
        vals = [s[2][i] for s in snaps]
        addr = BASE + 4 * i
        if len(set(vals)) > 1 or (w and w != 0xffffffff):
            tag = "CHG" if len(set(vals)) > 1 else "   "
            print(f"{addr:#010x} {tag} " + " ".join(f"{v:08x}" for v in vals))
