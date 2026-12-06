"""Parse spitap logs into Roy SPI messages: [type][len][chan][payload...].

    python3 tracking/spitap/parse.py <log> [summary|dump]
"""

import argparse
import collections
from collections.abc import Iterator
from pathlib import Path


def messages(buffer: bytes) -> Iterator[tuple[int, int, bytes]]:
    """Yield (type, channel, payload) for each message in one SPI transfer. Type 0 is padding."""
    i = 0
    while i + 3 <= len(buffer):
        kind, length, channel = buffer[i], buffer[i + 1], buffer[i + 2]
        if kind == 0:
            i += 1
            continue
        yield kind, channel, buffer[i + 3:i + 3 + length]
        i += 3 + length


def records(path: Path) -> Iterator[tuple[float, bytes, bytes]]:
    """Yield (time, tx, rx) for each `spi` line of a spitap log."""
    with path.open(errors="replace") as log:
        for line in log:
            fields = line.split()
            if len(fields) < 4 or fields[2] != "spi" or "|" not in fields:
                continue
            tx = rx = b""
            for field in fields:
                if field.startswith("tx="):
                    tx = bytes.fromhex(field[3:])
                elif field.startswith("rx="):
                    rx = bytes.fromhex(field[3:])
            yield float(fields[0]), tx, rx


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("log", type=Path)
    parser.add_argument("mode", nargs="?", choices=("summary", "dump"), default="summary",
                        help="summary: one line per message kind; dump: every message")
    args = parser.parse_args()

    counts: collections.Counter[tuple[str, int, int, int]] = collections.Counter()
    first: dict[tuple[str, int, int, int], bytes] = {}
    last: dict[tuple[str, int, int, int], bytes] = {}
    for t, tx, rx in records(args.log):
        for direction, buffer in (("H>R", tx), ("R>H", rx)):
            for kind, channel, payload in messages(buffer):
                key = (direction, kind, channel, len(payload))
                counts[key] += 1
                first.setdefault(key, payload)
                last[key] = payload
                if args.mode == "dump":
                    print(f"{t:.6f} {direction} {kind:02x} ch={channel:02x} {payload.hex()}")
    if args.mode == "summary":
        for key in sorted(counts):
            direction, kind, channel, length = key
            print(direction, f"type={kind:02x} ch={channel:02x} len={length:3d} n={counts[key]:5d}",
                  first[key].hex()[:80], "|", last[key].hex()[:80])


if __name__ == "__main__":
    main()
