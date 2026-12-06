"""Touch Plus secure pairing over a connected Pulsar DMM register transport."""

import secrets
import struct
from collections.abc import Callable
from dataclasses import dataclass, field
from typing import Protocol

from cryptography.hazmat.primitives.asymmetric.x25519 import (
    X25519PrivateKey,
    X25519PublicKey,
)
from cryptography.hazmat.primitives.ciphers.aead import AESCCM


PUBLIC_KEY_REGISTER = 0x12
PAIRING_WITH_DEVICE_KEY_REGISTER = 0x1D
REGISTER_TIMEOUT = 2.0


class PairingError(RuntimeError):
    """The controller did not complete the secure pairing exchange."""


class DeviceManagementLink(Protocol):
    """A DMM session bound to the controller selected for pairing."""

    def read_register(self, register: int, payload: bytes, *, timeout: float) -> bytes:
        """Return a correlated reply payload or raise on rejection or timeout."""
        ...

    def write_register(self, register: int, payload: bytes, *, timeout: float) -> None:
        """Wait for the controller to accept the write, or raise on failure."""
        ...


@dataclass(frozen=True)
class Bond:
    host_id: int
    device_key: bytes = field(repr=False)


def pair(link: DeviceManagementLink, host_id: int, network_key: bytes,
         *, stage_bond: Callable[[Bond], None] | None = None) -> Bond:
    """Exchange fresh keys and return the bond after controller acceptance."""
    if not 0 < host_id < 1 << 32:
        raise ValueError("Host ID must be a nonzero 32-bit value")
    if len(network_key) != 16:
        raise ValueError("Network key must be 16 bytes")

    private_key = X25519PrivateKey.generate()
    controller_key = link.read_register(
        PUBLIC_KEY_REGISTER, private_key.public_key().public_bytes_raw(),
        timeout=REGISTER_TIMEOUT,
    )
    if len(controller_key) != 32:
        raise PairingError("Controller returned an invalid public key length")
    try:
        shared_secret = private_key.exchange(X25519PublicKey.from_public_bytes(controller_key))
    except ValueError as error:
        raise PairingError("Controller returned an invalid public key") from error

    device_key = shared_secret[:16]
    iv = secrets.token_bytes(8)
    # SyncBoss sets both the CCM packet counter and direction to zero for this write.
    nonce = bytes(5) + iv
    pairing_info = struct.pack("<I16s", host_id, network_key)
    encrypted_info = AESCCM(device_key, tag_length=4).encrypt(nonce, pairing_info, b"\x00")
    bond = Bond(host_id, device_key)
    if stage_bond is not None:
        stage_bond(bond)
    link.write_register(
        PAIRING_WITH_DEVICE_KEY_REGISTER, iv + encrypted_info,
        timeout=REGISTER_TIMEOUT,
    )
    return bond
