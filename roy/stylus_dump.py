"""Connect a bonded MX Ink stylus and dump its raw notifications as they change.

    roy/with-radio.sh python3 -m roy.stylus_dump BOND [SECONDS]

Prints id 1 (IMU), id 20 (stylus input: tip/side pressure + A/B/Meta), id 26 (controller log).
The stylus report's chunks start at payload byte 3 (same as the Touch Plus); Roy stores the latest
of every notification id, so notification(20)/notification(1) work without controller-specific state.
"""

import sys
import time
from pathlib import Path

from roy.host import roy_session, load_bond


def main() -> None:
    bond = load_bond(Path(sys.argv[1]))
    duration = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0
    with roy_session(bond, log=lambda m: print(m, flush=True)) as host:
        print("beaconing; wake the stylus (press a button / press the tip / move it)", flush=True)
        seen: dict[int, bytes] = {}
        end = time.monotonic() + duration
        while time.monotonic() < end:
            frame = host.poll()
            for nid in (1, 20, 26):
                count, data = host.notification(nid)
                if not count or data == seen.get(nid):
                    continue
                seen[nid] = data
                if nid == 20 and len(data) >= 5:
                    tip = data[1] | ((data[2] & 0x0F) << 8)
                    side = (data[2] >> 4) | (data[3] << 4)
                    b = data[4]
                    print(f"id20 n={count} tip={tip:4d} side={side:4d} "
                          f"A={int(bool(b & 0x01))} B={int(bool(b & 0x02))} Meta={int(bool(b & 0x04))} "
                          f"touch[A={int(bool(b & 0x08))} B={int(bool(b & 0x20))} side={int(bool(b & 0x10))}] "
                          f"raw={data.hex()}", flush=True)
                elif nid == 26:
                    print(f"id26 log: {data.rstrip(chr(0).encode()).decode('ascii', 'replace')}",
                          flush=True)
                else:
                    print(f"id{nid} n={count} {data.hex()}", flush=True)
            if frame is None:
                time.sleep(0.001)


if __name__ == "__main__":
    main()
