"""Diagnostic: read and write the connected controller's Pulsar registers over Roy's downlink.

Attaches to the openocd that nice-touch.service runs (like controller_log.py).

The host-to-controller path (SyncBoss pulsar_tl_host.c, Elk 0x2369c):
  beacon connection-layer payload = [destination slot mask][uplink ack mask][TL frame]
  TL frame = [register][flags][data], flags bits 0-3 = sequence, bit 4 = read.
Writes go to Elk 0x28178, reads to 0x2629c; the controller drops a frame whose
register, sequence and direction match the previous one, so repeating a frame
over several beacons is safe. Replies come back as uplink TL frames with the
register in header byte 0 (Roy captures them into its tl ring).

  controller_register.py tl                 # show uplink TL frames (to learn endpoints)
  controller_register.py read 0x28          # read the IR LED config
  controller_register.py write 0x28 <hex>   # raw write
  controller_register.py led 33333 19 -9    # write the IR LED config, then read it back
  controller_register.py init               # the writes libsyncboss sends after enumeration

libsyncboss's connect-time sequence (pulsar_input_cache.c, 0x5d3f8..0x5e24c):
  write 0x20 [0] (select primary MCU), read 0x24, 0x25 (app versions), write 0x20 [1] and
  [0] around secondary-MCU version reads, read 0x32, 0x31 (imu_config), 0x03 (imu_info),
  0x02 (assembly_sn), 0x01 (pcb_sn), 0x2f (device_desc), 0x0a (battery_info), 0x54 (assert),
  0xb6 (dual imu config), then write 0x09 [0] ("data ready signal": Elk sets the wireless
  thread's ready flag 0x20), write 0xa1 [0] (Elk posts flag 0x40 to the haptics thread), and
  later write 0x28 {period, ontime, delay} from pulsar_manager's LED job (0x5c0b0).
"""

import argparse
import struct
import time
from pathlib import Path

from controller_log import Tcl, openocd_port

MAILBOX = 0x20010000
DL_MASK = MAILBOX + 0x4284
DL_REMAINING = MAILBOX + 0x4288
DL_LENGTH = MAILBOX + 0x428C
DL_HEADER = MAILBOX + 0x4290
DL_DATA = MAILBOX + 0x4294
TL_IGNORE = MAILBOX + 0x42B4
TL_COUNT = MAILBOX + 0x42D4
TL_RING = MAILBOX + 0x42D8
TL_ENTRIES = 32
TL_ENTRY = 44
CONNECTED_SLOT = 1
REPEAT_BEACONS = 16
SEQ_FILE = Path("/tmp/nice-touch-downlink-seq")


def write_bytes(tcl: Tcl, address: int, data: bytes) -> None:
    data = data + bytes(-len(data) % 4)
    words = struct.unpack(f"<{len(data) // 4}I", data)
    tcl.cmd(f"write_memory {address:#x} 32 {{{' '.join(map(str, words))}}}")


def read_bytes(tcl: Tcl, address: int, count: int) -> bytes:
    words = tcl.words(address, (count + 3) // 4)
    return struct.pack(f"<{len(words)}I", *words)[:count]


def next_seq() -> int:
    try:
        seq = (int(SEQ_FILE.read_text()) + 1) & 0xF
    except (OSError, ValueError):
        seq = 0
    SEQ_FILE.write_text(str(seq))
    return seq


def tl_frames(tcl: Tcl, seen: int) -> tuple[int, list[tuple[int, bytes]]]:
    count = tcl.words(TL_COUNT, 1)[0]
    if count < seen:
        seen = 0
    seen = max(seen, count - TL_ENTRIES)
    out = []
    for index in range(seen, count):
        raw = read_bytes(tcl, TL_RING + (index % TL_ENTRIES) * TL_ENTRY, TL_ENTRY)
        beacon, length = struct.unpack_from("<IB", raw)
        out.append((beacon, raw[5:5 + min(length, TL_ENTRY - 5)]))
    return count, out


def describe(frame: bytes) -> str:
    if len(frame) < 2:
        return frame.hex()
    flags = frame[1]
    return (f"reg {frame[0]:#04x} seq {flags & 0xF:2d} b4 {flags >> 4 & 1} b5 {flags >> 5 & 1} "
            f"b6 {flags >> 6 & 1} b7 {flags >> 7 & 1} | {frame[2:].hex(' ')}")


def send(tcl: Tcl, register: int, data: bytes, read: bool) -> int:
    if len(data) > 32:
        raise SystemExit("at most 32 data bytes")
    seq = next_seq()
    tcl.cmd(f"write_memory {DL_REMAINING:#x} 32 {{0}}")
    tcl.cmd(f"write_memory {DL_MASK:#x} 32 {{{1 << CONNECTED_SLOT} 0 {len(data)}}}")
    write_bytes(tcl, DL_HEADER, bytes([register, seq | (0x10 if read else 0), 0, 0]))
    if data:
        write_bytes(tcl, DL_DATA, data)
    tcl.cmd(f"write_memory {DL_REMAINING:#x} 32 {{{REPEAT_BEACONS}}}")
    return seq


def watch(tcl: Tcl, seconds: float, register: int | None, seen: int) -> list[bytes]:
    hits = []
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        seen, frames = tl_frames(tcl, seen)
        for beacon, frame in frames:
            if register is None or (frame and frame[0] == register):
                print(f"beacon {beacon}: {describe(frame)}", flush=True)
                hits.append(frame)
        time.sleep(0.05)
    return hits


def main() -> None:
    parser = argparse.ArgumentParser()
    sub = parser.add_subparsers(dest="command", required=True)
    tl = sub.add_parser("tl")
    tl.add_argument("--seconds", type=float, default=3)
    tl.add_argument("--ignore", type=lambda v: int(v, 0), nargs="*", default=None,
                    help="TL header-0 values Roy should stop capturing (empty clears)")
    rd = sub.add_parser("read")
    rd.add_argument("register", type=lambda v: int(v, 0))
    wr = sub.add_parser("write")
    wr.add_argument("register", type=lambda v: int(v, 0))
    wr.add_argument("data", type=bytes.fromhex)
    init = sub.add_parser("init")
    init.add_argument("--period", type=int, default=33333)
    init.add_argument("--ontime", type=int, default=19)
    init.add_argument("--d", type=int, default=-9)
    led = sub.add_parser("led")
    led.add_argument("period", type=int)
    led.add_argument("ontime", type=int)
    led.add_argument("d", type=int)
    for p in (rd, wr, led, init):
        p.add_argument("--seconds", type=float, default=2)
    args = parser.parse_args()

    port = openocd_port()
    if port is None:
        raise SystemExit("nice-touch.service's openocd is not running")
    tcl = Tcl(port)

    if args.command == "tl":
        if args.ignore is not None:
            bitmap = bytearray(32)
            for value in args.ignore:
                bitmap[value >> 3] |= 1 << (value & 7)
            write_bytes(tcl, TL_IGNORE, bytes(bitmap))
        watch(tcl, args.seconds, None, tcl.words(TL_COUNT, 1)[0])
        return

    seen = tcl.words(TL_COUNT, 1)[0]
    if args.command == "read":
        seq = send(tcl, args.register, b"", read=True)
        print(f"read reg {args.register:#04x} seq {seq}")
        watch(tcl, args.seconds, args.register, seen)
    elif args.command == "write":
        seq = send(tcl, args.register, args.data, read=False)
        print(f"write reg {args.register:#04x} seq {seq}: {args.data.hex(' ')}")
        watch(tcl, args.seconds, args.register, seen)
    elif args.command == "init":
        for register, data in ((0x09, b"\0"), (0xA1, b"\0"),
                               (0x28, struct.pack("<IIi", args.period, args.ontime, args.d))):
            seq = send(tcl, register, data, read=False)
            print(f"write reg {register:#04x} seq {seq}: {data.hex(' ')}")
            time.sleep(0.15)  # REPEAT_BEACONS * 2 ms, with margin
        seq = send(tcl, 0x28, b"", read=True)
        print(f"read reg 0x28 seq {seq}")
        for frame in watch(tcl, args.seconds, 0x28, seen):
            if len(frame) >= 14:
                print("  IR LED config: period %d ontime %d d %d" % struct.unpack_from("<IIi", frame, 2))
    else:
        data = struct.pack("<IIi", args.period, args.ontime, args.d)
        seq = send(tcl, 0x28, data, read=False)
        print(f"write reg 0x28 seq {seq}: period {args.period} ontime {args.ontime} d {args.d}")
        watch(tcl, args.seconds / 2, 0x28, seen)
        seen = tcl.words(TL_COUNT, 1)[0]
        seq = send(tcl, 0x28, b"", read=True)
        print(f"read reg 0x28 seq {seq}")
        for frame in watch(tcl, args.seconds, 0x28, seen):
            if len(frame) >= 14:
                print("  IR LED config: period %d ontime %d d %d" % struct.unpack_from("<IIi", frame, 2))


if __name__ == "__main__":
    main()
