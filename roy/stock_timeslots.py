"""Inspect or expand the stock Roy MPSL session table for a RAM-only prototype.

Stop the Pulsar host first. The optional reserve operation restarts Roy,
replays the stock boot with a larger session table, and leaves stock firmware
running. Do not run it while SteamVR is programming Roy.
"""

import argparse
import tempfile
import time
from pathlib import Path

from roy.host import program_lock
from roy.openocd import RoyLink, build_firmware, openocd_session

INIT_CALL = 0x29C74
INIT_SIGNATURE = bytes.fromhex("0c480121eef7c4fe")  # ldr r0; movs r1,#1; bl setup
OPEN_ENTRY = 0x10580
OPEN_SIGNATURE = bytes.fromhex("2de9f0410e46050004d0")
HEAP_GROW = 0x20C6C
HEAP_SIGNATURE = bytes.fromhex("10b5074c2368c2180648")
HEAP_OFFSET = 0x2000DBEC  # bytes the stock sbrk has handed out from HEAP_BASE
HEAP_BASE = 0x2001D090
HEAP_END = 0x20020000
TABLE = 0x200003B0
SLOT_SIZE = 48
SWAP_SIGNATURE = bytes.fromhex("9368d3f8b0007047")  # ldr r3,[r2,#8]; ldr r0,[r3,#0xb0]; bx lr
PROBE_ENTRY = 0x2001D200
# Zephyr rewrites every SRAM MPU region (execute-never) on context switches.
# SRAM is also mapped at 0x00800000, outside all MPU regions, where the default
# memory map allows execution. RAM programs are linked and called there.
DATA_ALIAS = 0x20000000 - 0x00800000
PROBE_CALL = PROBE_ENTRY - DATA_ALIAS
PROBE_STATE = 0x2001D900
# Claimed from the stock heap (nothing else allocates from it): programs, MPSL session
# records, private stacks, state at 0x2001D900, FPB remap table at 0x2001DB00, and from
# 0x2001DB20 to 0x2001E080 the larger private stack of roy/stock_bursts.c.
PROBE_HEAP = 0x1000
WAKE_PROBE_HEAP = 0x1400  # roy/stock_probe.cpp: code up to 0x2001E480
OUR_CLAIMS = (0xB00, PROBE_HEAP, WAKE_PROBE_HEAP)  # 0xB00: before stock_bursts.c needed its own stack
RESUME_OFFSET = 0x9C
SWAP_RETURN = 0x2051C  # arch_swap, after PendSV switches back to the thread
THREAD_PSP = 0x50  # struct k_thread callee_saved.psp
KERNEL = 0x200106F4  # Zephyr _kernel: current at +8, thread list at +0x24
DEMCR = 0xE000EDFC
MPU_CTRL = 0xE000ED94
CFSR = 0xE000ED28
FAULT_CATCH = 0x7F0


def verify_image(link: RoyLink) -> None:
    for addr, expected in (
        (INIT_CALL - 4, INIT_SIGNATURE),
        (OPEN_ENTRY, OPEN_SIGNATURE),
        (HEAP_GROW, HEAP_SIGNATURE),
        (SWAP_RETURN, SWAP_SIGNATURE),
    ):
        if link.read_bytes(addr, len(expected)) != expected:
            raise RuntimeError(f"Roy flash does not match the inspected stock build at {addr:#x}")


def table(link: RoyLink) -> tuple[int, int]:
    count, address = link.read_words(TABLE, 2)
    return count & 0xFF, address


def register(link: RoyLink, name: str) -> int:
    return int(link.command(f"get_reg {{{name}}}").split()[-1], 0)


def stopped_at_call(link: RoyLink) -> None:
    link.command("wait_halt 3000")
    pc = register(link, "pc") & ~1
    if pc != INIT_CALL:
        raise RuntimeError(f"expected timeslot setup breakpoint, got PC {pc:#x}")


def reserve(link: RoyLink, slots: int, extra: int = 0, post=None) -> None:
    link.command("reset halt")
    breakpoint = False
    completed = False
    try:
        link.command(f"bp {INIT_CALL:#x} 2 hw")
        breakpoint = True
        link.command("resume")
        stopped_at_call(link)
        if register(link, "r1") != 1:
            raise RuntimeError("expected the stock single-session configuration")

        # Reserve memory through the stock heap-break routine so the allocator
        # cannot hand the session records to another consumer later.
        size = slots * SLOT_SIZE + extra
        link.command(f"set_reg {{r0 {size} lr {INIT_CALL | 1:#x} pc {HEAP_GROW:#x}}}")
        link.command("resume")
        stopped_at_call(link)
        address = register(link, "r0")
        if not HEAP_BASE <= address <= HEAP_END - size or address & 3:
            raise RuntimeError(f"invalid stock heap allocation {address:#x}")

        if extra and address != HEAP_BASE:
            raise RuntimeError("probe requires its audited stock heap address")
        link.command(f"set_reg {{r0 {address:#x} r1 {slots}}}")
        link.command(f"rbp {INIT_CALL:#x}")
        breakpoint = False
        if post is None:
            link.command("resume")
        else:
            post()
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            if table(link) == (slots, address):
                completed = True
                return
            time.sleep(0.01)
        raise RuntimeError("stock initialization did not adopt the expanded session table")
    finally:
        if breakpoint:
            link.command(f"rbp {INIT_CALL:#x}")
        if not completed:
            link.command("reset run")


def call_in_thread(link: RoyLink, name: str, entry: int, resume_slot: int) -> None:
    """Run a register-preserving RAM stub once from a sleeping Zephyr thread.

    Roy is never halted: MPSL asserts when a halt makes it miss a radio
    deadline, and vrserver resets Roy when timesync stalls. The thread's saved
    exception frame returns to arch_swap; point that return at the stub, which
    goes back to arch_swap afterwards. The thread must sleep for longer than
    these few SWD writes take, so choose one that wakes on a long period.
    """
    thread = thread_named(link, name)
    (psp,) = link.read_words(thread + THREAD_PSP, 1)
    frame_pc = psp + 0x18
    if link.read_words(frame_pc, 1)[0] != SWAP_RETURN:
        raise RuntimeError(f"{name} is not parked in arch_swap")
    link.write_words(resume_slot, SWAP_RETURN)
    link.write_words(frame_pc, entry & ~1)
    if link.read_words(thread + THREAD_PSP, 1)[0] != psp:
        raise RuntimeError(f"{name} ran during the redirect; reset Roy")


def thread_named(link: RoyLink, name: str) -> int:
    thread, = link.read_words(KERNEL + 0x24, 1)
    for _ in range(32):
        if not 0x20000000 <= thread < 0x20020000:
            break
        if link.read_bytes(thread + 0x78, 32).split(b"\0")[0] == name.encode():
            return thread
        thread, = link.read_words(thread + 0x74, 1)
    raise RuntimeError(f"no Zephyr thread named {name}")


def claim_heap(link: RoyLink, size: int) -> int:
    """Reserve the start of the stock heap the way its sbrk does."""
    (used,) = link.read_words(HEAP_OFFSET, 1)
    if used in OUR_CLAIMS and used >= size:
        return HEAP_BASE  # our own earlier claim
    if used and used not in OUR_CLAIMS:
        raise RuntimeError(f"the stock heap is already in use ({used} bytes)")
    if HEAP_BASE + size > HEAP_END:
        raise RuntimeError("the stock heap is too small")
    link.write_words(HEAP_OFFSET, size)
    return HEAP_BASE


def attach(link: RoyLink, firmware: Path, size: int) -> None:
    """Load a RAM program into the running stock image without resetting Roy.

    vrserver resets Roy again after an unexpected restart, so a boot-time
    change does not survive. Roy keeps running: these are memory writes only.
    """
    base = claim_heap(link, size)
    if base > PROBE_ENTRY:
        raise RuntimeError("program does not fit the reserved heap")
    # Linked for the Code RAM alias; write it through the data address.
    link.command(f"load_image {{{firmware}}} {DATA_ALIAS:#x} elf")


def probe(link: RoyLink, firmware: Path, window: int, limit: int, settle: float,
          catch_faults: bool = True) -> None:
    attach(link, firmware, PROBE_HEAP)
    unset = 0x7FFFFFFF
    link.write_words(PROBE_STATE, window, 2000, limit, unset, unset, *([0] * 35))
    if catch_faults:
        (debug,) = link.read_words(DEMCR, 1)
        link.write_words(DEMCR, debug | FAULT_CATCH)
    call_in_thread(link, "wdt_thread_id", PROBE_CALL, PROBE_STATE + RESUME_OFFSET)
    unset = 0x7FFFFFFF
    time.sleep(settle)
    deadline = time.monotonic() + max(5, limit * 0.004)
    while True:
        words = link.read_words(PROBE_STATE, 28)
        _, period, _, opened, requested, first, last, error, _, longest = words[:10]
        signals, done, retries = words[10:26], words[26], words[27]
        if done or time.monotonic() >= deadline or link.read_words(CFSR + 4, 1)[0]:
            break
        time.sleep(0.05)
    signed = lambda x: x if x < 1 << 31 else x - (1 << 32)
    if opened == unset or requested == unset or not done:
        session_id, = link.read_words(PROBE_STATE + 112, 1)
        session_id &= 0xff
        count, base = table(link)
        if session_id < count:
            raw = link.read_bytes(base + session_id * SLOT_SIZE, SLOT_SIZE)
            print(f"MPSL session {session_id}: {raw.hex()}", flush=True)
        fault = link.read_words(CFSR, 2)
        target = link.command("poll")
        if "TAP:" in target:
            try:
                exc_return = register(link, "lr")
                if exc_return >> 28 == 0xf:
                    sp = register(link, "psp" if exc_return & 4 else "msp")
                    if 0x20000000 <= sp <= 0x2001FFE0:
                        stack = link.read_words(sp, 8)
                        target += f"; stacked lr={stack[5]:#x}, pc={stack[6]:#x}, psr={stack[7]:#x}"
            except (RuntimeError, ValueError):
                pass
        print(f"grant probe incomplete: open={signed(opened)}, request={signed(requested)}, "
              f"CFSR={fault[0]:#x}, HFSR={fault[1]:#x}; {target}", flush=True)
    print(f"open={signed(opened)}, request={signed(requested)}, window={window} µs, nominal period={period} µs")
    print(f"signals={signals}, re-requests={retries}, completed={bool(done)}")
    elapsed = ((last - first) & 0xFFFFFFFF) / 64
    print(f"grants={signals[0]}, longest consecutive run={longest}, "
          f"max consecutive interval error={error / 64:.2f} µs, elapsed={elapsed:.2f} µs", flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reserve", type=int, choices=(2, 3), help="restart Roy with this many MPSL sessions")
    parser.add_argument("--probe-us", type=int, help="measure grants for a window of this many µs")
    parser.add_argument("--grants", type=int, default=500)
    parser.add_argument("--settle", type=float, default=10, help="seconds to allow stock controllers to reconnect")
    args = parser.parse_args()
    if args.probe_us is not None and (args.reserve or not 100 <= args.probe_us <= 1200
            or not 1 <= args.grants <= 5000 or not 0 <= args.settle <= 60):
        parser.error("expected 100–1200 µs, 1–5000 grants, 0–60 s settle, and no --reserve")
    try:
        with program_lock(), openocd_session() as connection:
            link = RoyLink(connection)
            verify_image(link)
            if args.probe_us is not None:
                with tempfile.TemporaryDirectory(prefix="roy-grant-") as temp:
                    firmware = build_firmware("stock_grant.c", "stock_grant.ld", Path(temp) / "grant.elf", "-Os")
                    try:
                        probe(link, firmware, args.probe_us, args.grants, args.settle)
                    finally:
                        (debug,) = link.read_words(DEMCR, 1)
                        link.write_words(DEMCR, debug & ~FAULT_CATCH)
                        link.command("reset run")
                return
            if args.reserve:
                reserve(link, args.reserve)
            slots, address = table(link)
            print(f"Roy MPSL session table: {slots} records at {address:#010x}", flush=True)
    except (RuntimeError, OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
