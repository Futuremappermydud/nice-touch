# XRService controller interface (driver_cv side)

Captured 2026-12-04 with the left Frame controller connected. Tools used:
- the diagnostic hook `steamvr/src/qtap.cpp`, which is active only when `/tmp/qtap/enable` exists at driver load and patches the shared `IVRBlockQueue_005` vtable inside vrserver;
- gdb on vrserver.

Raw log: `quest-extract/frame/spi/qtap1.log`.

## Queues

All three queues are **created by driver_cv** (vrserver) through the public `IVRBlockQueue_005` interface when a controller activates. XRService connects to them. Arguments to `Create(path, dataSize, headerSize, count, flags)`:

| Path | Data size | Header size | Blocks | Flags | Direction |
| --- | ---: | ---: | ---: | ---: | --- |
| `/xrservice/controller/data` | 48 | 512 | 4 | 0 | driver_cv → XRService |
| `/xrservice/controller/event` | 24592 | 512 | 4 | 0 | driver_cv → XRService |
| `/xrservice/controller_<id>/pose` | 144 | 512 | 4 | 1 (OwnerIsReader) | XRService → driver_cv |

`<id>` is driver_cv's controller number, which was 4 for this controller.

### data (IMU), about 220 Hz

| Offset | Type | Field |
| ---: | --- | --- |
| 0 | u32 | controller id (4) |
| 4 | u32 | message type (0 = IMU; no other type was seen) |
| 8 | f64 | sample time in seconds, **`CLOCK_MONOTONIC_RAW`** domain (it runs about 0.44 s ahead of `CLOCK_MONOTONIC` on this boot) |
| 16 | f32×3 | accelerometer, m/s², controller IMU frame (about 9.8 at rest) |
| 28 | f32×3 | gyroscope, rad/s |
| 40 | 8 bytes | zero |

### event (connect), once

`u32 id (4)`, `u32 type (1 = connected)`, `u64 hwid (0x1008010000030001)`, then the **controller config as NUL-terminated JSON text**. The JSON includes `device_class`, `device_serial_number`, `head{plus_x,plus_z,position}`, `imu{…}`, `manufacturer`, `model_number`, `revision`, `tracked_controller_role`, and presumably `lighthouse_config` too. The hook truncated the dump at 1 KiB, so the full JSON still needs capturing. driver_cv also writes a disconnect event; that format has not been seen yet.

### pose, written by XRService, 144 bytes

`u32 id`, `u32` (unused), `f64 time`, `f64 quat[4]`, `f64 pos[3]`, `f64 vel[3]`, `f64 angvel[3]`, `f64 accel[3]`. In one example the quaternion norm is 1.000, the position is about 0.5 m from the origin, and the acceleration is about (1.6, 3.5, 8.8).

The quaternion is stored as `w, x, y, z`. The stock queue reader maps world positions, velocities, and orientations to SteamVR by rotating 180° about X. Angular velocity is expressed in controller coordinates.

## LED exposure timing

XRService calls back into driver_cv through `libArcturusPerception.so` (`PE_XRIPCClient.cpp:819 processClientFunction`, which has debug info). The handler in driver_cv is at `0xd5808` → `0xd5770`. It converts two times to the host clock (`t − offset`) and **broadcasts** them to every controller's `ITrackedControllerLedControl` (a vector at `this+0x8a8`, method 0 at `0xceb08` → `0xfab80`).

- The arguments are `(exposure_start, exposure_end)` in seconds. Observed values: 143.196200197 and 143.196237430, so the exposure lasts **37.2 µs**, repeating every **33.3333 ms**.
- `0xfab80` keeps the interval (seeded with 1/30 s) and the duration, then schedules the controller's LED pulse (`0xf9ef0`), which becomes SPI message `64`.
- A separate callback sets the LED brightness (`0xcea78`, `Set LED brightness for controller %d -> %d`).

## What feeding the queues takes

1. From the `nice_touch` driver in vrserver: `Create` the three queues, or `Connect` if driver_cv already made them. Send a connect event whose JSON holds the Touch Plus `lighthouse_config` (8 LEDs) and IMU placement. Then stream IMU blocks in `CLOCK_MONOTONIC_RAW` and read the pose back. Still open: whether a second set of queues or a different controller id is allowed, since the paths are fixed and driver_cv creates them only when its own controller connects.
2. Fire the Touch Plus LEDs inside XRService's 37 µs exposure. The period already matches (33,333 µs). The phase needs the exposure times (the driver_cv callback, or our own PE client through `libArcturusPerception.so`) and a Pulsar-to-host clock mapping accurate to about 10 µs. That accuracy is the hard part. Our current mapping is only good to about 1 ms. The Touch Plus `ontime` is 19 µs by default and its maximum is 75 µs.

## Connect event: block properties (found 2026-12-04)

The JSON text in the event block is not enough. Before copying the JSON and releasing the block, driver_cv writes three properties **on the event block's handle** (as the property-container root) through `IVRPaths_002` (`StringToHandle`, then `WritePathBatch` with one `PathWrite_t` of 0x38 bytes, `writeType` 0, u16 at +0x30 = 1):

| Path | Tag | Value |
| --- | --- | --- |
| `/controllerOnboardConfigData/blockDataSize` | 3 (uint64), 8 bytes | `strlen` of the onboard JSON |
| `/controllerDefaultConfigData/blockDataSize` | 3 (uint64), 8 bytes | `strlen` of the default JSON |
| `/controllerConfigData/deviceSerialNumber` | 5 (string) | serial, NUL included |

Without the sizes, XRService reads 0 bytes and logs `{"default": {}, "onboard": {}}`, followed by `Key plus_z or plus_x or position not present in onboard controller config`.

With them, `steamvr/src/xr_feed.cpp` gets the Touch Plus through controller registration. On Dec. 8, once the LED phase lock was active, XRService matched all eight LEDs and returned fresh 6DoF poses. The driver publishes these poses while they are fresh and falls back to the elbow model otherwise. The `driver_nice_touch.constellationTracking` SteamVR setting controls the optical feed, which defaults to enabled for the right controller.

The disconnect event type is 0 (`WriteConnectionOrDisconnectionInBQ(id, 0)`); XRService logs it as `Disconnection`. The driver keeps the queues open across radio reconnects and sends disconnect and connect events on the same handles. Destroying and then recreating the queues while XRService was running left it holding the old queues, and controller registration failed with `InvalidHandle`.

`IVRBlockQueue` must be declared outside an anonymous namespace. Otherwise GCC devirtualizes calls on the abstract class into `__cxa_pure_virtual`, which aborts vrserver; that was the cause of the earlier crashes.
