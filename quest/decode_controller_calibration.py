"""Extract the JSON from a Quest Touch Plus controller calibration record."""

import argparse
import json
import struct
from pathlib import Path


def decode(blob: bytes) -> dict:
    header = struct.Struct("<II")
    if len(blob) < header.size:
        raise ValueError("Controller calibration header is truncated")
    payload_size, reserved = header.unpack_from(blob)
    if reserved != 0 or payload_size != len(blob) - header.size:
        raise ValueError("Controller calibration header does not match the payload")
    payload = blob[header.size:].rstrip(b"\x00")
    record = json.loads(payload.decode("utf-8"))
    if not isinstance(record, dict) or not isinstance(record.get("TrackedObject"), dict):
        raise ValueError("Controller calibration is missing TrackedObject")
    return record


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("record", type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(decode(args.record.read_bytes()), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
