"""Pulsar device-management register packets for an established session."""

from dataclasses import dataclass


@dataclass(frozen=True)
class RegisterReply:
    register: int
    sequence: int
    rejected: bool
    payload: bytes


def register_request(register: int, sequence: int, payload: bytes,
                     *, read: bool) -> bytes:
    """Encode the radio's length byte followed by one register request."""
    if not 0 <= register < 64:
        raise ValueError("Register must fit in six bits")
    if not 0 <= sequence < 256:
        raise ValueError("Sequence must fit in one byte")
    if len(payload) > 250:
        raise ValueError("Register payload exceeds 250 bytes")
    header = (register << 1) | int(read)
    return bytes((len(payload) + 2, header, sequence)) + payload


def register_reply(frame: bytes) -> RegisterReply:
    """Decode a register response after transport checksum and ACK handling."""
    if not 3 <= len(frame) <= 253 or frame[0] != len(frame) - 1:
        raise ValueError("Invalid device-management frame length")
    header = frame[1]
    if header & 1:
        raise ValueError("Expected a response header")
    return RegisterReply((header >> 1) & 0x3F, frame[2], bool(header & 0x80), frame[3:])
