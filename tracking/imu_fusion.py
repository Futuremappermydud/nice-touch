"""Orientation from Touch Plus IMU samples.

Notification 1 carries one IMU sample about every 1980 µs:

    u32 timestamp (µs)  u16 (always 0)  i16 accel[3] (milli-g)  i16 gyro[3] (1/8.192 °/s)

The scales were fitted on hardware: the accelerometer reads 1000 counts at rest,
and integrating the gyro at 0.122 °/s per count reproduced a 360° table turn and
four rest-to-rest rotations to within 3°. The axis matrices come from the
controller's factory calibration (TrackedObject.AccCalibration and
GyroCalibration in the Quest's controller JSON), which map raw axes onto the
OpenVR controller frame: +X right, +Y up, -Z forward.

`Mahony` is a complementary filter: gyro integration, a gravity correction while
the controller is not accelerating, and gyro bias learned while it is still.
"""

import math
import struct
from dataclasses import dataclass

GRAVITY = 9.80665
ACCEL_SCALE = GRAVITY / 1000.0                  # m/s² per count
GYRO_SCALE = math.radians(1.0 / 8.192)          # rad/s per count

# Rows of the right controller's factory matrices, rounded to the axis permutation
# they encode. Both left and right Touch Plus records use the same permutation.
AXES = ((1.0, 0.0, 0.0), (0.0, 0.0, -1.0), (0.0, 1.0, 0.0))

Quat = tuple[float, float, float, float]
Vec = tuple[float, float, float]


@dataclass(frozen=True)
class Sample:
    timestamp: int   # controller µs, wraps at 2³²
    accel: Vec       # m/s², controller frame
    gyro: Vec        # rad/s, controller frame


def _apply(matrix, v: Vec) -> Vec:
    return tuple(row[0] * v[0] + row[1] * v[1] + row[2] * v[2] for row in matrix)


def parse(data: bytes, matrix=AXES) -> Sample:
    timestamp, _, ax, ay, az, gx, gy, gz = struct.unpack_from("<IH6h", data)
    accel = _apply(matrix, (ax * ACCEL_SCALE, ay * ACCEL_SCALE, az * ACCEL_SCALE))
    gyro = _apply(matrix, (gx * GYRO_SCALE, gy * GYRO_SCALE, gz * GYRO_SCALE))
    return Sample(timestamp, accel, gyro)


def q_mul(a: Quat, b: Quat) -> Quat:
    aw, ax, ay, az = a
    bw, bx, by, bz = b
    return (aw * bw - ax * bx - ay * by - az * bz,
            aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw)


def q_rotate(q: Quat, v: Vec) -> Vec:
    w, x, y, z = q
    # v + 2w(u×v) + 2u×(u×v), with u = (x, y, z)
    cx, cy, cz = y * v[2] - z * v[1], z * v[0] - x * v[2], x * v[1] - y * v[0]
    return (v[0] + 2 * (w * cx + y * cz - z * cy),
            v[1] + 2 * (w * cy + z * cx - x * cz),
            v[2] + 2 * (w * cz + x * cy - y * cx))


def q_conj(q: Quat) -> Quat:
    return (q[0], -q[1], -q[2], -q[3])


def q_normalize(q: Quat) -> Quat:
    n = math.sqrt(sum(c * c for c in q))
    return tuple(c / n for c in q)


def q_from_up(up: Vec) -> Quat:
    """Rotation taking the measured body up vector onto world +Y, with zero heading change."""
    n = math.sqrt(sum(c * c for c in up))
    ux, uy, uz = (c / n for c in up)
    # Rotate body `up` to (0, 1, 0): axis = up × Y, angle = acos(up · Y).
    axis = (-uz, 0.0, ux)
    s = math.hypot(axis[0], axis[2])
    angle = math.atan2(s, uy)
    if s < 1e-9:
        return (1.0, 0.0, 0.0, 0.0) if uy > 0 else (0.0, 1.0, 0.0, 0.0)
    h = math.sin(angle / 2) / s
    return (math.cos(angle / 2), axis[0] * h, 0.0, axis[2] * h)


class Mahony:
    KP = 1.0              # gravity correction gain (1/s)
    KP_SETTLING = 10.0    # faster pull-in for the first second
    ACCEL_GATE = 0.08     # use gravity only while |a| is within 8 % of 1 g
    STILL_RATE = math.radians(2.0)
    STILL_SECONDS = 0.4
    BIAS_RATE = 0.5       # bias learning rate per second of stillness

    def __init__(self) -> None:
        self.q: Quat = (1.0, 0.0, 0.0, 0.0)
        self.bias: Vec = (0.0, 0.0, 0.0)
        self.rate: Vec = (0.0, 0.0, 0.0)   # bias-corrected body rate of the latest sample
        self.initialized = False
        self.elapsed = 0.0
        self.still_for = 0.0
        self.last_timestamp: int | None = None

    def reset(self) -> None:
        self.__init__()

    def update(self, sample: Sample) -> None:
        if self.last_timestamp is None:
            dt = 0.0
        else:
            delta = (sample.timestamp - self.last_timestamp) & 0xFFFFFFFF
            dt = delta * 1e-6 if delta < 100_000 else 0.0  # skip gaps and controller restarts
        self.last_timestamp = sample.timestamp
        a = sample.accel
        a_norm = math.sqrt(a[0] ** 2 + a[1] ** 2 + a[2] ** 2)
        if not self.initialized:
            if abs(a_norm - GRAVITY) < 0.2 * GRAVITY:
                self.q = q_from_up(a)
                self.initialized = True
            return

        w = tuple(g - b for g, b in zip(sample.gyro, self.bias))
        self.rate = w
        speed = math.sqrt(w[0] ** 2 + w[1] ** 2 + w[2] ** 2)
        steady = abs(a_norm - GRAVITY) < self.ACCEL_GATE * GRAVITY
        self.still_for = self.still_for + dt if steady and speed < self.STILL_RATE else 0.0
        if self.still_for > self.STILL_SECONDS and dt:
            k = min(1.0, self.BIAS_RATE * dt)
            self.bias = tuple(b + k * gr for b, gr in zip(self.bias, w))

        correction = (0.0, 0.0, 0.0)
        if steady and dt:
            # Error between measured up and the up the estimate predicts, in the body frame.
            up = q_rotate(q_conj(self.q), (0.0, 1.0, 0.0))
            m = tuple(c / a_norm for c in a)
            e = (m[1] * up[2] - m[2] * up[1], m[2] * up[0] - m[0] * up[2], m[0] * up[1] - m[1] * up[0])
            gain = self.KP_SETTLING if self.elapsed < 1.0 else self.KP
            correction = tuple(gain * c for c in e)
        self.elapsed += dt

        wx, wy, wz = (wi + ci for wi, ci in zip(w, correction))
        angle = math.sqrt(wx * wx + wy * wy + wz * wz) * dt
        if angle > 0:
            s = math.sin(angle / 2) / (angle / dt)
            self.q = q_normalize(q_mul(self.q, (math.cos(angle / 2), wx * s, wy * s, wz * s)))

    @property
    def world_rate(self) -> Vec:
        return q_rotate(self.q, self.rate)

    @property
    def valid(self) -> bool:
        return self.initialized and self.elapsed > 0.5


class ClockMap:
    """Map controller µs timestamps to CLOCK_MONOTONIC using the least-delayed arrival."""

    WINDOW = 5.0

    def __init__(self) -> None:
        self.offset: float | None = None
        self.last: int | None = None
        self.unwrapped = 0
        self.best_age = 0.0

    def convert(self, timestamp: int, received: float) -> float:
        if self.last is not None:
            delta = (timestamp - self.last) & 0xFFFFFFFF
            if delta > 1_000_000:
                self.offset = None  # controller restarted its clock
                delta = 0
            self.unwrapped += delta
        self.last = timestamp
        seconds = self.unwrapped * 1e-6
        candidate = received - seconds
        # The smallest offset is the sample that waited least before the host read it.
        # Let it creep up slowly so clock drift cannot pin it.
        if self.offset is None or candidate < self.offset or seconds - self.best_age > self.WINDOW:
            self.offset = candidate
            self.best_age = seconds
        return seconds + self.offset

    def peek(self, timestamp: int) -> float:
        """Map a timestamp near the last one converted, earlier or later, without updating the map."""
        if self.last is None or self.offset is None:
            raise ValueError("no timestamp converted yet")
        delta = ((timestamp - self.last + 0x80000000) & 0xFFFFFFFF) - 0x80000000
        return (self.unwrapped + delta) * 1e-6 + self.offset
