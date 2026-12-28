# SteamVR driver

The `nice_touch` driver adds bonded Touch Plus controllers to SteamVR on the Frame with the stock Touch Plus render models and automatic remapping for Oculus Touch game bindings.

Tap the left controller's Menu button or the right controller's Meta button to open or close the SteamVR dashboard. Hold either button and squeeze either trigger for a screenshot. The dashboard stays in its current state when you use the screenshot shortcut.

The Frame's built-in XRService tracker estimates each controller's position and orientation from its IR LEDs and IMU. Each hand has its own factory LED calibration. If XRService stops producing a pose, for example when the two controllers touch and hide each other's LEDs, the driver holds the last optical position and keeps turning the controller with the IMU. Quest does the same.

XRService itself keeps publishing a pose when few LEDs face the cameras, and that pose can be wrong ([issue #9](https://github.com/Futuremappermydud/nice-touch/issues/9)). The pose block has no tracking status, so `steamvr/src/camera_fix.h` compares consecutive poses and the driver holds the position as above when it finds one of these:

| Failure | Sign | Followed again |
| --- | --- | --- |
| Wrong heading: the LEDs are matched to a pose turned about the vertical | The heading changes by more than 0.6 rad that the gyro doesn't explain. In the recording it flipped 135° in one 4 ms sample and back 15 s later | When the heading flips back, or after 1 s of real movement in which the cameras and IMU agree |
| Sliding: the cameras keep correcting the position one way | More than 4.5 cm within 0.8 s that the velocity doesn't explain. Not judged around movement faster than 1.5 m/s, where larger corrections are normal | Below 0.03 m/s over 0.4 s |
| Coasting: no camera corrections, for up to 60 s (`maxTimeWithoutVisualPoseUpdateFor6DoFImuPrediction`) | None for 0.3 s and more than 3 cm of movement | When corrections return |
| Position jump | A single unexplained step over 3 cm | After at least 0.2 s of consistent samples |

The thresholds come from one 2 minute recording of a pair of Touch Plus (firmware 207.5.0). The position is compared with the velocity because the published acceleration still contains the bias XRService subtracts, so comparing the velocity with the acceleration looks like a constant stream of camera corrections.

The optional [EVPR worker](evpr.md#trying-extended-volume-tracking-on-the-frame) can update that held position during a dropout. It never supplies button state or replaces the IMU orientation.

Until the first optical pose arrives after connecting, the driver uses IMU orientation and a headset-anchored elbow model. Set `driver_nice_touch.constellationTracking` to `false` in SteamVR settings to use the elbow model only.

SteamVR extrapolates each pose linearly from its sample time to the time an application asks for. For the optical pose, the driver passes rates chosen so that this extrapolation matches Quest 3's own Touch Plus predictor ([pose prediction](quest-prediction.md)) at the horizon SteamVR uses. That horizon is the sample's age plus SteamVR's lead, computed as 3 ms running start, one display frame and the headset's vsync-to-photons time (19.7 ms at 144 Hz). Like Quest, the driver:

- scales the horizon by `min(1, 2.75·(|ω| + 5|v|))`, so a nearly still controller is extrapolated less;
- moves the position by Quest's fitted velocity and acceleration weights;
- limits the acceleration to 140 m/s²;
- holds the sample's pose with no extrapolation past 200 ms.

XRService's acceleration field is the accelerometer's specific force in the controller frame. The driver rotates it into XRService's world, where up is −Y, then removes gravity.

## Steam Link

For [issue #8](https://github.com/Futuremappermydud/nice-touch/issues/8), run `build/nice-touch-ctl steam-link on` and restart SteamVR before connecting to the PC. The setting persists across updates. Use `steam-link off` and restart to restore local Touch bindings. This compatibility mode still needs verification on a live Frame and PC.

The driver reads Valve's installed Frame controller input profile, uses its controller type and stick and face-button paths, and selects SteamVR's stock Touch Plus render models. Only the physical system button is reported to SteamVR. The local dashboard and screenshot shortcuts and extra proximity controls are omitted. A missing or incompatible Frame profile leaves the local bindings active and logs the reason. The radio service still identifies the hardware as Touch Plus, so switching back to the stock pair works the same way.

The [Frame layout](https://frametop.github.io/frametop/testbench/docs/controller-inputs.html) puts all four letter buttons on the right. In this mode, right A/B stay A/B and left X/Y map to D-pad down/left. Check the game's bindings if it expects different directions.

Run `build/nice-touch-ctl steam-link` and check for `active profile frame_controller`. Verify that both hands move and send buttons on the PC, that one menu press opens a single dashboard, and that the dashboard stays unified after switching back to Frame controllers in the same session.

## Install

On the Frame, with the checkout at `~/nice-touch` and a confirmed bond at `~/.local/state/nice-touch/right-touch-plus.bond.json`:

```bash
bash steamvr/install.sh
systemctl --user restart steamvr.service
```

`install.sh` builds the application, Roy firmware and SteamVR driver, registers it with `vrpathreg`, enables `nice-touch.service`, which starts with `steamvr.service`, and adds the Nice Touch app to Steam's app launcher. `uninstall.sh` reverses all of it. Roy hosts either the Quest controllers or the Frame's own controllers. In the default automatic mode, waking the unused pair switches Roy to it. The Nice Touch app shows and changes this; see [Switching between Frame and Quest controllers](controller-switching.md). Stopping the service returns Roy to its stock firmware within three seconds, and vrserver reconnects to it.

When `~/.local/state/nice-touch/left-touch-plus.bond.json` is present, the service
loads it alongside the default right bond. Both bonds must use the same Pulsar
network. Use `--left-bond` to choose a different path for the second bond. See
[two-controller pairing](pulsar-host.md#two-touch-plus-controllers).

`roy/with-radio.sh` stops SteamVR, which also stops the service, so the native pairing tool and the `roy.host` diagnostic can access Roy.

## How it fits together

| Part | Runs in | Role |
| --- | --- | --- |
| [`roy/host.cpp`](../roy/host.cpp) | Roy RAM | Pulsar host, uplink decryption, notification table, IMU orientation filter, and an 8-entry ring of 104-byte frames written every 2 ms |
| [`app/service.cpp`](../app/service.cpp) | systemd user service | Loads the program over SWD, answers connection requests, reads both streams over hardware SPI with SWD fallback, publishes `/dev/shm/nice-touch-right` and `/dev/shm/nice-touch-left`, and keeps the IR LED configuration applied over the downlink (`--led-period/--led-ontime/--led-delay`, default auto/75/−9 µs) |
| [`steamvr/src/driver.cpp`](../steamvr/src/driver.cpp) | vrserver | Reads both shared blocks, registers each connected controller, and reports its inputs and pose |

The service shares `/dev/spidev0.1` with SteamVR's `driver_cv.so`. Linux serializes individual SPI transfers. Roy accepts a tagged frame request and echoes its token with the frame in a separate transfer. The first 256 reply bytes are zero because the [observed SteamVR transactions](roy-spi-protocol.md) are at most 256 bytes. SteamVR continues to own its data-ready GPIO. The service holds `/tmp/roy_dongle_program.lock` so vrserver cannot reprogram Roy during the session. At SteamVR start, vrserver briefly holds that lock itself. The service then retries after three seconds.

Roy runs the orientation filter and updates its frame ring at 500 Hz. The service polls each controller at up to 250 Hz with a tagged request (`NTF1` for the primary endpoint, `NTF2` for the secondary). The request names how many IMU samples the service already has. Roy's reply carries the newest frame, then every raw IMU sample since then, up to 32 (64 ms). XRService receives every sample the controller sends, about 500 per second. With only the newest sample per poll, it received about 99 per second and kept resetting its controller filter during fast motion. Roy runs the SPI handler inside its radio waits, so each reply copies only a few entries, and the handler never starts within 50 µs of a radio deadline. When a longer copy was allowed to delay beacons, uplink decoding fell from 99% to 64%. SWD remains available for loading and resetting Roy, connection requests, LED control, clock sync, and diagnostics. The service falls back to reading frames over SWD if the SPI device cannot be opened or three consecutive frame requests fail. `--swd` selects SWD frame reads explicitly.

The service starts with a 33,333 µs period and measures the exposure cadence, including the 30,000 µs period reported in [issue #4](https://github.com/Futuremappermydud/nice-touch/issues/4). An explicit nonzero `--led-period` selects a fixed period without automatic phase adjustment. A controller with live button packets and no IMU still reports inputs. The pose stays invalid until tracking is available.

## IMU

Notification 1 carries one sample about every 1980 µs. The layout is a 48-bit µs timestamp, three accelerometer values, and three gyroscope values. Newer controller firmware sends notification 28 instead, with only the low 16 bits of the timestamp. Roy restores the rest from the beacon count and stores both as the 18-byte form (`roy/imu_format.h`). The scales were fitted from a recorded motion sequence:

The short form was checked against Quest 3 build `53145330037100520`: its controller firmware defines notification 28 as 14 bytes, and its `libsyncboss.so` reads a 16-bit timestamp, accelerometer, then gyroscope, with the scales of notification 1.

The service reads the controller's firmware version (Pulsar register `0x24`) once per connection, for the log, `nice-touch-ctl status` and the app. The record starts `[u8 major][u8 minor][u16 patch]`. It is only for diagnosis: a controller that doesn't answer works as before. Quest build `52433670036000520` carries version 207.5.0, and `53145330037100520` carries 210.37.65535. Both define notification 1, so the version doesn't prove which form a controller sends.

| Sensor | Scale | Evidence |
| --- | --- | --- |
| Accelerometer | 1 milli-g per count | Reads 1000 to 1006 counts at rest in every orientation |
| Gyroscope | 1/8.192 °/s per count, ±4000 °/s | A 360° table turn integrated to 0.1218 °/s per count. At 0.122, four rest-to-rest rotations closed within 3°, and no other standard range came within 25° |

The factory calibration matrices in the Quest's controller JSON (`AccCalibration`, `GyroCalibration`) encode the axis permutation `(x, y, z) = (raw x, −raw z, raw y)`. That gives the OpenVR controller frame directly: +X right, +Y up, −Z forward. Holding the controller level puts gravity on +Y.

The filter is a Mahony complementary filter. It integrates the gyro, corrects toward gravity while |a| is within 8 % of 1 g, and learns gyro bias after 0.4 s of stillness. [`tracking/imu_fusion.py`](../tracking/imu_fusion.py) is the reference version used to tune it offline, and `roy/host.cpp` runs the same filter in single-precision float. On the recording, heading drift over 130 s at rest was below 0.1° after the filter learned a 0.42 °/s bias.

In elbow-model mode, the IMU heading has no absolute reference. The driver aligns the heading to the headset when it enters that mode and when the system button is held for one second (`recenterHoldSeconds`).

The Touch Plus render models use a different origin and axes from the factory tracking calibration. The driver supplies SteamVR with the fixed transform from the model to the IMU for both tracking modes. The right-hand transform was estimated by aligning the eight calibrated LED positions and normals to SteamVR's stock Touch Plus body mesh and accounting for the calibrated IMU position. The left-hand transform mirrors it across X.

### Laser pointer

SteamVR's dashboard laser starts at the render model's `tip` component. Valve's stock Touch Plus model puts it 1.67 cm toward the inside of the hand, which looks off-centre ([issue #5](https://github.com/Futuremappermydud/nice-touch/issues/5)). When SteamVR loads the driver, it writes its own copy of the model to `resources/rendermodels/nice_touch_plus_{left,right}`. The copy links the stock mesh files and moves the tip to `laserInward` metres from the controller's centre line. The default, 0.007, is where the model's `openxr_aim` pose (Meta's own pointer) starts. The centre line itself (0) looked too far out, and the stock value is 0.0167. The optional `laserTilt` setting tilts the laser down by that many degrees (stock 37.4). Changes take effect after a SteamVR restart. If the stock model can't be read, the driver uses it unchanged.

## Shared state

[`steamvr/src/shared_state.h`](../steamvr/src/shared_state.h) defines the block: controller state, then a 32-entry ring of every IMU sample (time, accel, gyro, controller µs) with a count of samples written. The driver hands XRService each new sample in order, at most two per 2 ms tick, because XRService's data queue is only four blocks deep. The service rewrites it whole on every publish with a CRC-32, and the driver discards blocks that fail the check. Timestamps are `CLOCK_MONOTONIC`. `sample_time` maps the controller's IMU clock to the host clock using the least-delayed sample over the past five seconds. The driver passes the difference as `poseTimeOffset` with the angular velocity, so SteamVR extrapolates the rotation to display time.

## Capacitive inputs

The touch inputs cover A/B (X/Y on the left), thumbstick, thumbrest, index trigger, and the second capacitive pad, which is mapped to grip touch. The driver also treats a press of a face button, thumbstick, trigger, or grip as a touch on that input.

Each pad's proximity bit is available as a separate SteamVR Input boolean. In a binding, select the **Touch** component of the source ending in `_proximity`, for example `/input/trigger_proximity/touch`. The other sources are `a_proximity` and `b_proximity` on the right, `x_proximity` and `y_proximity` on the left, plus `joystick_proximity`, `thumbrest_proximity`, and `grip_proximity` on both hands. These sources report the controller's proximity bits directly, through the Oculus Touch profile.

## Haptics

SteamVR haptic events are routed by controller to the service over a local datagram socket.
The service enables haptics once per connection (Pulsar register `0xa1`) and sends short
buffers of amplitude samples (register `0x9b`) through the same downlink as LED control.
Touch Plus plays these samples at the actuator's native frequency. SteamVR controls the
amplitude and duration. A positive-amplitude dashboard tick with a duration of zero
plays for 24 ms.

## Not done

- **Skeletal input.** The Touch profile's skeleton paths are removed, so apps fall back to their own hand poses.
