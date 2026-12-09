"""Read Roy's controller frames over the Frame's hardware SPI bus."""

import ctypes
import fcntl
import os
import secrets
import struct
import time
from pathlib import Path

DEVICE = Path("/dev/spidev0.1")
PRIMARY = b"NTF1"    # roy/host.cpp SPI_FRAME_MAGIC
SECONDARY = b"NTF2"  # roy/host.cpp SPI_SECONDARY_MAGIC
PADDING = 256
HEADER = struct.Struct("<4sI")
REQUEST = struct.Struct("<4sII")  # magic, token, IMU samples the host already has
# Linux struct spi_ioc_transfer and SPI_IOC_MESSAGE(1) on the Frame.
TRANSFER = struct.Struct("=QQIIH6B")
SPI_IOC_MESSAGE = (1 << 30) | (TRANSFER.size << 16) | (ord("k") << 8)


class SpiFrames:
    """One endpoint's replies: its newest frame followed by its recent raw IMU samples."""

    def __init__(self, device: Path, payload_size: int, magic: bytes = PRIMARY):
        self.magic = magic
        self.reply_size = PADDING + HEADER.size + payload_size
        self.token = secrets.randbits(32)
        self.fd = os.open(device, os.O_RDWR | os.O_CLOEXEC)

    def close(self) -> None:
        os.close(self.fd)

    def _transfer(self, data: bytes, size: int) -> bytes:
        tx = ctypes.create_string_buffer(data, size)
        rx = ctypes.create_string_buffer(size)
        message = TRANSFER.pack(ctypes.addressof(tx), ctypes.addressof(rx),
                                size, 8_000_000, 0, 8, 0, 0, 0, 0, 0)
        fcntl.ioctl(self.fd, SPI_IOC_MESSAGE, message)
        return rx.raw

    def read(self, imu_have: int = 0) -> bytes:
        self.token = (self.token + 1) & 0xFFFFFFFF
        request = REQUEST.pack(self.magic, self.token, imu_have & 0xFFFFFFFF)
        # Each ioctl is a complete CS transaction. A separate reply transfer
        # gives firmware time to snapshot the latest frame after the request.
        for _ in range(3):
            self._transfer(request, len(request))
            time.sleep(0.0002)
            reply = self._transfer(b"", self.reply_size)
            if reply[PADDING:PADDING + HEADER.size] == request[:HEADER.size]:
                return reply[PADDING + HEADER.size:]
        raise TimeoutError("Roy did not answer the SPI frame request")
