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
| 1 | 18 | IMU sample: 32-bit µs timestamp, a zero 16-bit field, accelerometer in milli-g, gyroscope at 1/8.192 °/s per count. Sent every 1980 µs. See [the SteamVR driver](steamvr-driver.md#imu) |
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
