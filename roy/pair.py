"""Probe a Touch Plus controller's DMM link. Use build/nice-touch-pair for pairing."""

import argparse
import tempfile
import time
from pathlib import Path

from roy.host import program_lock
from roy.openocd import RoyLink, build_firmware, openocd_session

MAILBOX = 0x20006000


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("controller", type=lambda value: int(value, 16), help="64-bit advertisement ID in hex")
    parser.add_argument("--probe", action="store_true", required=True, help="check the DMM link without pairing")
    parser.add_argument("--timeout", default=15, type=float, help="seconds to wait for the controller")
    args = parser.parse_args()
    if not 0 < args.controller < 1 << 64 or not args.controller & 0xFFFFFFFF:
        parser.error("expected a 64-bit controller ID with a nonzero radio address")
    if not 0 < args.timeout <= 90:
        parser.error("timeout must be greater than zero and at most 90 seconds")

    with program_lock(), tempfile.TemporaryDirectory(prefix="nice-touch-roy-") as temporary:
        firmware = build_firmware("listen.cpp", "listen.ld", Path(temporary) / "radio.elf", "-Oz")
        with openocd_session() as connection:
            link = RoyLink(connection)
            try:
                link.command(f"reset halt; load_image {{{firmware}}} 0 elf")
                link.write_words(MAILBOX, args.controller & 0xFFFFFFFF)
                link.write_words(MAILBOX + 528, args.controller >> 32)
                link.command("reg sp 0x20008000; reg xpsr 0x01000000; resume 0x20002000")
                print("Roy is listening for the selected controller", flush=True)
                deadline = time.monotonic() + args.timeout
                while time.monotonic() < deadline:
                    if link.read_words(MAILBOX + 12, 1)[0]:
                        print("Roy received a DMM reply from the selected controller", flush=True)
                        return
                    time.sleep(0.025)
                advertisements, sent, bad_crc = link.read_words(MAILBOX + 532, 3)
                raise TimeoutError(f"Roy received no DMM replies ({advertisements} matching advertisements, "
                                   f"{sent} polls sent, {bad_crc} invalid replies)")
            finally:
                link.command("reset run")


if __name__ == "__main__":
    main()
