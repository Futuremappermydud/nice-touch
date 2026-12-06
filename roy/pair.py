"""Pair a Touch Plus controller using Roy and a temporary radio program."""

import argparse
import json
import os
import secrets
import socket
import subprocess
import tempfile
import time
from pathlib import Path

from pulsar_dmm import register_reply, register_request
from touch_plus_pairing import Bond, PairingError, pair


MAILBOX = 0x20006000
ROY_DIR = Path(__file__).resolve().parent


class RoyLink:
    def __init__(self, connection: socket.socket):
        self.connection = connection
        self.request = 0

    def command(self, command: str) -> str:
        self.connection.sendall(f"if {{[catch {{{command}}} result]}} {{error $result}}; list ok $result\x1a".encode())
        response = bytearray()
        while not response.endswith(b"\x1a"):
            chunk = self.connection.recv(4096)
            if not chunk:
                raise ConnectionError("OpenOCD closed the connection")
            response.extend(chunk)
        status, _, result = response[:-1].decode().partition(" ")
        if status != "ok":
            raise RuntimeError(f"OpenOCD command failed: {response[:-1].decode()}")
        return result.removeprefix("{").removesuffix("}")

    def read(self, address: int, count: int, width: int = 8) -> list[int]:
        data = self.command(f"read_memory {address:#x} {width} {count}")
        return [int(word, 0) for word in data.split()]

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


def open_connection(process: subprocess.Popen, port: int) -> socket.socket:
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and process.poll() is None:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=3)
        except ConnectionRefusedError:
            time.sleep(0.05)
    raise RuntimeError("OpenOCD did not start")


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


def pair_controller(args: argparse.Namespace, link: RoyLink) -> None:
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
    with socket.socket() as port_reservation:
        port_reservation.bind(("127.0.0.1", 0))
        port = port_reservation.getsockname()[1]

    openocd = [
        "openocd", "-c", f"gdb_port disabled; tcl_port {port}; telnet_port disabled",
        "-c", "bindto 127.0.0.1", "-f", str(ROY_DIR / "swd.cfg"), "-c", "init",
    ]
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen(openocd, stdout=log, stderr=log)
        try:
            with open_connection(process, port) as connection:
                link = RoyLink(connection)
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
        except (ConnectionError, RuntimeError) as error:
            log.seek(0)
            lines = log.read().decode(errors="replace").splitlines()
            raise RuntimeError(f"{error}\n" + "\n".join(lines[-8:])) from error
        finally:
            process.terminate()
            process.wait(timeout=5)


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
        firmware = Path(temporary) / "radio.elf"
        subprocess.run([
            "clang", "--target=arm-none-eabi", "-mcpu=cortex-m4", "-mthumb", "-Oz", "-ffreestanding",
            "-fno-builtin", "-Wall", "-Wextra", "-Werror", "-nostdlib", "-fuse-ld=lld",
            f"-Wl,-T,{ROY_DIR / 'listen.ld'}", str(ROY_DIR / "listen.c"), "-o", str(firmware),
        ], check=True)
        try:
            run(args, firmware)
        except (ConnectionError, RuntimeError, OSError, ValueError) as error:
            parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
