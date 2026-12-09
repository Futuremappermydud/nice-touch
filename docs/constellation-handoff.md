# Handoff: constellation tracking for the Touch Plus on the Frame

Written 2026-12-04. Read [steamvr-driver.md](steamvr-driver.md), [pulsar-host.md](pulsar-host.md) and [quest-tracking.md](quest-tracking.md) first.

This is the original investigation. The current implementation uses the [XRService controller queues](xrservice-controller-queues.md) and [LED phase lock](led-phase-lock.md).

## Goal and constraint

The right Touch Plus works in SteamVR with 3DoF orientation and an elbow model for position. The goal is real position from constellation (IR LED) tracking.

The user has decided how this must be done. The result must **integrate with the Frame's built-in tracking (driver_cv + XRService), using a different calibration and model for the Touch Plus**. Do not build a separate blob-detection or PnP tracker on camera frames as the deliverable. The camera hooks may be used only to diagnose problems.

## How the Frame tracks its own controllers

- Steam Frame controllers are BLE devices (LLPM). Roy runs Valve's stock Zephyr firmware, `/opt/steamvr/drivers/frame_hmd/resources/firmware/roy/roy_dongle_fw.hex`. The firmware strings include `host_control`, `_timesync_init`, `Wireless Control`, `BLE Scan`, `NRFX_SPIS` and `Sync Button`.
- `driver_cv.so` (`/opt/steamvr/drivers/cv/bin/linuxarm64/`, running inside vrserver) talks to Roy over SPI (`/dev/spidev0.1`, plus a DRDY line). Its classes include `CRoyDongle` (`SendAndReceiveImpl`, `SpiThreadFunc`), `CRoyController`, `CRoyPairing`, `CRoyUpdater` and `ITrackedControllerLedControl`. The log strings `%s - First LED frame scheduled` and `[CCVTrackedControllerDriver] Set LED brightness for controller %d -> %d` show that driver_cv drives LED timing.
- vrserver programs Roy with openocd at each start (see `vrserver.txt`). Roy then logs `Roy dongle device info: serial=…`, the pairing table and `RoyConsoleD` lines.
- Two Frame controllers are paired (`2ada30dbe5f2`, `121c61df5ced`). No log on the Frame shows one connecting, so no connection trace is available yet.
- Each controller's device JSON is cached at `~/.config/openvr/config/roy/<serial>.json`, apparently read from the device over the link. It contains `device_class`, `imu.plus_x`, `imu.plus_z`, `imu.position`, `lighthouse_config.modelPoints` and `lighthouse_config.modelNormals` (18 LEDs), `manufacturer`, `model_number` (`Roy_Left`), `revision` and `tracked_controller_role`. The base files are in `/opt/steamvr/drivers/frame_controller/resources/config/*_base.json`.
- **The Touch Plus model goes in that JSON.** The Quest calibration in `quest-extract/calibration/controller/right.json` has `ModelPoints`: 8 LEDs, each with 9 values, where the first 3 are position and the next 3 are the normal. It also has `ImuPosition`, `AccCalibration` and `GyroCalibration`. The units and the axis convention relative to the Frame's controller frame are not checked yet.
- XRService owns the IR cameras: `/dev/video9` and `/dev/video13` at 1056×1024, and `/dev/video6` and `/dev/video7` at 640×480. The 1056×1024 cameras alternate a long exposure with a short one 8.4 ms later, about every 33 ms. The short exposure is presumably the controller LED frame. `XRServiceSettings.json` has `controllerTrackingOptions` (FeatureNN disabled for logic, GripNet enabled). The XRService logs are in `~/.local/share/Steam/logs/XRService-*.log`.

## How the Touch Plus times its IR LEDs

These offsets are from Elk (`quest-extract/firmware/elk-app.bin`, loaded at `0x14000`):

| Item | Location / value |
| --- | --- |
| LED config setter | `0x1fb98`, which takes `{u32 period_us, u32 ontime_us, i32 delay_us}`. It rejects the config if ontime > max (75 µs), ontime > period, or period > max (500,000 µs). It stores the config at `0x200069f8` |
| Default at init (`0x16e84`) | period 33333 (`0x8235`), ontime 19, delay −9 |
| Property/command dispatch | `0x28178`. `msg[0]` is the ID and `msg+4` points to the payload. ID **`0x28`** is the IR LED config, logged as "IR LED configured: p=%lu, ot=%lu, d=%li" |
| LED thread | `irled_manager.c` around `0x15586`. It waits for system time, enables synctrig, then sets the pulse **start** to `delay − ontime/2` within each period, so `delay` (d) is the pulse centre on the shared clock (corrected 2026-12-04) |

On the Quest side, `libsyncboss.so` `syncboss_input_get_led_config` (`0x533a0`) calls a property read (`0x5a3bc`) with ID `0x28` and a 12-byte result. The SyncBoss firmware (`syncboss-app.bin`, base `0x1000`, `nice_cam_mgr.c`) sends "constellation cadence [P, D]" to the Android side as host message `0x6a` at `0x39a7c`. Android then configures the controllers.

**Not decoded yet:** how a property write such as `0x28` is framed on the Pulsar downlink, from host to controller. The current Roy host sends no downlink data. The fallback is that LED timing follows the beacon clock. The beacon timestamp is a 48-bit µs field set by our host, so the LED phase can be moved by offsetting the timestamps.

## Code changed in this session (not built or tested on hardware)

- `roy/host.cpp`: new mailbox fields `0x68 timestamp_adjust` (int32 µs added to every beacon timestamp) and `0x6c beacon_timestamp`. `decrypt_uplink()` now uses the latched timestamp of the current beacon. Reserved space dropped from 0x18 to 0x10 bytes, so the offsets are unchanged.
- `roy/host.py`: `Host.timestamp_adjust` and `Host.set_timestamp_adjust(us)`. `timestamp()` includes the adjustment, and `start()` zeroes `0x68`.
- `app/phase.cpp`: the phase lock reads the trim in µs from `/dev/shm/nice-touch-right-phase` and applies it to the exposure target.
- `tracking/ir_cam.{h,c}`, `tracking/ir_sweep.c` and `tracking/ir_capture.c`: **diagnostic-only** tools that read XRService's camera buffers with `pidfd_getfd`. `ir_sweep` steps the phase file and reports blobs in the short frames. It was never run with the controller in view. They need `kernel.yama.ptrace_scope=0`, which was set this session with sudo and lasts until reboot. vrserver is XRService's parent and would not need it. `tracking/` was rsynced to `frame:~/nice-touch/tracking/`, and `ir_capture` built there. When run, it got 0 frames because the cameras stop while the headset is idle or not worn.

Verify the host changes on hardware before relying on them. Run `python3 -m roy.host` with `roy/with-radio.sh` and confirm the controller still connects and decrypts with `timestamp_adjust` = 0 and with a non-zero value.

## Reverse-engineering setup

- Helper scripts (in the scratchpad, may be gone; easy to rewrite): `xr.py` (Thumb disassembly with capstone; finds strings, literal-pool references and resolved PC-relative loads) and `callers.py` (scans for Thumb-2 BL/B.W to a target). Python `capstone` 5.0.7 is installed on the Mac. There is no objdump, r2 or Ghidra.
- Local copies are in `quest-extract/frame/`: `driver_cv.so` (same SHA-256 as the Frame, `0d2660e2…`), `XRService`, `roy_dongle_fw.hex`, `roy_dongle_fw.bin` (flat binary from address 0, 0x3a32c bytes) and `frame_controller_right_base.json`. `driver_cv.so` has 3422 dynamic exports but no C++ class symbols. Use the string references.
- `elk-app.bin` base `0x14000`. `syncboss-app.bin` base `0x1000`. `libsyncboss.so` is AArch64 with exported symbols.

## Next steps

1. **Decode the SPI protocol between Roy and driver_cv.** Use both sides: `CRoyDongle::SendAndReceiveImpl` and `SpiThreadFunc` in `driver_cv.so`, and the `host_control`/SPIS handler in `roy_dongle_fw.bin`. The messages needed are dongle device info, the pairing table, controller connect and disconnect, the device-JSON read, IMU and input reports, LED control (`ITrackedControllerLedControl`, "First LED frame scheduled") and timesync.
   - A capture of a real Frame controller session would help a lot. Ask the user to stop `nice-touch.service`, let SteamVR reprogram Roy, and connect a Frame controller. Then read `vrserver.txt`, the `roy/<serial>.json` cache and the XRService log.
2. **Find what XRService assumes about controller LEDs.** It might need a fixed LED count (18), a blink or ID pattern, or the FeatureNN or GripNet models, which are trained on the Frame controller's shape. If it hard-requires a Frame-style LED arrangement, tell the user before going further. The fallback, also within "built-in tracking with a different model", would be feeding LED observations into XRService some other way.
3. **Implement the emulation in the Roy RAM program** (`roy/host.cpp` plus the service). Roy must act as the SPI slave towards driver_cv. Note that driver_cv owns the SPI port and DRDY, while the service only uses SWD and reset. The emulated device presents the Touch Plus as a controller and serves a JSON built from the Quest calibration. It streams the IMU in Valve's report format and passes buttons. It maps driver_cv's LED timing onto Pulsar LED phase, either by decoding the downlink property-`0x28` write or through `timestamp_adjust`. Vrserver also reprograms Roy on start and holds `/tmp/roy_dongle_program.lock`; see steamvr-driver.md for how the service handles that today.
4. Convert the Touch Plus `ModelPoints`/`ImuPosition` to the Frame JSON convention (metres, and the controller axis frame). Check this against how the Frame base JSON places its IMU and LEDs.

## Hardware access

`ssh frame` (user `steamos`; the sudo password is in `~/nir-hands-driver-dev/depth-runtime/scripts/setup_frame.sh`). The Quest 3 is on `adb` as root. The user is present and will press buttons or wear the headset on request. Radio tests go through `roy/with-radio.sh`, run in the background with a timeout. Afterwards, check `systemctl --user is-active steamvr.service`.
