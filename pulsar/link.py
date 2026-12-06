"""Pulsar link-layer and connection-layer packets for a bonded Touch Plus.

The layouts come from the Quest 3 SyncBoss host and the Touch Plus (Elk)
controller firmware. Uplinks are encrypted with the nRF CCM peripheral, which
uses a 4-byte MIC, the S0 header masked with 0xE3 as associated data, and a
nonce made of a 39-bit packet counter, a direction bit, and an 8-byte IV.
"""

import struct
from dataclasses import dataclass

from cryptography.exceptions import InvalidTag
from cryptography.hazmat.primitives.ciphers.aead import AESCCM


NUM_CHANNELS = 37
BEACON_PERIOD_US = 2000
CONNECTION_NEGOTIATION_SLOT = 0
CL_VERSION = 2
CL_REQUEST = 1
CL_ACCEPT = 2
CL_REJECT = 3
RESPONSE_TYPE = 1


def hop_increment(host_id: int) -> int:
    """The controller derives its CSA#1 hop increment from the network address."""
    return (host_id & 0xFF) % 11 + 5


def legacy_iv(timestamp_us: int, session_nonce: int) -> int:
    """The beacon-time IV used for connection requests and nonce-less links."""
    return (timestamp_us & ((1 << 48) - 1)) | (session_nonce & 0xFFFF) << 48


def ccm_nonce(counter: int, iv: int, *, direction: int = 0) -> bytes:
    return (counter | direction << 39).to_bytes(5, "little") + iv.to_bytes(8, "little")


def decrypt(key: bytes, header: int, ciphertext: bytes, *, counter: int, iv: int) -> bytes | None:
    """Return the plaintext of an nRF CCM packet, or None if the MIC fails."""
    if len(ciphertext) < 4:
        return None
    try:
        return AESCCM(key, tag_length=4).decrypt(
            ccm_nonce(counter, iv), ciphertext, bytes((header & 0xE3,)))
    except InvalidTag:
        return None


@dataclass(frozen=True)
class ConnectionRequest:
    uuid: int
    device_type: int
    cl_version: int
    slots: int
    nonce: int
    tx_power: int
    extra: int


def connection_request(payload: bytes) -> ConnectionRequest:
    if len(payload) < 25 or payload[0] != CONNECTION_NEGOTIATION_SLOT:
        raise ValueError("Not a connection request")
    if payload[1] & 7 != CL_REQUEST:
        raise ValueError("Unexpected connection-layer packet type")
    uuid, device_type, slots, nonce, tx_power, extra = struct.unpack_from("<QIBQbb", payload, 2)
    return ConnectionRequest(uuid, device_type, payload[1] >> 3, slots, nonce, tx_power, extra)


def connection_accept(request: ConnectionRequest, slot: int, *, use_device_nonce: bool) -> bytes:
    """Build the beacon connection-layer payload that assigns an endpoint."""
    if not 1 <= slot <= 4:
        raise ValueError("Endpoint slot must be between 1 and 4")
    slots = request.slots if request.slots in (1, 2) else 1
    return bytes((RESPONSE_TYPE, 0, CL_VERSION << 3 | CL_ACCEPT)) + struct.pack(
        "<QBBB", request.uuid, slot, int(use_device_nonce and request.nonce != 0), slots)


@dataclass(frozen=True)
class Notification:
    id: int
    data: bytes


def notifications(transport: bytes) -> list[Notification]:
    """Split the controller's notification chunks after the 2-byte TL header."""
    chunks = []
    offset = 2
    while offset + 2 <= len(transport):
        first, second = transport[offset], transport[offset + 1]
        if not second & 0x80:
            break
        length = first >> 5 | (second & 7) << 3
        identifier = first & 0x1F | (second >> 3 & 1) << 5
        offset += 2
        chunks.append(Notification(identifier, transport[offset:offset + length]))
        offset += length
    return chunks
