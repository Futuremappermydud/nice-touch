"""Pair a Touch Plus controller using Roy and a temporary radio program."""

import argparse
import json
import os
import secrets
import socket
import tempfile
import time
from pathlib import Path

from pulsar.dmm import register_reply, register_request
from pulsar.pairing import Bond, PairingError, pair
from roy.openocd import RoyLink, build_firmware, openocd_session


MAILBOX = 0x20006000


class DmmLink(RoyLink):
    """The register transport of roy/listen.c, which runs a DMM session with one controller."""

    def __init__(self, connection: socket.socket):
        super().__init__(connection)
        self.request = 0

    def await_controller(self, timeout: float) -> None:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.read(MAILBOX + 12, 1, 32)[0]:
                return
            time.sleep(0.025)
        advertisements, sent, bad_crc = self.read(MAILBOX + 532, 3, 32)
        raise TimeoutError(
            f"Roy received no DMM replies ({advertisements} matching advertisements, "
            f"{sent} polls sent, {bad_crc} invalid replies)"
        )

    def exchange(self, register: int, payload: bytes, *, read: bool, timeout: float) -> bytes:
        packet = register_request(register, 0, payload, read=read)
        values = " ".join(str(byte) for byte in packet)
        self.command(f"write_memory {MAILBOX + 16:#x} 8 {{{values}}}")
        self.request += 1
        self.command(f"mww {MAILBOX + 4:#x} {self.request}")

        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.read(MAILBOX + 8, 1, 32)[0] == self.request:
                response_address = MAILBOX + 272
                length = self.read(response_address, 1)[0]
                reply = register_reply(bytes(self.read(response_address, length + 1)))
                if reply.rejected:
                    raise PairingError(f"Controller rejected pairing register {register:#04x}")
                return reply.payload
            time.sleep(0.01)
        last_reply, last_poll, pending_replies = self.read(MAILBOX + 544, 3, 32)
        reply_header = last_reply.to_bytes(4, "little")[:3].hex(" ")
        poll_header = last_poll.to_bytes(4, "little")[:3].hex(" ")
        raise TimeoutError(
            f"Controller did not answer pairing register {register:#04x} "
            f"({pending_replies} valid replies during the request, last sent {poll_header}, "
            f"last received {reply_header})"
        )

    def read_register(self, register: int, payload: bytes, *, timeout: float) -> bytes:
        return self.exchange(register, payload, read=True, timeout=timeout)

    def write_register(self, register: int, payload: bytes, *, timeout: float) -> None:
        self.exchange(register, payload, read=False, timeout=timeout)


def save_bond(path: Path, record: dict, *, confirmed: bool) -> None:
    record["confirmed"] = confirmed
    if not confirmed:
        descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(descriptor, "w") as output:
            json.dump(record, output)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
        return

    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, delete=False) as output:
        temporary = Path(output.name)
        try:
            json.dump(record, output)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
            os.replace(temporary, path)
        finally:
            temporary.unlink(missing_ok=True)


def pair_controller(args: argparse.Namespace, link: DmmLink) -> None:
    host_id = secrets.randbelow((1 << 32) - 1) + 1
    network_key = secrets.token_bytes(16)
    record = {
        "controller_id": f"{args.controller:016x}",
        "host_id": host_id,
        "network_key": network_key.hex(),
    }

    def stage(bond: Bond) -> None:
        record["device_key"] = bond.device_key.hex()
        save_bond(args.bond, record, confirmed=False)

    pair(link, host_id, network_key, stage_bond=stage)
    save_bond(args.bond, record, confirmed=True)
    print(f"Controller accepted secure pairing. Bond saved to {args.bond}", flush=True)


def run(args: argparse.Namespace, firmware: Path) -> None:
    with openocd_session() as connection:
        link = DmmLink(connection)
        try:
            link.command(f"reset halt; load_image {{{firmware}}} 0 elf")
            link.command(f"mww {MAILBOX:#x} {args.controller & 0xffffffff:#x}")
            link.command(f"mww {MAILBOX + 528:#x} {args.controller >> 32:#x}")
            link.command("reg sp 0x20008000; reg xpsr 0x01000000; resume 0x20002000")
            print("Roy is listening for the selected controller", flush=True)
            link.await_controller(args.timeout)
            print("Roy received a DMM reply from the selected controller", flush=True)
            if not args.probe:
                pair_controller(args, link)
        finally:
            link.command("reset run")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("controller", type=lambda value: int(value, 16), help="64-bit advertisement ID in hex")
    parser.add_argument("--bond", type=Path, help="path for the new bond file")
    parser.add_argument("--probe", action="store_true", help="check the DMM link without requesting a bond")
    parser.add_argument("--timeout", default=15, type=float, help="seconds to wait for the controller")
    args = parser.parse_args()
    if not 0 < args.controller < 1 << 64 or not args.controller & 0xFFFFFFFF:
        parser.error("expected a 64-bit controller ID with a nonzero radio address")
    if args.probe == (args.bond is not None):
        parser.error("specify either --probe or --bond")
    if args.bond is not None and args.bond.exists():
        parser.error("the bond path already exists")
    if not 0 < args.timeout <= 90:
        parser.error("timeout must be greater than zero and at most 90 seconds")

    with tempfile.TemporaryDirectory(prefix="nice-touch-roy-") as temporary:
        firmware = build_firmware("listen.c", "listen.ld", Path(temporary) / "radio.elf", "-Oz")
        try:
            run(args, firmware)
        except (ConnectionError, RuntimeError, OSError, ValueError) as error:
            parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
