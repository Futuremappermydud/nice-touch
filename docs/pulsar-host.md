# Pulsar host and controller input

The Frame can act as the Pulsar host for a bonded Touch Plus controller. Roy sends beacons, accepts the controller's connection request, and decrypts its uplink. The host then decodes buttons, touches, trigger, grip, thumbstick, and battery state. A right controller bonded with [`roy/pair.py`](../roy/pair.py) stayed connected for 150 seconds. During that run, 98.7 percent of beacon intervals carried an authenticated uplink, with no MIC failures.

The layouts below come from the Touch Plus application firmware (`elk-app.bin` from `/odm/firmware/ruby_archive.bin`, loaded at `0x14000`), the Quest SyncBoss host firmware (`syncboss-app.bin`, loaded at `0x1000`), and the Quest's notification decoder in `/odm/lib64/libsyncboss.so`. `unwind-elk-app.bin` and `syncboss-unwind.bin` contain `.debug_frame` sections that give function boundaries for both firmware images.

## Run on the Frame

Use a confirmed bond from the pairing tool. Run from the checkout as `steamos`, then wake the controller with any button.

```bash
bash roy/with-radio.sh python3 -m roy.host ~/.local/state/nice-touch/right-touch-plus.bond.json --watch --duration 60
```

The command prints the decoded controller state whenever it changes, followed by link statistics every five seconds. `--imu` also prints the latest raw IMU sample. `--verbose` prints uplinks that Roy could not authenticate. As with pairing, `with-radio.sh` stops SteamVR for the run and restores it afterward. Roy returns to the stock image if the host stops refreshing its keepalive for three seconds.

## Radio

| Setting | Value |
| --- | --- |
| Mode | Nordic 2 Mbit, fast ramp-up, no whitening |
| Packet | `S0` 1 byte, 8-bit length, `S1` included in RAM with zero bits on air, maximum length 130 |
| Address | 4-byte base equal to the bonded host ID, big-endian. Beacons use prefix `0xF0`. A device in slot `n` transmits with prefix `n + 1` |
| CRC | 3 bytes over the address, polynomial `0x108421`, initial value `0xFFFFFF` |
| Channels | 37 logical channels at 2404–2478 MHz, skipping 2426 MHz. This is the BLE data-channel plan |
| Seek channels | Logical 0, 17, and 36, each dwelled for 75 ms (Elk `0x22db8`) |
| Hopping | BLE channel selection algorithm 1. Hop = `(host_id & 0xFF) % 11 + 5`. Each beacon carries its unmapped channel (Elk `0x23fcc`, `0x24814`) |
| Beacon period | 2000 µs. The controller opens its window about 6 µs early and closes it 252 µs late, so beacons may be late but not early (Elk `0x240b4`) |

## Beacon

Every beacon has `S0 = 4` and a length of 14 plus the connection-layer payload. It must fall between 14 and 50 bytes. The payload is plaintext. SyncBoss builds the same layout at `0x1dbf8`, and the controller parses it at Elk `0x243c4`.

| Offset | Field |
| ---: | --- |
| 0 | Bits 1–2 carry the auxiliary beacon interval. Bits 3–7 carry channel-map bits 0–4 |
| 1–4 | Channel-map bits 5–36. The map must contain at least eight channels and one seek channel |
| 5 | Current unmapped logical channel |
| 6–7 | 16-bit session nonce |
| 8–13 | 48-bit beacon timestamp in microseconds |
| 14+ | Connection-layer payload |

The normal connection-layer payload is a downlink destination mask followed by an uplink acknowledgement mask, both indexed by slot. The controller retransmits a notification until it sees its slot's acknowledgement bit (Elk `0x23f26`, `0x201f0`).

## Connection

1. **Request.** A seeking controller that hears a beacon sends a 25-byte request in slot 0. It transmits 2350 µs after that beacon, on the next beacon's channel, and uses a UUID-derived backoff (Elk `0x23e24`, `0x22934`). The request contains `00 11`, then the 8-byte device UUID, 4-byte device type, requested slot count, 8-byte device nonce, TX power, and one signed byte. In `0x11`, the high bits give connection-layer version 2 and the low three bits give request type 1.
2. **Accept.** The host answers in the beacon payload with `01`, the acknowledgement mask, `0x12`, the same UUID, the assigned slot, a flag that selects the device nonce, and the slot count (SyncBoss `0x1d038`, Elk `0x23d58`). A third byte of `0x13` rejects the request.
3. **Connected.** The controller transmits in its slot at 575, 875, 1175, or 1475 µs after each beacon for slots 1–4. The payload is `[slot][transport header 2 bytes][notification chunks]` (Elk `0x23f86`, `0x238a4`).

## Encryption

Uplinks use the nRF CCM peripheral. The MIC is 4 bytes and the associated data is `S0 & 0xE3`, which is zero. The nonce is the 39-bit packet counter and direction bit, as five little-endian bytes, followed by an 8-byte IV (Elk `0x23c5c`, `0x241c4`).

| Packet | Key | Counter | IV |
| --- | --- | --- | --- |
| Connection request | Network key | 0 | Timestamp of the beacon interval that carries the request, OR'd with the session nonce shifted left 48 |
| Data without the device-nonce flag | Device key | 0 | Current beacon timestamp OR'd with the session nonce shifted left 48 |
| Data with the device-nonce flag | Device key | Per-interval counter reset at connection (Elk link-layer state `+0x1b8`) | Device nonce from the request |

The Frame host clears the device-nonce flag. Each uplink is then bound to its beacon timestamp, and Roy can decrypt it without tracking a counter. The bond's network key is the same 16-byte key written during pairing. The device key is the first 16 bytes of the X25519 shared secret (Elk `0x18a10`).

## Notifications

Each chunk starts with two bytes. The first holds ID bits 0–4 and length bits 0–2. The second has bit 7 set and holds length bits 3–5 in bits 0–2 and ID bit 5 in bit 3 (Elk `0x2037e`). The controller exposes 46 notification IDs in `ntf_db` at Elk `0x2eaa4`. The input IDs are filled from the input-MCU frame at Elk `0x1784c`–`0x17ac4`, and SyncBoss decodes them at `libsyncboss.so` `0x5886c`.

| ID | Size | Meaning |
| ---: | ---: | --- |
| 0 | 1 | Battery percent |
| 1 | 18 | IMU sample: 48-bit µs timestamp, accelerometer in milli-g, gyroscope at 1/8.192 °/s per count. Sent every 1980 µs. See [the SteamVR driver](steamvr-driver.md#imu) |
| 28 | 14 | IMU sample from newer controller firmware, sent instead of ID 1: the low 16 bits of the µs timestamp, then the same accelerometer and gyroscope values. Reported in [issue #4](https://github.com/Futuremappermydud/nice-touch/issues/4); the firmware and `libsyncboss.so` examined here predate it |
| 2 | 4 | Thumbstick X and Y as signed 16-bit values, divided by 32767 or 32768 |
| 3 | 3 | Trigger and grip as two 12-bit values. SyncBoss reports `raw / 4095`, which is 1.0 at rest. The Frame tool reports `1 - raw / 4095` |
| 4 | 1 | Buttons. Bit 0 is A or X, bit 1 is B or Y, bit 2 is the thumbstick click, and bit 3 is the system button |
| 9 | 4 | Touch bits: A or X 0, B or Y 1, thumbstick 2, thumbrest 3, trigger 4, second trigger pad 10. Proximity bits: A or X 5, B or Y 6, thumbstick 7, trigger 8, thumbrest 9, second trigger pad 11 |
| 8 | 10 | Five raw input-MCU readings, including the trigger and grip sensors and two thumbstick channels |
| 23 | 8 | Packed precision-touch reading |
| 26 | 4 | Controller log text, three characters per chunk |

The live test confirmed all four buttons, both analog axes at full travel, the thumbstick in four directions, and the A, B, thumbstick, trigger, and second trigger pad touch bits. The second trigger pad follows the middle finger on the grip. The thumbrest bits come from SyncBoss and appeared only briefly in testing.

## Implementation

[`roy/host.cpp`](../roy/host.cpp) runs in Roy's RAM. It transmits beacons on a 2000 µs schedule from the DWT cycle counter, listens until 150 µs before the next beacon, and decrypts slot uplinks with Roy's CCM peripheral. It acknowledges only uplinks that pass the MIC. It keeps the latest value of each notification, a ring of raw IMU samples, and an orientation estimate, and it ends each beacon interval by writing a compact frame. Connection requests go to a packet ring that the host drains. [`app/radio.cpp`](../app/radio.cpp) loads the program over SWD, answers connection requests, and reads frames. The standalone radio diagnostic uses [`roy/host.py`](../roy/host.py). [`pulsar/link.py`](../pulsar/link.py) holds the packet and CCM codec, and [`pulsar/touch_input.py`](../pulsar/touch_input.py) turns notifications into controller state.

The host runs alongside SteamVR. `roy.host --record FILE` also drains the raw IMU ring, which slows polling. See [the SteamVR driver](steamvr-driver.md) for the service that publishes frames to SteamVR.

## Two Touch Plus controllers

The radio diagnostic accepts a second confirmed bond on the same Pulsar network.
Pair the second controller with a new bond path and reuse the first bond's host
ID and network key. Each controller keeps its own device key.

```bash
bash roy/with-radio.sh ./build/nice-touch-pair SECOND_CONTROLLER_ID \
    --bond second.bond.json --share-host first.bond.json --timeout 45
bash roy/with-radio.sh python3 -m roy.host first.bond.json \
    --second-bond second.bond.json --watch --duration 60
```

The host assigns slots 1 and 3 and keeps each controller's inputs, IMU history,
orientation filter, and radio counters separate. The diagnostic reads both
streams over SWD and labels their output. The [SteamVR service](steamvr-driver.md)
also publishes both when the left bond is present.

## Sharing Roy with Frame controllers

The stock log in `quest-extract/frame/spi/vrserver.txt` records Valve's Roy
firmware setting a connected Frame controller's LLPM interval to 2000 µs. The
stock firmware image contains SoftDevice Controller and MPSL strings. Our
Pulsar program takes over Roy's RADIO peripheral from about 40 µs before the
beacon until its receive loop ends, up to 1850 µs after the beacon. That leaves
only about 110 µs of guaranteed slack per 2 ms interval before accounting for
radio switching and frame publication. The SPI capture shows message delivery
to the host and cannot establish the start and end of BLE radio events.

A same-Roy prototype needs a firmware build that keeps Valve's BLE link and
SPI behavior and lets Pulsar request radio windows through an arbiter such as
MPSL. The presence of MPSL in the stock image does not establish that the
flashed build exposes a callable radio timeslot interface.

### Quest radio windows measured on the Frame

`roy.host --radio-timing` reports the approximate packet start and end for
each receive slot. Roy reads its cycle counter after RX finishes and subtracts
the packet airtime to estimate the start. The estimates include radio shutdown
and software polling latency.

Two 10-second runs with both Touch Plus controllers connected measured
these ranges relative to the beacon. The table combines the minima and maxima
from both runs.

| Packet | Slot | Approximate start to end | Largest payload |
| --- | ---: | ---: | ---: |
| Connection request | 0 | 363–531 µs | 29 bytes |
| Right Touch Plus | 1 | 587–876 µs | 59 bytes |
| Left Touch Plus | 3 | 1187–1475 µs | 59 bytes |

The second run restricted RX to 280–940 and 1100–1540 µs. Both controllers
authenticated and streamed IMU samples in both runs. In the last five seconds,
continuous RX received about 99% of beacon intervals on the right and 90% on
the left, compared with 99% and 88% with the restricted windows. These were
short runs in one setup. The windows leave nominal gaps of 160 µs between RX
windows and 420 µs before the next beacon's TX ramp. A real arbiter must also
budget radio switching and any work needed before BLE can take over.

```bash
bash roy/with-radio.sh python3 -m roy.host     ~/.local/state/nice-touch/right-touch-plus.bond.json     --second-bond ~/.local/state/nice-touch/left-touch-plus.bond.json     --duration 10 --radio-timing --rx-window 280:940 --rx-window 1100:1540
```

By default the diagnostic and SteamVR service still use continuous receive.
The windowed diagnostic runs on the Pulsar firmware alone.

### Remaining Frame measurements

1. Use a separate radio that can capture the Frame controllers' LLPM traffic
   to measure both stock BLE links in a common timebase. Neither the Frame nor
   the development Mac had an attached sniffer during the Quest measurements.
   The capture needs event timing and duration, including under controller
   movement and reconnect.
2. Compare the native airtime with the measured Pulsar gaps before implementing
   radio arbitration. Check whether moving the BLE connection offsets or
   splitting the Pulsar windows further can avoid missed events.
3. Validate native SPI input and LED scheduling throughout a four-controller
   session. For Quest optical tracking, join the native XRService event and
   IMU queues and read poses under separate controller IDs.

The Frame also exposes a separate Qualcomm Bluetooth adapter through
`hci_uart_qca`. Linux reports the standard HCI interface. There is no
evidence in this checkout that it can host Valve's LLPM or send the raw Nordic
2 Mbit Pulsar packets. A separate programmable radio running the existing
Pulsar link remains a possible route if sharing Roy misses either deadline.

### Trying the Frame's separate Bluetooth adapter

The stock Roy firmware discovers primary service
`75c276c3-8f97-20bc-a143-b354244886d4` and characteristic
`d3d46a35-4394-e9aa-5a43-e7921120aaed` before subscribing. The UUIDs
come from its GATT discovery state machine at flash addresses
`0x1b5a2` and `0x1b5f4`. Both UUIDs also appear in the controller update
image. The stock log records device info and IMU data before the left link
successfully switches to a 2 ms interval. That makes standard BLE worth
trying for data even if the separate adapter cannot negotiate LLPM.

The controller image has a `Starting direct adverts to` log and tracks a
paired central. A scan on the Frame's Qualcomm adapter found nearby BLE
devices but neither saved Frame controller address. Standard ATT connection
attempts timed out while Roy continued to run Pulsar.

[The native BLE probe](../tracking/frame_ble_probe.py) can try both controller
addresses together from the Frame and only reports success if both produce
Valve GATT notifications. Pass the adapter's public address and the controllers'
static random addresses. The probe does not create bonds. For an initial
connection, get a scan result while the target controller is advertising in
pairing mode. If discovery or the subscription fails after the BLE link comes up, inspect
the ATT error before attempting a bond or Valve pairing exchange.

### Directed advertisements sampled during Pulsar traffic

The `--scan-ble MAC` diagnostic listens on the three BLE primary advertising
channels in rotation after the final Pulsar receive window. It accepts up to
two controller addresses and only keeps per-controller counters and the
latest directed destination. Use it with RX windows ending by 1550 µs.
It does not transmit BLE packets.

In a 12-second run while both Quest links were streaming, Roy decoded
132 CRC-valid BLE packets. The left Frame controller accounted for 76 directed
advertisements, all observed under its saved advertiser address. The last
packet targeted Roy's static random Bluetooth identity. The scan saw no
advertisements from the right Frame controller in that run. This demonstrates
Pulsar and passive BLE sampling on the same physical radio, and establishes
why a standard scan on the Qualcomm adapter's normal identity did not see the
left controller. It does not measure active BLE connection airtime.

```bash
bash roy/with-radio.sh python3 -m roy.host \
    ~/.local/state/nice-touch/right-touch-plus.bond.json \
    --second-bond ~/.local/state/nice-touch/left-touch-plus.bond.json \
    --duration 12 --radio-timing --rx-window 280:940 --rx-window 1100:1540 \
    --scan-ble LEFT_BLE_ADDRESS --scan-ble RIGHT_BLE_ADDRESS
```

### Four live links using the two radios built into the Frame

The Qualcomm adapter accepted the two Frame controllers after taking Roy's
static random BLE identity with BR/EDR and BLE privacy temporarily disabled.
With privacy active, Linux used resolvable random addressing during the scan
and the directed advertisements did not lead to a link. No new controller bond
was needed. Both native links delivered around 33 Valve notifications per second
over standard BLE while the two Quest controllers streamed through Roy.

The receiver serializes BLE connection attempts and keeps each established
link open. Use `--duration 0 --report-interval 5` to continue receiving and
reconnect if a controller sleeps. Run it through
[`tracking/with_frame_ble_identity.sh`](../tracking/with_frame_ble_identity.sh)
as root. The wrapper requires an idle, otherwise normally configured adapter,
runs the receiver as the selected regular user, and restores the adapter's
original identity settings when the receiver stops. Keep the stock Roy BLE
firmware offline while the Qualcomm adapter uses its identity.

On the development Frame, the transient `nice-touch-frame-ble.service`
runs the receiver until stopped or rebooted. Inspect the notification counts
with `journalctl -fu nice-touch-frame-ble.service`. Use
`sudo systemctl stop nice-touch-frame-ble.service` to return the Qualcomm
adapter to its normal settings before switching Roy back to its stock firmware.

Only the Quest devices are published by the SteamVR driver in this
configuration. The Frame receiver counts transport notifications, and wiring
their data into SteamVR is a separate step.

The Qualcomm links initially delivered about 33 notifications per second.
A standard BLE connection update set both links to **7.5 ms**, with zero
peripheral latency. HCI reported successful updates for both handles. A
subsequent five-second trace carried one 22-byte IMU record in each notification:
656 records on one link and 665 on the other. This is about 131–133 IMU
samples per second per controller, compared with roughly 220 in the stock
Roy SPI capture.

`nice-touch-frame-ble-fast.service` watches the receiver for new subscriptions
and requests the same 7.5 ms interval after reconnects. The Qualcomm adapter
uses standard BLE. Stock Roy reaches 2 ms through Nordic LLPM, which is not
available through the deployed Qualcomm link. The Quest beacon cadence
remains 2 ms.

### Stock Roy MPSL session capacity

Both installed Valve images contain the MPSL session open and request code.
The [offline firmware audit](../tracking/roy_mpsl_audit.py) checks the known
image hashes and decodes the boot call. The stock image initializes a single
48-byte session record at `0x2001056c`. Its open and request entry points are
`0x10580` and `0x18948`. The beta image also initializes one record. The stock
image has existing callers for session open and request, including a request
for a 1200 µs slot. A Pulsar prototype needs its own record so it can leave
those stock callers in place.

The [RAM bootstrap](../roy/stock_timeslots.py) stops at the stock initialization
call, reserves space using the stock heap-break routine, and resumes the
original call with the larger table. On the Frame, stock startup accepted two
records at `0x2001d090`; a second attach read back the same table. This test
left the flash image intact. The normal boot after a reset goes back to Valve's
single-record table.

This proves that the stock scheduler can be configured with another session
record. It does not yet prove usable radio grants at 2 ms with both native
links active. The next prototype needs to open the second session, count grants
and denials under native controller load, and measure whether those grants can
cover the Pulsar transmit and receive deadlines.
