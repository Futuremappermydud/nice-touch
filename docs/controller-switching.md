# Switching between Frame and Quest controllers

Roy, the Frame's controller radio, runs either Valve's stock firmware (the Steam Frame controllers) or our Pulsar host (the Quest Touch Plus). It can't run both at the same speed ([coexistence handoff](stock-roy-coexistence-handoff.md)). `nice-touch.service` decides which pair gets Roy. The **Nice Touch** app in Steam's app launcher shows the decision and lets you change it.

## Automatic mode

| Roy has | You do | What happens |
| --- | --- | --- |
| Quest Touch Plus | Press a button on a Frame controller | Roy samples the BLE advertising channels between Pulsar frames (`roy/host.cpp` `scan_ble`). A Frame controller that wakes advertises to Roy. Once two of its adverts arrive within 2 s, the service ends the Pulsar session, and Roy resets to the stock firmware and the Frame controller connects. What the Touch Plus are doing doesn't matter. |
| Steam Frame controllers | Pick up a Touch Plus and press a button | The wake probe (below) in Valve's firmware hears it seek. The service switches the Frame controllers off at once and starts the Pulsar host. Measured on 2026-12-09: about 5 s from the first fast seek window until the Touch Plus worked (detection, then 3 s for power-off, the host load and the connection). |
| Steam Frame controllers | **Switch to Quest Touch Plus** in the app | The service switches the connected Frame controllers off at once (below), and takes Roy as soon as they are gone. Measured on 2026-12-08: 2 s from the tap until both Touch Plus were connected. |
| Steam Frame controllers | Turn the Frame controllers off, or let SteamVR switch them off when idle (`power.turnOffControllersTimeout`, 300 s by default) | When no Frame controller has been connected for 3 s, the service starts the Pulsar host. Touch Plus that are seeking connect at once; otherwise press a button. |

### Touch Plus wake probe in the stock firmware

While Roy runs Valve's firmware with Frame links up, the service holds Roy's SWD port and loads [`roy/stock_probe.c`](../roy/stock_probe.c) into its RAM through [`app/wake_radio.cpp`](../app/wake_radio.cpp). The standalone test probe is [`roy/stock_probe.py`](../roy/stock_probe.py). Roy is never halted. The stub opens three MPSL timeslot sessions and repeats them every probe period:

- A (200 µs): a beacon on a seek channel (0, 17 and 36 in turn).
- B, 2000 µs later: a beacon on that channel + hop.
- C (290 µs, starting 4350 µs after A): a receive for the connection request.

SteamVR ships more than one Roy build (`roy_dongle_fw.hex`, and `roy_dongle_fw_beta.hex` when `driver_cv` applies its beta firmware manifest), and each build moves the MPSL calls, `arch_swap`, `_kernel` and the stock heap. So nothing about the build is fixed in the app. [`app/stock_image.h`](../app/stock_image.h) finds the routines by their instructions, with call offsets masked, and reads the RAM addresses from their literal pools. The app tries SteamVR's images and keeps the one whose routines match Roy's flash, because reading all of Roy's flash over the bit-banged SWD takes about 14 s (it falls back to that). The stub is built `-fropi` and loaded at the same offset into the running build's heap, and it gets the MPSL entry points from the state block. `make check` runs the finder on any images in `quest-extract/`.

The beacons carry the bonded host's address and a timestamp on MPSL's µs timeline. A CRC-valid packet on the request address is copied out, and the service decrypts it (`legacy_iv` of the second interval's timestamp) to get the controller ID. B and C steer to their offsets from A's latest start. Every RADIO register the stub touches is saved at the start of a slot and restored at the end. The sessions end on their own 3 s after the service stops sending keepalives. With no Frame link up, Valve's firmware scans almost all the time and blocks the slots, so the probe runs only next to live links. It re-requests on SESSION_IDLE, and the service reloads it if its cycle counter stalls.

Cost to the Frame links, measured with both connected (packets received per second, both links): 24 ms period, 12.8% fewer; 48 ms, 6.4%; 96 ms, 2.6%. So the probe runs only when someone wearing the headset has put the Frame controllers down. It uses the largest speed and spin over the last second of the Frame controllers and of the headset, from SteamVR poses via [`app/vr.cpp`](../app/vr.cpp), `IVRSystem_026` slot 12:

| Frame pair | Headset | Probe |
| --- | --- | --- |
| Resting (< 0.015 m/s, < 0.06 rad/s) for 3 s | moving (not resting) | every 12 ms; one fast gap switches |
| Resting for under 3 s | moving | every 50 ms |
| Held, moving, or untracked in the last second | any | paused: the slots stay (once a second) but the radio is left alone |
| any | resting or untracked (not worn) | paused |

Earlier versions probed while the Frame controllers were in use: every 24 ms held still, every 50 ms moving slowly. They also counted an untracked controller as resting, so a moment of lost tracking sent the probe to 12 ms, which cost the links about a quarter of their packets. Frame controllers then dropped and tracked badly in automatic mode ([issue #6](https://github.com/Futuremappermydud/nice-touch/issues/6)). Measured on 2026-12-13: a worn headset's quietest second was 0.036 m/s and 0.22 rad/s, and one lying unworn reads as untracked.

Telling a pick-up from leftover seeking (`TouchWake` in `app/modes.cpp`, measured 2026-12-09):

- A seeking Touch Plus listens in windows (requests ≤ 0.6 s apart). One that is moving, held or just picked up opens a window every ~1.2 s. One lying still opens one every ~4.2 s (often heard every 8.4 s), for 10+ minutes. Pressing buttons on a slow-seeking one switched it to 1.1 s gaps at once.
- Every Touch Plus starts disarmed. It arms after 30 s of listening with no gap ≤ 2 s (at least 3 windows heard), or after 10 s of silence. A controller connected when Roy left the Quest pair needs 60 s of silence instead: once a leftover controller was quiet for a while, then showed 4.3, 8.5 and 9.6 s gaps, then fast ones.
- An armed Touch Plus with two gaps of 0.7–2 s within 5 s has woken.
- While the probe runs at 12 ms (the Frame pair has rested for 3 s), and Roy went to it at least 15 s ago, any Touch Plus with one gap of 0.8–1.6 s wins, armed or not. Slow seeking never showed such a gap. This covers holding a Touch Plus when you put the Frame controllers down. A wrong guess costs little, because picking up a Frame controller switches back.
- `/dev/shm/nice-touch-probe.log` lists every request heard since the probe last started.

Approaches tried and dropped:

- **Frame wake ignored while a Touch Plus was in use.** This was meant to keep a bumped Frame controller on a table from taking Roy. It also blocked deliberate wakes while you held a Touch Plus.
- **Handing over once the Frame pair had lain still for a few seconds**, using motion from the driver's device report. You wanted the pair you're not using to decide, not the idleness of the active one.

### Touch Plus wake probe: what a seeking Touch Plus needs (measured 2026-12-08)

`roy/host.cpp` has a probe mode (mailbox `probe_period`, `probe_burst` at 0x4b04) that sends only sparse beacon bursts, the first on a seek channel. [`tracking/touch_wake_probe.py`](../tracking/touch_wake_probe.py) runs patterns and logs connection requests without accepting them (stop `nice-touch.service` first).

- A seeking Touch Plus listens in bursts: windows of about 0.5 s every ~1.2 s while it moves or was just used, every ~4.2 s while it lies still (more in the section above). Any detection, even by the full host, waits for the next window.
- It answers only after **two consecutive beacons** (2000 µs apart, the second on the first's channel + hop). One beacon every 4 ms works, but single beacons every 12, 24 or 50 ms almost never do.
- The request comes in the interval after the second beacon, on the next hop channel, ending 531 µs after that interval's beacon time (so starting at about +350 µs).
- Two-beacon bursts every 24 ms got an answer in nearly every listen window. Every 50 ms got most windows, every 76 ms a few, and every 150 ms rarely. The bursts rotate over seek channels 0, 17 and 36, and the Touch Plus dwells 75 ms on each, so a 24 ms period puts one burst in every dwell.

So a probe in the stock firmware needs three short radio slots per burst: a beacon at T, a beacon at T+2000 µs, and a receive window at about T+4300 to T+4600 µs. That's about 25 times a second.

### Switching the Frame controllers off directly

SteamVR has no public call to switch a controller off. Its own "Turn off controller" item uses the hidden client interface `IVRControlPanel_006`. That interface's method 12 sends vrserver a `PowerOffTrackedDevice` message (id 0x70) for one device index, which vrserver logs as `PowerOffTrackedDevice for N`. [`app/vr.cpp`](../app/vr.cpp) loads `vrclient.so`, joins SteamVR as a background app, and calls that method for the Frame controllers' device indices from the driver's report. The method was found by reverse engineering vrclient.so (SteamVR build of 2026-11-25). The module checks the code before calling it: slot 12 must be a `this`-adjusting thunk to a function that loads message id 0x70. If a SteamVR update moves it, nothing is called. The service then falls back to setting SteamVR's power-off timeout to 5 s until the controllers drop. It saves your own value in `~/.local/state/nice-touch/power-restore.json` and puts it back afterwards, also after a crash.

Some details:
- After Roy returns to the stock firmware, the service gives the Frame controllers 15 s to connect before it considers taking Roy back.
- A Frame controller that has just lost Roy keeps advertising for a while. Its adverts count as a wake only after it has been quiet for 4 s.
- Waking is only watched for Frame controllers the service knows. It learns their serials from vrserver's log of Roy's pairing table and from the driver's device report. It keeps them in `~/.local/state/nice-touch/frame-controllers.json`. A serial is the controller's BLE address in air byte order.
- The service needs the driver's device report (`/dev/shm/nice-touch-devices.json`, written by `steamvr/src/driver.cpp` twice a second) before it takes Roy in automatic mode. Without the report it can't tell whether a Frame controller is connected, so it leaves Roy alone.
- While it scans, the Pulsar host receives only in 280–940 µs and 1100–1540 µs after each beacon. The [radio window measurements](pulsar-host.md#quest-radio-windows-measured-on-the-frame) put the left Touch Plus at about 88% of intervals, against 90% with continuous receive.

The policy lives in [`app/modes.cpp`](../app/modes.cpp), with native tests run by `make check`.

## Fixed modes

**Steam Frame** keeps Roy on the stock firmware. **Quest Touch Plus** keeps Roy on the Pulsar host, and Frame wake-ups are ignored. The mode is saved in `~/.config/nice-touch/settings.json`.

## XRService queues

driver_cv drops its first Frame controller if `/xrservice/controller/data` and `/event` already exist ([handoff](stock-roy-coexistence-handoff.md#bug-found-outside-the-radio-work-right-frame-controller-missing)). With switching, the Quest controllers often come first. So the driver patches `IVRBlockQueue_005::Create` in vrserver's shared vtable (`steamvr/src/queue_share.cpp`). For those two paths, "already exists" becomes a Connect, and driver_cv joins the queues XRService already reads. The SteamVR setting `driver_nice_touch.shareControllerQueues` (default `true`) turns it off. Verified on 2026-12-08 at 21:41. The Touch Plus had created both queues. The right Frame controller then connected, the hook joined the queues for driver_cv (`/tmp/nice-touch-xrfeed.log`: "already existed; joined it for the caller"), and XRService initialised its controller tracking. The Touch Plus re-registered after the switch back.

## The app

[`ui/app.cpp`](../ui/app.cpp) is a native GTK 4 app. `install.sh` writes `~/.local/share/applications/nice-touch.desktop` from [`ui/nice-touch.desktop.in`](../ui/nice-touch.desktop.in), and Steam on the Frame lists the entries there in its app launcher, so **Nice Touch** appears next to the other apps. Steam starts it as a window in gamescope (on its X11 display). The entry runs `build/nice-touch` directly, because the Frame hides entries whose program is a shell outside Developer Mode. One copy runs at a time: launching it again raises the open window.

The window is meant for people using the headset, so it shows only what they need: which pair is in use, each hand's connection and battery, a **Switch now** button and a one-line hint on the standby pair, and the switching mode (Automatic, Steam Frame only, Touch Plus only). Problems (service stopped, no driver report in automatic mode, Touch Plus radio errors) appear as one plain-language banner with what to do. Link quality, recent events and the switching reasons stay in `./build/nice-touch-ctl`. It asks the service for its status twice a second over the control socket, and sends the mode and switch commands the same way. It doesn't change Steam itself, so Steam client updates can't break it.

Earlier versions drew the panel inside Steam's own UI by evaluating JavaScript in its `SharedJSContext` over the DevTools port (`nice-touch-ui.service`). `install.sh` disables and removes that unit when it finds it. A copy already running inside Steam stays until Steam restarts.

## Command line

The service listens on `$XDG_RUNTIME_DIR/nice-touch/control.sock` (one JSON request per line; see [`app/control.cpp`](../app/control.cpp)) and writes `$XDG_RUNTIME_DIR/nice-touch/status.json`.

```bash
./build/nice-touch-ctl              # who has Roy, and every controller
./build/nice-touch-ctl auto         # or frame, quest
./build/nice-touch-ctl use quest    # one switch, staying automatic
./build/nice-touch-vr power-off 5   # switch SteamVR device 5 off
```
