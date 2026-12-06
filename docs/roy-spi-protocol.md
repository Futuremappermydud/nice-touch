# Roy ↔ driver_cv SPI protocol (first capture)

Captured 2026-12-04 with [`tracking/spitap`](../tracking/spitap/), an LD_PRELOAD shim loaded into vrserver through a temporary `steamvr.service` drop-in, which has since been removed. The setup was stock Roy firmware with the left Frame controller `2ada30dbe5f2` connected and tracked while the headset was worn. Raw logs are in `quest-extract/frame/spi/` (`cap2.log`, `cap2.msgs`, and `vrserver.txt`). Parse them with `python3 tracking/spitap/parse.py <log> [summary|dump]`.

## Transport

- `/dev/spidev0.1` at 8 MHz, full duplex, using `SPI_IOC_MESSAGE(1)` transfers of 64 or 100 bytes. There were also a few 256-byte transfers at startup. After the dongle asserts DRDY, driver_cv switches from polling to event-driven transfers.
- Each transfer carries a stream of messages in both directions: `[type u8][len u8][chan u8][payload len bytes]`, padded with zeros.
- `chan` `0x02` is the dongle itself, `0x04` is the connected controller (driver_cv calls it "controller 4"), and `0xfc` looks like a broadcast.

## Messages seen

| Dir | Type | Chan | Len | Meaning (evidence) |
| --- | --- | --- | --- | --- |
| H→R | `56` | any | 2 | `0001`, about 2000 per 30 s. A keepalive or poll |
| H→R | `6e` | 02 | 8 | Zeros, sent at start. Possibly a reset or hello |
| H→R | `66` | 04 | 2 | `28 50` = 40, 80. Matches the log line `LED VCC 2ada30dbe5f2: 40 80` |
| H→R | `64` | 04 | 14 | **LED frame schedule**, sent about once a second (see below) |
| R→H | `28` | 02 | 22 | Dongle device info: hwid `ffff…`, firmware `0x6ac41b80` (1791236992), BLE address `95a4e37085e0` |
| R→H | `3c` | 02 | ≤40 | Dongle console text (`RoyConsoleD`) |
| R→H | `09` | 04 | ≤24 | Controller console text (`RoyConsoleP`) |
| R→H | `47`, `40` | 02 | 8 / 15 / 43 | Pairing table entries and peripheral connect state (`010e2ada30dbe5f2`) |
| R→H | `2c`, `2d` | 02 | 9 / 12 | Timesync, probably dongle clock samples |
| R→H | `33`, `34`, `37` | 02 | various | Dongle status or statistics, not decoded |
| R→H | `02` | 04 | 34 | Controller device info: hwid `1008010000030001`, firmware `0x6aa33ca8` (1789082792, matching the log), serial `2ada30dbe5f2` |
| R→H | `04` | 04 | 20 | Controller info, not decoded |
| R→H | `12` | 04 | 33 | Board and part serials (`MRL016160…`, `FRL99618…`) |
| R→H | `1e` | 04 | 22 | **IMU**, about 220 Hz (9179 messages in 42 s, often 2–3 per transfer) |
| R→H | `14`, `19`, `23`, `24` | 04 | 8 / 14 / 3 / 1 | Input state, battery and similar, not decoded |

The device JSON (`roy/<serial>.json`) did not appear on the wire in this capture. It was already cached, so it is either fetched only when the cache is missing or comes through the `CConfigDownload` path. This still needs checking.

## LED schedule (`64`)

The payload is `<u32 start, u32 period, u16 a, u16 b, u16 c>`. Example: `eb15a000 749cfc01 146d 0000 3d00`.

- `period` is 33,332,340 in units of 1 ns, which is 33.332 ms.
- `start` advances by 16,532,835 per message, sent once every 1.033 s. At 16 ticks per µs that is 1,033,302 µs, exactly 31 periods. So `start` is in 1/16 µs ticks of the shared (timesynced) clock and wraps at 32 bits.
- `a` was 18616 in the first message and 27924 after that. `c` alternates between 60 and 61, and `b` is 0. Their meanings are not known yet. `c` could be a pulse width or brightness. driver_cv logged `Set LED brightness … -> 75` once.

**The Frame controller LED period of 33.33 ms is the same as the Touch Plus default of 33,333 µs (property `0x28`).** Mapping the schedule onto the Touch Plus therefore needs only a phase: convert `start` into Pulsar beacon time and set the LED `delay`, or use `timestamp_adjust`.

## Where XRService gets controller data

The vrserver log after the controller connects:

```
Connected to controller data block queue: /xrservice/controller/data
Connected to controller event block queue: /xrservice/controller/event
Connected to controller pose block queue: /xrservice/controller_4/pose
```

XRService then logs `Processed controller config for controller 4`, `Received first IMU sample`, `Trying to track first LED frame`, and `[ContrLedsStats 4]` per-LED statistics over 18 LEDs. **XRService does the LED detection and pose solve itself.** It gets the controller config (model), IMU samples and LED schedule from driver_cv through those block queues, not from Roy. It also keeps an IMU calibration history in `~/.config/openvr/config/cv/xrservice/controllerCalibration/controllerFromImuHistory/<serial>.json`.

This gives two places to integrate:

1. **Emulate at the Roy SPI level** (the original plan). Roy's RAM program speaks the protocol above and driver_cv does everything else. This needs the full message set, including timesync and the device-JSON path.
2. **Feed XRService's block queues directly** from the `nice_touch` driver or service. This sends a controller config with the Touch Plus model, IMU samples and LED frame times. It skips Roy SPI emulation and still uses XRService's built-in tracker. It needs the queue format, which can be found in `driver_cv.so` or `XRService`.

## Next

- Decode `1e` (IMU) against the vrserver log line `first IMU sample` and XRService's `accel/gyr` line.
- Decode the timesync messages (`2c`, `2d`, the GPIO line `nrf_time_sync`) and the meaning of `a`, `b` and `c` in `64`.
- Find the format of the `/xrservice/controller/*` block queues. Choosing between options 1 and 2 depends on how hard each one is.

## Can a Roy controller present as a Touch? (checked 2026-12-04)

No. driver_cv does not take this from the device JSON.

- Editing the cached `roy/<serial>.json` does nothing. On connect, driver_cv downloads the JSON from the controller again and overwrites the cache (`Tracked device config saved to …`).
- When the controller activates (around `0x96528`, after "Initializing controller inputs"), driver_cv writes the input profile as the constant `{frame_controller}/input/frame_controller_profile.json`. It then creates Frame input paths by name: `/input/a/click`, `/input/b/click`, and so on.
- The render model (`0x98094`–`0x980b0`) is `{frame_controller}frame_controller_left` or `…_right`, picked only by role.
- The `Overriding input_profile` strings belong to the Lighthouse/HMD path (`0xac1b4`: Knuckles, Index, `frame_hmd`), not the Roy controller.

So with Roy emulation, the SteamVR device is always a Frame controller. A Touch-looking device has to come from our own `nice_touch` driver, using the pose that XRService publishes or tracking fed to it some other way.
