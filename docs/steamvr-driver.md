# SteamVR driver

The `nice_touch` driver adds a bonded Touch Plus to SteamVR on the Frame as an `oculus_touch` controller, with the `oculus_quest_plus_controller_right` render model. SteamVR's stock Touch bindings apply. In testing, the controller drove the dashboard laser and trigger clicks, and its rotation matched the hand.

Position is not tracked yet. The driver places the controller with an elbow model anchored to the headset, so it rotates correctly but does not move through space. Real position needs constellation tracking of the controller's IR LEDs.

## Install

On the Frame, with the checkout at `~/nice-touch` and a confirmed bond at `~/.local/state/nice-touch/right-touch-plus.bond.json`:

```bash
bash steamvr/install.sh
systemctl --user restart steamvr.service
```

`install.sh` builds the driver, registers it with `vrpathreg`, and enables `nice-touch.service`, which starts and stops with `steamvr.service`. `uninstall.sh` reverses all three. While the service runs, Roy hosts the Quest controller, so the Frame's own controllers cannot connect. Stopping the service returns Roy to its stock firmware within three seconds, and vrserver reconnects to it.

`roy/with-radio.sh` stops SteamVR, which also stops the service, so pairing and the `roy.host` CLI still work unchanged.

## How it fits together

| Part | Runs in | Role |
| --- | --- | --- |
| [`roy/host.c`](../roy/host.c) | Roy RAM | Pulsar host, uplink decryption, notification table, IMU orientation filter, and an 8-entry ring of 80-byte frames written every 2 ms |
| [`service/nice_touch_service.py`](../service/nice_touch_service.py) | systemd user service | Loads the program over SWD, answers connection requests, reads one frame per poll, and publishes `/dev/shm/nice-touch-right` |
| [`steamvr/src/driver.cpp`](../steamvr/src/driver.cpp) | vrserver | Reads the shared block, adds the controller when it connects, and reports inputs and pose |

SteamVR's `driver_cv.so` owns Roy's SPI port and data-ready line, but not the SWD or reset lines. When Roy stops answering, vrserver logs `Waiting for Roy dongle connection` and keeps running. The service holds `/tmp/roy_dongle_program.lock`, which vrserver takes before it reflashes Roy, so SteamVR does not reprogram Roy underneath it. At SteamVR start, vrserver briefly holds that lock itself. The service then retries after three seconds.

Bit-banged SWD costs about 230 µs per 32-bit word plus 0.6 ms per command, which is too slow to copy the 500 Hz IMU stream. So Roy runs the orientation filter, and each poll reads a 1-word frame counter and one 20-word frame. The service publishes at about 167 Hz. The newest IMU sample is about 6 ms old at the median and 10 ms old in the worst case.

## IMU

Notification 1 carries one sample about every 1980 µs. The layout is a 32-bit µs timestamp, a 16-bit field that is always zero, three accelerometer values, and three gyroscope values. The scales were fitted from a recorded motion sequence:

| Sensor | Scale | Evidence |
| --- | --- | --- |
| Accelerometer | 1 milli-g per count | Reads 1000 to 1006 counts at rest in every orientation |
| Gyroscope | 1/8.192 °/s per count, ±4000 °/s | A 360° table turn integrated to 0.1218 °/s per count. At 0.122, four rest-to-rest rotations closed within 3°, and no other standard range came within 25° |

The factory calibration matrices in the Quest's controller JSON (`AccCalibration`, `GyroCalibration`) encode the axis permutation `(x, y, z) = (raw x, −raw z, raw y)`. That gives the OpenVR controller frame directly: +X right, +Y up, −Z forward. Holding the controller level puts gravity on +Y.

The filter is a Mahony complementary filter. It integrates the gyro, corrects toward gravity while |a| is within 8 % of 1 g, and learns gyro bias after 0.4 s of stillness. [`service/imu_fusion.py`](../service/imu_fusion.py) is the reference version used to tune it offline, and `roy/host.c` runs the same filter in single-precision float. On the recording, heading drift over 130 s at rest was below 0.1° after the filter learned a 0.42 °/s bias.

Heading has no absolute reference. The driver turns the controller's heading onto the headset's when the controller connects, and again when the system button is held for one second (`recenterHoldSeconds`).

## Shared state

[`steamvr/src/shared_state.h`](../steamvr/src/shared_state.h) defines the 104-byte block. The service rewrites it whole on every publish with a CRC-32, and the driver discards blocks that fail the check. Timestamps are `CLOCK_MONOTONIC`. `sample_time` maps the controller's IMU clock to the host clock using the least-delayed sample over the past five seconds. The driver passes the difference as `poseTimeOffset` with the angular velocity, so SteamVR extrapolates the rotation to display time.

## Not done

- **Position.** Needs constellation tracking from the Frame's cameras.
- **Haptics.** The host-to-controller downlink is not decoded, so haptic events are ignored.
- **Skeletal input.** The Touch profile's skeleton paths are removed, so apps fall back to their own hand poses.
- **Left controller.** Not bonded yet.
