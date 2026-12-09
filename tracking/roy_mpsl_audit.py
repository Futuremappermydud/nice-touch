"""Read the MPSL timeslot entry points and capacity from Valve's Roy image.

This inspects flash images offline. It does not connect to Roy or modify the
image. The address profiles are for the checked stock and beta images.
"""

import argparse
import hashlib
import struct
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class Profile:
    name: str
    session_open: int
    request: int
    setup: int
    boot_call: int


PROFILES = {
    "e55c85a40e2f4df6a61c7f99ed14108f47e343e3faf8550340d6d0f861c57977":
        Profile("stock", 0x10580, 0x18948, 0x18A00, 0x29C74),
    "66b9b75540d829e690083bb6ad978487b48f3c36efc1cd9039a91820f0e6d061":
        Profile("beta", 0x10580, 0x18970, 0x18A28, 0x2A2BC),
}


def read_flash(raw: bytes) -> dict[int, int]:
    memory = {}
    base = 0
    for line in raw.splitlines():
        if not line:
            continue
        if not line.startswith(b":"):
            raise ValueError("invalid Intel HEX record")
        row = bytes.fromhex(line[1:].decode("ascii"))
        if len(row) < 5 or len(row) != row[0] + 5 or sum(row) % 256:
            raise ValueError("invalid Intel HEX length or checksum")
        addr = int.from_bytes(row[1:3], "big")
        kind = row[3]
        payload = row[4:-1]
        if kind == 0:
            memory.update((base + addr + i, byte) for i, byte in enumerate(payload))
        elif kind == 1:
            break
        elif kind in (2, 4):
            base = int.from_bytes(payload, "big") << (4 if kind == 2 else 16)
    return memory


def thumb_bl_target(address: int, code: bytes) -> int:
    first, second = struct.unpack("<HH", code)
    if first & 0xF800 != 0xF000 or second & 0xD000 != 0xD000:
        raise ValueError("expected a Thumb BL instruction")
    sign = (first >> 10) & 1
    i1 = 1 ^ sign ^ ((second >> 13) & 1)
    i2 = 1 ^ sign ^ ((second >> 11) & 1)
    offset = (sign << 24) | (i1 << 23) | (i2 << 22) | ((first & 0x3FF) << 12) | ((second & 0x7FF) << 1)
    if sign:
        offset -= 1 << 25
    return address + 4 + offset


def audit(path: Path) -> None:
    raw = path.read_bytes()
    digest = hashlib.sha256(raw).hexdigest()
    profile = PROFILES.get(digest)
    if profile is None:
        raise ValueError(f"unrecognized Roy image SHA-256 {digest}")
    memory = read_flash(raw)

    def read(address: int, count: int) -> bytes:
        return bytes(memory[address + i] for i in range(count))

    call = profile.boot_call
    # r0 loads the session table; r1 holds its number of 48-byte records.
    table_load, count_load = struct.unpack("<HH", read(call - 4, 4))
    if table_load & 0xFF00 != 0x4800 or count_load & 0xFF00 != 0x2100:
        raise ValueError("unexpected register setup at the timeslot initialization call")
    literal = (call & ~3) + (table_load & 0xFF) * 4
    table, = struct.unpack("<I", read(literal, 4))
    if thumb_bl_target(call, read(call, 4)) != profile.setup:
        raise ValueError("timeslot initialization call does not match the profile")
    for address in (profile.session_open, profile.request, profile.setup):
        if read(address, 4) != bytes.fromhex("2de9f041"):
            raise ValueError(f"unexpected timeslot function entry at {address:#x}")
    print(f"{profile.name} ({digest})")
    print(f"  boot call: {call:#07x} -> {profile.setup:#07x}, session records: {count_load & 0xff}, table: {table:#010x}")
    print(f"  session open: {profile.session_open:#07x}")
    print(f"  request: {profile.request:#07x}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", nargs="+", type=Path, help="Valve Roy Intel HEX image")
    args = parser.parse_args()
    for image in args.image:
        try:
            audit(image)
        except (KeyError, OSError, ValueError) as error:
            parser.exit(1, f"{image}: {error}\n")


if __name__ == "__main__":
    main()
