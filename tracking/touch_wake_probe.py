"""Find the sparsest beacon pattern a seeking Touch Plus still answers.

Runs roy/host.cpp in probe mode: every PERIOD beacon intervals (2 ms each), BURST consecutive
beacons, the first on a seek channel (0, 17, 36 in turn), then a receive interval. Connection
requests are logged, never accepted, so the controllers keep seeking. For each pattern, prints
how long each bonded Touch Plus took to send its first request and how often it asked after.

    python3 -m tracking.touch_wake_probe --pattern 12:1 --pattern 12:2 --seconds 20

Stop nice-touch.service first: it holds Roy.
"""

from __future__ import annotations

import argparse
import time
from pathlib import Path

from roy.host import PROBE, load_bond, roy_session


def controller_id(bond: dict) -> int:
    value = bond["controller_id"]
    return int(value, 16) if isinstance(value, str) else int(value)

STATE = Path.home() / ".local/state/nice-touch"


def wait_for_wake(right: dict, left: dict | None, limit: float) -> None:
    """Normal host, not accepting, until every bonded Touch Plus has asked to connect."""
    wanted = {controller_id(right)} | ({controller_id(left)} if left else set())
    print(f"waiting up to {limit:g} s for the Touch Plus to wake", flush=True)
    with roy_session(right, second_bond=left, log=lambda m: None) as host:
        host.accepting = False
        start = time.monotonic()
        while time.monotonic() - start < limit and not wanted <= {u for *_, u in host.requests}:
            host.poll()
            time.sleep(0.004)
    seen = {u for *_, u in host.requests}
    print(f"  awake: {len(seen & wanted)} of {len(wanted)} after {time.monotonic() - start:.1f} s", flush=True)


def run(right: dict, left: dict | None, period: int, burst: int, seconds: float) -> None:
    names = {controller_id(right): "right"}
    if left:
        names[controller_id(left)] = "left"
    print(f"pattern {period}:{burst}: " + (f"a {burst}-beacon burst every {period * 2} ms" if period
                                            else "normal host, a beacon every 2 ms"), flush=True)
    with roy_session(right, second_bond=left, probe=(period, burst), log=lambda m: None) as host:
        host.accepting = False
        start = time.monotonic()
        while time.monotonic() - start < seconds:
            host.poll()
            time.sleep(0.004)
        bursts = host.link.read_words(PROBE + 8, 1)[0]
    first: dict[int, float] = {}
    counts: dict[int, int] = {}
    offsets: dict[int, set[int]] = {}
    for at, beacon, offset, uuid in host.requests:
        first.setdefault(uuid, at - start)
        counts[uuid] = counts.get(uuid, 0) + 1
        offsets.setdefault(uuid, set()).add(beacon % period if period else 0)
    for uuid, name in names.items():
        times = sorted({round(at - start, 1) for at, _, _, u in host.requests if u == uuid})
        windows = [t for i, t in enumerate(times) if i == 0 or t - times[i - 1] > 0.3]
        print(f"  {name}: answered at {windows}", flush=True)
        where = sorted({(b % period if period else 0, o) for _, b, o, u in host.requests if u == uuid})
        print(f"  {name}: (interval in burst, µs after its beacon slot): {where}", flush=True)
        if uuid in first:
            print(f"  {name}: first request after {first[uuid]:.2f} s, {counts[uuid]} requests, "
                  f"burst phases {sorted(offsets[uuid])}", flush=True)
        else:
            print(f"  {name}: no request in {seconds:g} s", flush=True)
    print(f"  {bursts} bursts sent", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--pattern", action="append", default=[],
                        help="PERIOD:BURST in beacon intervals (repeatable)")
    parser.add_argument("--seconds", type=float, default=20)
    parser.add_argument("--pause", type=float, default=3, help="seconds between patterns")
    parser.add_argument("--wait-wake", type=float, default=0,
                        help="first wait up to this long for the Touch Plus to wake")
    args = parser.parse_args()
    right = load_bond(STATE / "right-touch-plus.bond.json")
    left_path = STATE / "left-touch-plus.bond.json"
    left = load_bond(left_path) if left_path.exists() else None
    if args.wait_wake:
        wait_for_wake(right, left, args.wait_wake)
    for index, pattern in enumerate(args.pattern or ["12:1"]):
        period, burst = (int(x) for x in pattern.split(":"))
        if index:
            time.sleep(args.pause)
        run(right, left, period, burst, args.seconds)


if __name__ == "__main__":
    main()
