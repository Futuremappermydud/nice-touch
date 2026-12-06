"""Decode the Roy listener's SWD dump from an owned controller test."""

import argparse
import struct
from pathlib import Path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path)
    parser.add_argument("--raw", action="store_true", help="also show the full advertisement bytes")
    args = parser.parse_args()
    data = args.dump.read_bytes()
    header_size = 12
    packet_count = 16
    packet_size = 256
    if len(data) != header_size + packet_count * packet_size:
        parser.error("invalid Roy capture size")
    magic, good, bad = struct.unpack_from("<III", data)
    if magic != 0x524F5931:
        parser.error("Roy radio listener did not initialize")
    print(f"{good} CRC-valid packets, {bad} CRC failures")
    seen = set()
    for i in range(max(0, good - packet_count), good):
        offset = header_size + i % packet_count * packet_size
        frame = data[offset:offset + 1 + data[offset]]
        if frame[:2] == b"\x20\x02":
            controller_type, controller_id = struct.unpack_from("<IQ", frame, 2)
            if controller_id not in seen:
                seen.add(controller_id)
                print(f"Controller {controller_id:016x}, type {controller_type:08x}")
        if args.raw:
            print(frame.hex(" "))


if __name__ == "__main__":
    main()
