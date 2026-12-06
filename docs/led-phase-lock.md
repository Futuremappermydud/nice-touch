# Touch Plus LED phase lock (step 3)

Goal: fire the Touch Plus IR LEDs (19 µs pulses, period 33,333 µs) inside XRService's controller-camera exposure (37.2 µs every 1/30 s).

## Pieces (all working)

| Piece | Where | Result |
| --- | --- | --- |
| Exposure times | `steamvr/src/exposure_tap.cpp` wraps driver_cv's `onAddFutureControllerCameraExposureTimings` vtable slot (driver_cv.so+`0x4b3de8` → `0xd5808`, checked before patching) and writes `/dev/shm/nice-touch-exposure` | `(start, end)` in `CLOCK_MONOTONIC_RAW`, 37.2 µs long, exactly 1/30 s apart, delivered about 8 ms after the exposure. Stops while the headset is off (cameras paused) |
| Host ↔ Roy clock | `service/phase_lock.py` `SyncLine`/`TimeSync` borrows vrserver's `nrf_time_sync` handle (gpiochip9 line 11 = Roy **P0.26**) with `pidfd_getfd` and raises it between two raw-clock reads; `roy/host.c` `time_sync_poll` captures the edge with GPIOTE → PPI → TIMER1 and relates it to the DWT beacon schedule | Fit residual 0.4–0.7 µs; Roy's beacon clock runs about −36 ppm against the host |
| Phase control | `service/phase_lock.py` `PhaseLock` sets the beacon `timestamp_adjust` target so that the LED pulse centre (d = −9 µs mod 33,333 in controller time; d is the centre, and the start is d − ontime/2, Elk `0x156f6`) lands on the exposure centre, plus a trim from `/dev/shm/nice-touch-right-phase` | Updates at 10 Hz |
| Slew | `roy/host.c` `ADJUST_SLEW_PER_BEACON` (10 µs per beacon) | See below |

## The controller's time translator (Elk)

- `pulsar_ll_device.c` calls `beacon_time_handler` (`ctx+0x1d0` = `0x256ad`) on every received beacon. It passes the 48-bit beacon timestamp and a `TIMER1` capture.
- `0x256ac` feeds translator `0x200052c8` through `time_translator.c` `0x25580`. The translator accepts its first sample unconditionally. After that it **rejects** a timestamp lower than the last accepted one, and **rejects** any sample whose delta differs from the local delta by more than **50 µs + 50 ppm** of elapsed time. Rejected samples don't move the reference. Each accepted sample sets `offset = remote − local` exactly.
- The LED thread (`irled_manager.c`, `0x1554c`) waits until `0x256dc` reports system time valid: sync state `0x200052b4 == 2` and a translator with at least one accepted sample. It then arms synctrig with the default `{33333, 19, −9}` (LEDs on; on-time 0 means off, and with a period < 1000 µs that busy-loops the thread), and applies new configs from a queue. `0x234a8` is only the thread-stop check.
- Consequence: a jump of J µs in beacon time is ignored for about J/50 seconds. The first live sweep was invalid because the lock jumped by about 10 ms. Roy now slews instead.

## Live results (2026-12-04, headset worn, controller in view)

- A sweep with trims from −450 to +450 µs in 15 µs steps (`python3 -m tracking.led_phase_sweep`) gave **no XRService pose** at any trim (`/xrservice/controller_1/pose` stayed at `t = -1`).
- XRService logged `Couldn't find any neighbor for pair/index` at about 250/s throughout, independent of the trim. It logs this as soon as controller-frame processing starts, even with the headset idle, so it is not evidence of our LEDs.

## The LEDs never fire (checked 2026-12-04)

The user checked with IR cameras: the Touch Plus LEDs never light while Roy hosts it. So the phase sweep could not have worked, and the blocker is upstream of the phase.

What Elk needs before it pulses:

- **Mode.** The `irled` thread (index 4; module table entry `0x33388`, thread `0x1554d`) runs only in thread-group modes `active_connected` (5), `factory_mode` (9) and `emc_test_mode` (10). The mode table is at `0x328c8`, and the switch at `0x2ad10` logs `THDG "%s -> %s"`. The controller log shows `active_seek -> active_connected`, so the thread should be running.
- **System time.** The thread acquires system time (`0x2172c`, refcounted; release at `0x21894`). It then waits in `0x2b924` until `0x256dc` reports it valid: sync state `0x200052b4 == 2` and translator `0x200052c8` with at least one accepted beacon. After that it arms synctrig with the default `{33333, 19, −9}` (LEDs on; on-time 0 means off, and with a period < 1000 µs that busy-loops the thread) immediately, with no config message needed (`0x15660`).
- **Beacon time path.** Boot (`0x1a69e`) sets `TIMER1` to 1 MHz and resets both translators. A radio address match in RX captures `TIMER1` (`0x25444`, sets `0x2000699c`). `beacon_time_handler` (`ctx+0x1d0`) feeds the translator. On paper our beacons satisfy all of this.
- After connecting, the controller logs nothing about the LEDs or system time. The only error is **`{WRLS}: Failed to receive ready signal from host`** (Elk `0x17cfa`). The wireless thread waits at startup for a "ready signal" (wireless event bit 5, handled near `0x183b0`) and then carries on. The Quest also sends a "constellation cadence [P, D]" (SyncBoss) and waits for an ack. Roy sends no downlink, so neither happens.

Tool: `python3 -m roy.controller_log [--restart]` prints the controller's own log (notification 26). Roy now keeps every chunk in a ring at mailbox `0x3a80`. Chunk decoding is approximate: byte 0 is a flag or sequence byte, and some chunks repeat.

## Not yet verified

- Why system time never becomes valid, or whether something else gates the LEDs. The leading suspects are the missing host "ready signal" and the constellation-cadence downlink.
- That the unknown constant (controller time vs beacon timestamp, plus capture latencies) lies within ±450 µs.
- That XRService can bootstrap our 8-LED model at all.
- The fastest way to settle the first two is a camera-level check of the controller-exposure frames: diagnostic only, as with qtap.

`timestamp_adjust` is an int32 that grows by about 36 µs/s to follow the host clock, so it overflows after about 16 hours. Widen it before relying on long sessions.

## Downlink: Pulsar register reads and writes (reversed from SyncBoss and Elk)

Host side is SyncBoss `pulsar_tl_host.c` (write 0x19fd0, read 0x1a088, beacon fill 0x19acc) and
`pulsar_cl_host.c` (0x1cf30). Controller side is Elk CL 0x23f26 → TL 0x2369c → dispatchers.

Beacon connection-layer payload (after the 6-byte timestamp, Roy `p[17]` onward):

| byte | meaning |
|---|---|
| 0 | destination slot mask (`1 << slot`); 0 = broadcast (Elk 0x1b535 ignores it) |
| 1 | uplink ack mask |
| 2 | TL header 0: register (endpoint) |
| 3 | TL header 1: bits 0-3 sequence, bit 4 = read (0 = write); bit 6 is used on replies |
| 4.. | data, at most 32 bytes (TL_HOST_MAX_PAYLOAD_LEN; CL max 36) |

- Writes (bit 4 = 0) go to Elk 0x28178 (TL callback +0x2c), reads (bit 4 = 1) to 0x2629c (+0x30).
- The controller drops a frame whose register, sequence and bit 4 all match the previous
  one (counter 0x200073c8+0x14), so a frame may be repeated over several beacons.
- Register 0x2a is the PER-test endpoint (0x23520), not a handshake.
- **Register 0x28 = IR LED config** `{u32 period_us, u32 ontime_us, i32 d}`. Write: on-time is
  clamped to the max on-time (75), then 0x1fb98 checks ontime <= max, ontime <= period,
  period <= 500000, stores it at 0x200069f8 and logs `IRLD` "IR LED configured: p=…". If the check fails it logs
  "IR LED configuration rejected". Read (0x2661c) returns the same 12 bytes.
- SyncBoss "Sending constellation cadence [P, D]" is host-interface packet type 0x6a to the
  headset SoC over SPI (0x23e24, `host_interface.c`). It is not sent to the controller.

### What this means for the dark LEDs

The irled manager init (0x16e68) already stores the default config (33333 / 19 / -9) at
0x200069f8, so the LEDs do not need a host write to start. The LED thread (0x1554c) waits for
HFXO, acquires system time, then **blocks with no timeout** in 0x2b924 until the time translator
is valid, which needs Elk's beacon time handler 0x256ac to accept beacon timestamps. So either
the translator never becomes valid, or the LEDs pulse 19 µs outside every exposure. A
register read/write over the downlink tells these apart:
`python3 -m roy.controller_register read 0x28` and `led 33333 19 -9` (then look for the IRLD line in
`roy.controller_log`). Roy captures uplink TL frames into `tl[]` (mailbox 0x42d4) for the replies.

### Host init and heartbeat (libsyncboss.so)

The SyncBoss firmware sends nothing to the controller on its own except pairing (ECDH). Every
register access comes from the OS through `pulsar_reg_work_enqueue` / the synchronous
write 0x67f24 and read 0x670fc in libsyncboss.so. Enumeration on connect
(`pulsar_input_cache.c`), in order:

1. write 0x20 [0] (select primary MCU); read 0x24, 0x25 (app versions)
2. write 0x20 [1] and [0] around the secondary-MCU version reads
3. read 0x32, 0x31 (imu_config), 0x03 (imu_info), 0x02 (assembly_sn), 0x01 (pcb_sn),
   0x2f (device_desc), 0x0a (battery_info), 0x54 (assert info), 0xb6 (dual imu config)
4. **write 0x09 [0]: "data ready signal"**. Elk's write handler (0x28368) sets the wireless
   thread flag 0x20, the flag behind "{WRLS}: Failed to receive ready signal from host"
   (only waited for 100 ms at wireless-thread start; it logs "unexpected" if it arrives later)
5. write 0xa1 [0] (unless a cache flag is set): Elk posts flag 0x40 to the haptics thread
6. "Cache populated for device"

IR LEDs: `pulsar_manager` (0x5c0b0, job 0x5aab0) writes **0x28 {period, ontime, delay}**
to each enumerated controller of type 3 that supports it. Period and delay come from the camera
cadence (`pulsar_manager_set_led_period_delay_us`); on-time is per device (default 19). The OS
may only change the on-time (`syncboss_input_set_led_ontime_us`). The controller reports
its config back in a notification, and `controller_process_irled_config_ntf_data` logs
"Shutter / IRLED mismatch" when it differs.

Optional: write 0x49 (32 bytes) state timeouts (`pulsar_manager_set_state_timeout`).

**No register heartbeat.** No periodic register writes were found. Liveness is the
link layer: beacons plus the uplink ack mask. The controller drops the link after
`PULSAR_DEVICE_MISSED_BEACONS_BEFORE_DC` missed beacons.

`python3 -m roy.controller_register init` replays steps 4–5 plus the 0x28 write, then reads 0x28 back.
