"""Decode Touch Plus input notifications into a controller state.

The controller firmware (Elk 0x1784c-0x17ac4) repacks each input-MCU frame into
notification chunks. The field meanings come from the Quest's own decoder in
/odm/lib64/libsyncboss.so (notification switch at 0x58334, state assembly at
0x5886c, debug printer at 0x69018) and were checked on hardware.
"""

import struct
from dataclasses import dataclass, field


BATTERY = 0
IMU = 1
THUMBSTICK = 2
TRIGGER_GRIP = 3
BUTTONS = 4
TOUCH = 9

STATE_IDS = (BATTERY, THUMBSTICK, TRIGGER_GRIP, BUTTONS, TOUCH)

BUTTON_BITS = {"a": 0, "b": 1, "stick": 2, "system": 3}
# SyncBoss copies these ID 9 bits into touch{ax, by, trig, trig2, ts, tr} and
# prox{...}. "a"/"b" are A/B on the right controller and X/Y on the left.
TOUCH_BITS = {"a": 0, "b": 1, "stick": 2, "thumbrest": 3, "trigger": 4, "trigger2": 10}
PROXIMITY_BITS = {"a": 5, "b": 6, "stick": 7, "trigger": 8, "thumbrest": 9, "trigger2": 11}


def _bits(value: int, names: dict[str, int]) -> frozenset[str]:
    return frozenset(name for name, bit in names.items() if value >> bit & 1)


@dataclass(frozen=True)
class ControllerState:
    buttons: frozenset[str] = frozenset()
    touches: frozenset[str] = frozenset()
    proximity: frozenset[str] = frozenset()
    trigger: float = 0.0
    grip: float = 0.0
    stick_x: float = 0.0
    stick_y: float = 0.0
    battery: int | None = None
    raw: dict[int, bytes] = field(default_factory=dict, compare=False)

    def update(self, identifier: int, data: bytes) -> "ControllerState":
        changes = {}
        if identifier == BUTTONS and data:
            changes["buttons"] = _bits(data[0], BUTTON_BITS)
        elif identifier == TOUCH and len(data) >= 2:
            value = int.from_bytes(data[:2], "little")
            changes["touches"] = _bits(value, TOUCH_BITS)
            changes["proximity"] = _bits(value, PROXIMITY_BITS)
        elif identifier == TRIGGER_GRIP and len(data) >= 3:
            # SyncBoss reports raw / 4095, which is 1.0 at rest. Report pull depth instead.
            trigger = data[0] | (data[1] & 0xF) << 8
            grip = data[1] >> 4 | data[2] << 4
            changes["trigger"] = round(1 - trigger / 4095, 3)
            changes["grip"] = round(1 - grip / 4095, 3)
        elif identifier == THUMBSTICK and len(data) >= 4:
            x, y = struct.unpack_from("<2h", data)
            changes["stick_x"] = round(x / (32767 if x > 0 else 32768), 3)
            changes["stick_y"] = round(y / (32767 if y > 0 else 32768), 3)
        elif identifier == BATTERY and data:
            changes["battery"] = data[0]
        raw = dict(self.raw)
        raw[identifier] = data
        return ControllerState(**{**self.__dict__, **changes, "raw": raw})

    def describe(self) -> str:
        def names(values: frozenset[str]) -> str:
            return ",".join(sorted(values)) or "-"
        battery = "?" if self.battery is None else f"{self.battery}%"
        return (
            f"buttons {names(self.buttons):<18} trigger {self.trigger:5.3f} grip {self.grip:5.3f} "
            f"stick {self.stick_x:+6.3f} {self.stick_y:+6.3f} touch {names(self.touches):<24} "
            f"near {names(self.proximity):<24} battery {battery}"
        )


def imu_sample(data: bytes) -> tuple[int, tuple[int, ...]]:
    """Return the timestamp and the raw accel and gyro counts of an ID 1 sample (scales in tracking/imu_fusion.py)."""
    timestamp = struct.unpack_from("<I", data)[0]
    return timestamp, struct.unpack_from("<6h", data, 6)
