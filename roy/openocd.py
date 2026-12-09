"""Load and talk to programs in Roy's RAM through OpenOCD's Tcl port over SWD."""

import contextlib
import socket
import struct
import subprocess
import tempfile
import time
from collections.abc import Iterator
from pathlib import Path

ROY_DIR = Path(__file__).resolve().parent


class RoyLink:
    """A Tcl connection to OpenOCD. Commands raise RuntimeError when OpenOCD reports an error."""

    def __init__(self, connection: socket.socket):
        self.connection = connection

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

    def write_words(self, address: int, *words: int) -> None:
        values = " ".join(str(word) for word in words)
        self.command(f"write_memory {address:#x} 32 {{{values}}}")

    def read_words(self, address: int, count: int) -> list[int]:
        return self.read(address, count, 32)

    def read_bytes(self, address: int, count: int) -> bytes:
        """Read with 32-bit accesses, which cost a quarter of byte reads over SWD."""
        start = address & ~3
        words = (address + count - start + 3) // 4
        data = struct.pack(f"<{words}I", *self.read_words(start, words))
        return data[address - start:address - start + count]


def build_firmware(source: str, linker_script: str, output: Path, *flags: str) -> Path:
    """Compile a freestanding Cortex-M4 program from roy/ with clang and lld."""
    cpp = source.endswith(".cpp")
    language_flags = ["-fno-exceptions", "-fno-rtti", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables"] if cpp else []
    subprocess.run([
        "clang++" if cpp else "clang", "--target=arm-none-eabi", "-mcpu=cortex-m4", "-mthumb",
        *language_flags, *flags, "-ffreestanding",
        "-fno-builtin", "-Wall", "-Wextra", "-Werror", "-nostdlib", "-fuse-ld=lld",
        f"-Wl,-T,{ROY_DIR / linker_script}", str(ROY_DIR / source), "-o", str(output),
    ], check=True)
    return output


def _connect(process: subprocess.Popen, port: int) -> socket.socket:
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline and process.poll() is None:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=3)
        except ConnectionRefusedError:
            time.sleep(0.05)
    raise RuntimeError("OpenOCD did not start")


@contextlib.contextmanager
def openocd_session() -> Iterator[socket.socket]:
    """Start OpenOCD on Roy's SWD pins and yield a connection to its Tcl port.

    A ConnectionError or RuntimeError raised inside the block is re-raised as a
    RuntimeError that ends with OpenOCD's last log lines.
    """
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    openocd = [
        "openocd", "-c", f"gdb_port disabled; tcl_port {port}; telnet_port disabled",
        "-c", "bindto 127.0.0.1", "-f", str(ROY_DIR / "swd.cfg"), "-c", "init",
    ]
    with tempfile.TemporaryFile() as log:
        process = subprocess.Popen(openocd, stdout=log, stderr=log)
        try:
            with _connect(process, port) as connection:
                yield connection
        except (ConnectionError, RuntimeError) as error:
            log.seek(0)
            lines = log.read().decode(errors="replace").splitlines()
            raise RuntimeError(f"{error}\n" + "\n".join(lines[-8:])) from error
        finally:
            process.terminate()
            process.wait(timeout=5)
