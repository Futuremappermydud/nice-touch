"""Diagnostic: print the connected controller's log text (notification 26) from Roy's log ring.

Attaches to the openocd that nice-touch.service runs. With --restart it restarts the
service first, so the log starts at the controller's connection.

    python3 -m roy.controller_log [--restart] [--seconds 30]
"""

import argparse
import socket
import subprocess
import time

from roy.openocd import RoyLink

MAILBOX = 0x20010000
LOG_COUNT = MAILBOX + 0x3A80
LOG_RING = LOG_COUNT + 4
LOG_ENTRIES = 512


def openocd_port() -> int | None:
    out = subprocess.run(["ss", "-ltnp"], capture_output=True, text=True).stdout
    for line in out.splitlines():
        if "openocd" in line:
            return int(line.split()[3].rsplit(":", 1)[1])
    return None


def attach(port: int) -> RoyLink:
    """Connect to the Tcl port of an OpenOCD that is already running."""
    return RoyLink(socket.create_connection(("127.0.0.1", port), timeout=3))


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--restart", action="store_true", help="restart nice-touch.service first")
    parser.add_argument("--seconds", type=float, default=30, help="how long to print the log")
    args = parser.parse_args()
    old = openocd_port()
    if args.restart:
        subprocess.run(["systemctl", "--user", "restart", "nice-touch.service"], check=True)
        while (port := openocd_port()) in (None, old):
            time.sleep(0.05)
        time.sleep(1.5)  # let the service load and start Roy's program
    else:
        port = old
    if port is None:
        raise SystemExit("nice-touch.service's openocd is not running")
    link = attach(port)
    seen = 0
    line = b""
    end = time.monotonic() + args.seconds
    while time.monotonic() < end:
        try:
            count = link.read_words(LOG_COUNT, 1)[0]
        except (RuntimeError, ValueError, OSError):
            time.sleep(0.1)
            continue
        if count < seen:
            seen = 0
        if count - seen > LOG_ENTRIES:
            print(f"[lost {count - seen - LOG_ENTRIES} chunks]")
            seen = count - LOG_ENTRIES
        while seen < count:
            word = link.read_words(LOG_RING + (seen % LOG_ENTRIES) * 4, 1)[0]
            chunk = word.to_bytes(4, "little")
            line += chunk[1:].rstrip(b"\0")
            while b"\n" in line:
                text, line = line.split(b"\n", 1)
                print(text.decode(errors="replace"), flush=True)
            seen += 1
        time.sleep(0.05)
    if line:
        print(line.decode(errors="replace"))


if __name__ == "__main__":
    main()
