"""Diagnostic: print the connected controller's log text (notification 26) from Roy's log ring.

Attaches to the openocd that nice-touch.service runs. With --restart it restarts the
service first, so the log starts at the controller's connection.
"""

import argparse
import socket
import subprocess
import time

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


class Tcl:
    def __init__(self, port: int):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=3)

    def cmd(self, text: str) -> str:
        self.sock.sendall(text.encode() + b"\x1a")
        out = b""
        while not out.endswith(b"\x1a"):
            out += self.sock.recv(65536)
        return out[:-1].decode()

    def words(self, address: int, count: int) -> list[int]:
        return [int(x, 16) for x in self.cmd(f"read_memory {address} 32 {count}").split()]


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--restart", action="store_true")
    parser.add_argument("--seconds", type=float, default=30)
    args = parser.parse_args()
    old = openocd_port()
    if args.restart:
        subprocess.run(["systemctl", "--user", "restart", "nice-touch.service"], check=True)
        while (port := openocd_port()) in (None, old):
            time.sleep(0.05)
        time.sleep(1.5)  # let the service load and start Roy's program
    else:
        port = old
    tcl = Tcl(port)
    seen = 0
    line = b""
    end = time.monotonic() + args.seconds
    while time.monotonic() < end:
        try:
            count = tcl.words(LOG_COUNT, 1)[0]
        except (ValueError, OSError):
            time.sleep(0.1)
            continue
        if count < seen:
            seen = 0
        if count - seen > LOG_ENTRIES:
            print(f"[lost {count - seen - LOG_ENTRIES} chunks]")
            seen = count - LOG_ENTRIES
        while seen < count:
            word = tcl.words(LOG_RING + (seen % LOG_ENTRIES) * 4, 1)[0]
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
