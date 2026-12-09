# Handoff: Frame + Quest controllers on one Roy at 2 ms

Status as of 2026-12-08 18:05 PST (fourth session: MPSL investigation, 17:15–18:05; earlier sessions ended 16:20, 16:45 and 17:15).

**Session 4 verdict (details in "MPSL investigation"):** MPSL's scheduling is now understood exactly, and the stub can place a slot precisely in MPSL's timeline. But measured with packets (CRCOK) instead of radio switch-ons (READY), **the Frame links need their stock reservation**. Shrinking it lets 700 µs slots run every 2 ms, but it costs ~45% of Frame packets and once dropped both links. At stock reservations, the largest slot that fits next to both links is ~490 µs, and Pulsar needs ~1200. The airtime budget leaves ~160 µs per 2 ms for all scheduling margins, and MPSL's fixed margins are larger than that. So four controllers at 2 ms through MPSL timeslots looks infeasible; see "Options" under next steps. Goal: both Frame controllers and both Quest Touch Plus controllers connected and streaming at the same time, at a 2 ms (or shorter) interval.

**Not achieved yet, but the scheduling blocker is fixed (session 3).** `roy/stock_cadence.c` gets a slot **every 2000 µs** next to both Frame links: 502/s, all periodic, 0 blocked, locked to within 40 µs, 1200+ in a row, and **zero Frame events lost** (RADIO READY 999/s; session 4 confirmed it with CRCOK: 451/s with 300 µs slots vs ~460/s without). Two limits remain:
- **Slot length:** it works at 300 µs. At 700 µs or more, Frame events are lost (high priority) or the slots are cancelled (normal priority). Pulsar needs ~1200 µs in one piece. See "Session 3 results" for a design that needs only short slots.
- **Link geometry:** it only works with the two Frame links adjacent (largest gap ≥ ~1150 µs). Re-roll with double reconnects until then.
The Pulsar host has not been ported into timeslots yet. Splitting Pulsar into short bursts (`roy/stock_bursts.c`) does **not** get around the slot-length limit; see "Burst test".

**Main finding of the second session (details in "Session 2 results"):** with Frame links up, MPSL never grants a *normal* (periodic) timeslot request. It blocks 100% of them, at every length from 300 to 1250 µs, at both priorities, with or without the HFXO guarantee, and with connection event extension on or off. With no links, the same stub gets normal slots granted. So the stub's request code is right, and the block comes from how MPSL/SDC treats the LLPM links. *Earliest* slots of up to 1100 µs do fit next to both links without costing a single BLE event, but only one every other period (250/s).

## Approach

Keep Valve's stock Roy firmware. It handles the Frame controllers over Nordic LLPM BLE and talks SPI to `driver_cv`. Inject a RAM program over SWD, without halting the core, that opens its own MPSL timeslot session. Then run the Pulsar beacon/RX inside the granted slots. The alternative, running the Frame controllers on the Qualcomm adapter, tops out at a 7.5 ms BLE interval, so it can't meet the goal.

## Current machine state (important)

- `nice-touch.service` is **disabled** (`systemctl --user disable`). Its unit has `WantedBy=steamvr.service`, so it would otherwise start with every SteamVR restart and take Roy for Pulsar. `mask --runtime` did **not** hold. To restore the Quest-only setup, run `systemctl --user enable --now nice-touch.service`.
- The Qualcomm Frame-BLE transient services (`nice-touch-frame-ble*.service`) are stopped and gone (they were transient). The doc on starting them is `docs/pulsar-host.md` §"Sharing Roy with Frame controllers" and the section before it.
- Roy is running stock firmware. It was reset at 16:51:12, 17:10:08, 17:33:54, 17:38:10, 17:42:42 and 17:56:56 (my crashes, below), plus once by me at 17:24:53 (OpenOCD `reset run`, to clear a stuck connection). It has been patched again since. Still in RAM from the last run (18:03):
  - the burst stub (`roy/stock_bursts.c`), with two sessions open but idle
  - MPSL's session table set to 7 records at `0x2001D0A0`, through MPSL's own `session_count_set`
  - the heap claim at `0x2000DBEC` is 0x1000 (was 0xB00; `claim_heap` accepts both)
  - TIMER2/PPI ch10 back at reset values; the Frame links' MPSL length (`conn+0x34`) at stock (657), because the last runs didn't override it
  - the FPB 2000 µs interval patch
  - event length 300 (`0x20001a10`)

  An OpenOCD `reset run` clears all of it, and so does any vrserver-triggered reset. TIMER2 and PPI channels 8–10 were returned to reset values.
- Both Frame controllers are on and connected. They were powered off at 16:39 with `vrcmd --set-settings-float power.turnOffControllersTimeout 5` (back to `300` straight after; verified) and woken at 16:45. That is the software way to switch them off: driver_cv powers a controller off when it enters standby. They don't sleep when set down: SteamVR powers them off after ~5 min idle (`power.turnOffControllersTimeout` 300 s; seen at 17:03:21 as "entering standby"). So radio runs need nobody holding them, only controllers woken in the last 5 minutes. The user reconnected them at 17:05:58.

## Bug found outside the radio work: right Frame controller missing

Cause: `driver_cv` expects to **create** the shared XRService queues `/xrservice/controller/data` and `/xrservice/controller/event` when its first Frame controller registers.

- If our `nice_touch` driver (`steamvr/src/xr_feed.cpp` `OpenQueue`) created them first, Create returns 1 ("already exists"). That first controller, always the right one (`121c61df5ced`), then never reaches XRService. The left one (`2ada30dbe5f2`) just joins, so it works.
- `driver_cv` sets the per-controller driver up once per vrserver run, so only a SteamVR restart with `nice-touch.service` stopped fixes it.
- **Fixed in code (session 2, built on the Frame, not yet exercised live):** `XrFeed::OpenQueue` now always tries `Connect` first. A new state flag `kRoyShared` (bit 2, `steamvr/src/shared_state.h`) makes the two shared queues join-only. `Start` then fails and retries every second until driver_cv has created them. The service sets the flag with `--roy-shared` (`kRoyShared` in `steamvr/src/shared_state.h`); the stock-Roy transport must pass it. Without the flag, behaviour is unchanged apart from Connect-before-Create, so the Quest-only setup still creates the queues itself. The pose queue `/xrservice/controller_<id>/pose` is always ours to create.

`Invalid LED frame schedule: 0, 0, 0` from the left controller is unrelated. It appears after headset standby transitions.

## Facts established today (stock image, flash at `quest-extract/frame/roy_dongle_fw.bin`)

### Interval
- Valve picks 2000 µs with 0–1 Frame links and 1500 µs with all paired links (`movw r7,#0x5dc` at `0x1b306`). There is a single selection path.
- FPB remap: FP_COMP0 = `0x1b308|1`, table word `0xbf0c77d0`, FP_CTRL = 3.
- The remap was ignored for ~95 s because of the **NVMC instruction cache**. Writing ICACHECNF (`0x4001E540`) to 0 and then back to its old value makes it immediate. With that, both links run at 2000 µs right after connecting.
- OpenOCD clears the FPB on session open and on reset, so keep **one** OpenOCD session open.

### Event length
- The SDC ACL event length is at `0x20001a10`. Valve sets 1250 via HCI `0xfd05`. The HCI handler at `0xd704` rejects values under 1000.
- A direct RAM write of 300 µs plus a reconnect works and is **crash-free** (16:16 run).
- The earlier "event length < 1000 crashes Roy" conclusion was **wrong**. Those crashes were my remap-table bug (below).

### Reconnecting the Frame links
- Send HCI Disconnect `0x0406` (handle, reason `0x13`) from the injected stub.
- Valve reconnects in about 0.5 s.
- The link spacing changes on every reconnect; I've seen 200, 250, 700, 850 and 1300 µs.

### Actual BLE airtime
- About 75–300 µs of radio per Frame link per event (RADIO READY→DISABLED via TIMER4 capture).
- So two links use roughly 400–600 µs of a 2000 µs period.

### MPSL scheduling
- MPSL schedules against **reserved** event length, not actual airtime:
  - With 1250 µs reservations, normal-priority earliest slots only fit the ~500 µs unreserved window.
  - High-priority *normal* (periodic) slots are BLOCKED every other period, even when placed in the real gap.
- High-priority *earliest* slots longer than ~500 µs steal BLE events.
- Not yet measured: whether 300 µs reservations let a 1250 µs aligned periodic slot through when the gap is large enough. The 16:16 run had only a 720 µs gap, because the links reconnected 850 µs apart.

### Pulsar timing
- Pulsar needs beacon → 1475 µs with the left controller in slot 3.
- Slots start at 575, 875, 1175 and 1475 µs after the beacon.
- The host assigns them: `roy/host.py` sets `CONNECTED_SLOT = 1` and `SECONDARY_SLOT = 3`. Assigning the left controller to **slot 2** (875–1175 µs) would shorten the frame to about 1250 µs. Untested. Check that the right controller really uses only slot 1; measured 587–876 µs.

### Rules from Nordic's MPSL header (`sdk-nrfxlib/mpsl/include/mpsl_timeslot.h`)
- BLOCKED, CANCELLED and SESSION_IDLE must return a struct whose action is NONE. A NULL return was a bug.
- Requesting an **earliest** slot from inside a timeslot is not permitted.
- OVERSTAYED triggers an assert.
- TIMER0 belongs to the app during a slot.

### Timers and PPI
- **TIMER1 and TIMER3 are referenced by Valve's firmware.** Don't touch them; TIMER2 is suspect too.
- TIMER4 looks free (no literal references). PPI channels 8–9 were used safely for monitoring.

## Session 2 results (2026-12-08 16:20–16:45, six runs, no Roy crash or reset)

Logs: the runs printed to the terminal; the commands are below, so they can be repeated.

### Link geometry
- The SDC places a reconnecting link about 1200–1250 µs after the link that stayed up: the old 1250 µs event length, even with the RAM event length at 300. With a single-link disconnect, 6 out of 6 re-rolls gave the same ~800/1200 µs split and a largest gap of only 690–820 µs.
- Disconnecting **both** links gives a random geometry. Run 2 started with the links ~300 µs apart and a gap of **1240–1310 µs**. Runs 3 and 5 started at ~800/1200 again, and three double reconnects in run 5 didn't change that.
- A VS connection update (`0xfd02`, same 2000 µs interval, timeout 400) is accepted (status 0) with no disconnect, but it **keeps** the existing spacing. It's useful for nothing here except proving the HCI path works.
- This SDC is old: Zephyr's HCI layer only passes VS opcodes `0xfd01`–`0xfd05` (switch at `0x297d0`): LLPM mode, conn update, conn event extend, QoS report, event length. There is **no central ACL event-spacing command**, so the spacing can't be set directly.

### BLE loss, measured properly
- New counter: **TIMER2** (no literal reference in the stock image, found at reset values) counts RADIO READY through PPI channel 10. Baseline with two links is a steady **1000/s** (one READY per event per link). The old "BLE samples/s" polling metric can't see losses and should be ignored.
- High-priority earliest slots: **1100 µs costs nothing** (999/s; run 2 with the 1240 µs gap, and run 5 with only a ~750 µs gap). **1250 µs** drops it to **665/s**: each granted slot steals one Frame event.
- With `-DHFCLK_ANY` (no HFXO guarantee), even 300 µs slots dropped it to 666/s, because MPSL then places them over link A. Keep the crystal guarantee.

### Normal (periodic) requests
- The stub now counts START by request type (`signals[12]` regular, `[13]` earliest).
- With links up, regular grants were **0** at 300/700/1100 µs in `normal`, `normal_lowprio`, `aligned` and `aligned_lowprio`. That held with event extension off (`NO_EXTEND=1`) and with `HFCLK_ANY` too. The only exception was 3/s at 1250 µs in run 2. "grants = blocked, longest 1" in the first session's notes was the same thing: every grant was the earliest fallback.
- With **no links** (`NO_LINKS=1`, controllers off): ~100 regular grants/s in runs of 5 (longest 5–6). The remaining blocks line up with Valve's ~40 ms BLE scan for the missing controllers (RADIO READY ~200/s with no links). So normal requests do work, and something on the BLE side blocks them.
- An earliest-only cadence tops out at one slot per two periods: an earliest request can't be made from inside a slot, so it goes END → IDLE → request.

### Instrumentation caveats
- Slot START and BLE READY phases are both TIMER4 captures but drift ~50–75 µs per second against each other, so phases are only good to roughly ±100 µs. Run 5 even showed 1100 µs slots "starting" 150 µs before link B with zero loss, which can't be right. A better measurement is to record `TIMER4 now − CC0` (time since the last READY) **inside** the START callback.
- `aligned` mode's first-window target came out 704 µs off its intended phase in two runs (later windows were right). It's unexplained, and moot while normal requests are blocked.

## Session 3 results (2026-12-08 16:45–17:05)

### Why normal requests were blocked: a two-period horizon
- New sweep mode in `roy/stock_grant.c` (`FLAG_SWEEP`; script mode `sweep`): each normal request uses the next of 32 stepped distances, with grants/blocks counted per distance.
- With links up, normal requests were **blocked at 1500–3900 µs** from the current slot start and **granted at 4000–4400 µs** (36/36 at 300 µs; 20–22 of 22 at 700 and 1100). So MPSL only accepts a periodic slot about two periods ahead next to the LLPM links. Position inside the period doesn't matter.
- BLOCKED arrives late, ~1906 µs after the previous start, just before the refused slot would begin. That is why the earliest fallback always missed a period, giving the exact 250/s and 335/s counts seen earlier.
- BLOCKED is delivered from MPSL's scheduler loop (`0x112aa`; result 5 → callback at `0x103bc`).
- The no-link baseline is contaminated: with no controllers connected, Valve scans almost all the time, and even earliest requests get blocked.

### The fix: two sessions, interleaved (`roy/stock_cadence.c`)
- Each session's START requests its next slot 4000 µs later, so each session runs every other period. Session 0 leads at exactly 4000 µs. Session 1 corrects its distance once to land 2000 µs after session 0's last start, then snaps to exactly 4000 (errors ≤ 40 µs count as jitter).
- When both sessions corrected against each other, they chased each other and never locked; hence the leader/follower split.
- MPSL's session table holds 1 record in the stock image (`count byte + pointer` at `0x200003b0`; `mpsl_timeslot_session_count_set` is `0x105f4`). `grow_sessions()` in the script points it at 3 zeroed records at `0x2001D0A0` (2 ours, 1 free for Valve's flash driver). The scheduler has 32 user slots (`0x200012d8`), so it isn't the limit.
- **Only grow the table while no session is open.** The scheduler entry made at open (`0x1279c`) keeps a pointer to the record. My first attempt copied an open record to the new table. Roy then hit the timeslot module's assert (`0x1031c`, line `0x1a1`, through MPSL assert `0x13e54`) at the next reconnect and rebooted (16:51:12). vrserver brought it back and the Frame controllers reconnected within 3 s. `grow_sessions()` now refuses if record 0 is open.
- Results at event length 300 (same at 200):

  | Slot | Geometry | Slots/s | Blocked | Frame RADIO READY/s | Lock |
  | --- | --- | --- | --- | --- | --- |
  | 300 µs | adjacent (gap 1150–1390) | 502, all periodic | 0 | 999 | 680 of 681, error ≤ 27 µs |
  | 300 µs | split ~800/1200 (gap ~670) | ~595 | ~254 | ~835 (16% lost) | no |
  | 700–1200 µs, high priority | adjacent | 470–700 | 300–500 | 640–725 (27–36% lost) | no |
  | 700–1200 µs, normal priority | adjacent | bootstrap only | all CANCELLED | 999 | no |

### Tried, didn't help
- Bootstrapping at normal priority: long earliest slots were all CANCELLED.
- Anchoring the leader GUARD µs after TIMER4's last RADIO DISABLED capture: often 2.5–3.8 ms stale, and it broke even 300 µs. Reverted.
- Event length 200 instead of 300: no change.
- MPSL's free time, measured with normal-priority earliest slots at event length 300 vs 1250: inconclusive. Grants were all-or-nothing in a way that doesn't scale with length.

## Burst test (2026-12-08 17:10–17:13, `roy/stock_bursts.c`)

Idea: Pulsar's radio is busy only in bursts (beacon; RX slot 1 at +575–875; RX slot 3 at +1175–1475), so give each burst its own ≤350 µs chain. Each chain is two sessions at 4000 µs. Session 0 (the beacon) leads, and every other session steers to `lead + parity·2000 + offset`.

### Works
- Setup through MPSL's own API, from the stub. `mpsl_timeslot_session_close` (`0x189be`) closes the sessions of an earlier load. It is synchronous and calls the callback with SESSION_CLOSED, which must return NONE. Then `mpsl_timeslot_session_count_set` (`0x18a00`; refuses while any session is open, max 8) sets 7 records at `0x2001D0A0`, and six sessions open. Re-running closes and reopens cleanly.
- Six sessions run (~465 STARTs each in 2 s).
- Build with `STUB_FLAGS=-Oz` (964 bytes; `-Os` is 1060, over the 1 KiB region).

### Doesn't work
- Split geometry (gap ~770): nothing locks; the bootstraps steal a third of Frame events (RADIO READY 664/s).
- Adjacent geometry (gap 1280): worse. 211 locked against 2349 corrections, and RADIO READY **306/s (~70% of Frame events lost)**.
- Why it can't work as laid out: beacon → slot 3 spans **1525 µs**, more than any Frame gap seen (max ~1390). The pauses between bursts (beacon end → slot 1: 325 µs; slot 1 → slot 3: 250 µs) are too short for a Frame event plus its reservation. So splitting doesn't let BLE run in between. Pulsar still needs one BLE-free stretch: ~1525 µs with the left controller in slot 3, or ~1175 µs plus guards in slot 2 (`roy/host.py` `SECONDARY_SLOT`).

### Two more Roy crashes, both mine, both recovered by vrserver
- 16:51:12: moved an open MPSL session record (see session 3).
- 17:10:08: `stock_bursts.c` closed a session left open by the previous stub without first pointing its callback at the new code. Close calls the callback with SESSION_CLOSED, which jumped into overwritten RAM (MemManage at `0x18900`). Fixed: the callback is rewritten before `CLOSE`.
- MPSL returned -22 when request structs held leftover bytes from older stubs in `hfclk`/padding. Fixed: the stub zeroes each struct.

## MPSL investigation (session 4, 2026-12-08 17:15–18:05)

### How MPSL reserves time (scheduler request entry `0x119dc`, read from the stock image)
Every user (BLE controller, timeslot session) hands the scheduler a request: start (`+0x10`, 64-bit µs on a timeline shared by all users), length µs (`+4`), prep µs (`+8`, u16), priority (`+0xa`) and a flag (`+0xb`). The scheduler reserves

> **[start − prep, start + length + C + 2 µs]**, rounded up to 30.5 µs RTC ticks, with C = 122 µs (74 µs when `+0xb` is set, as BLE sets it).

| | length (`+4`) | prep (`+8`) | C | total for… |
| --- | --- | --- | --- | --- |
| Timeslot (`0x18874`/`0x188a6`) | slot + 115 (`adds #0x73`) | 43 if hfclk XTAL_GUARANTEED, else 0 | 122 | slot + 282 µs |
| Frame connection event (`0xaeec`) | `conn+0x34` = 657 at stock | 110 (`0x169b2`) | 74 | ~843 µs = 28 ticks |

- Priorities (`+0xa`; lower wins): timeslot high → 2, normal → 3. Frame events → 2 normally, 1 in some states, 0 when urgent (`0xafec`). So a normal-priority timeslot loses to *any* overlapping Frame reservation (it gets CANCELLED), which is why normal-priority chains never worked. High priority ties with normal Frame events, and the one queued first wins.
- The live user table (`0x200012d8`, 32 B per user: callback, context, start ticks, …, duration ticks `+0x10`) confirms it: Frame user callback `0xad9d`, 28–29 ticks; our 250 µs slots 18 ticks, 350 µs slots 22. `tracking/mpsl_dump.py` prints it.

### The Frame links' 657 µs
`conn+0x34` (getter `0x15f9e`, setter `0x15fa2`) = airtime of one max-size packet pair at the negotiated data length (27 B, 2M PHY; `0x4c68`) + ~191 µs. The event-length setting (`0x20001a10` → `conn+0x30`) doesn't enter into it (300 and 1000 both give 28–29 ticks; 2000 gives 37), and neither does event extension. It's recomputed on a connection, data-length or PHY update (e.g. when Valve's firmware changes the interval after the FPB patch is lost: each OpenOCD session clears the FPB). Live connection structs are 0x388 bytes from `0x20002d10`. Only structs whose `+0x308` (next event start on the shared timeline) moves are live; one with state 3 can be stale.

### Experiments
- **Override (`SDC_LEN`):** writing `conn+0x34` sticks until the next update. 350 and 250 work, but **200 crashes Roy** (forced HardFault right after the write, before any slot).
- **Anchoring (`ANCHOR=1`):** the stub reads its own slot start from its MPSL record (`+0x18`, which normal requests add the distance to; measured hop = requested distance exactly) and the anchor link's `conn+0x308`, then hops to `PAIR_US + (target − now) mod period`. The lead holds on target (`held` ≈ all STARTs). The script computes the free stretch from the formula above.
- **Results, high priority, adjacent geometry (two links ~300 µs apart):**

| Frame length | Slot | Grants | Blocked | READY/s | CRCOK/s (no slots → slots) |
| --- | --- | --- | --- | --- | --- |
| 657 (stock), unanchored | 300 | 502 regular | 0 | 999 | ~460 → 451 ✓ |
| 350, anchored | 300 | 502 regular | 0 | 999 | not measured |
| 350, anchored | 700 | 502 regular | 0 | 999 | 449 → 244 ✗ |
| 250, anchored | 700 | 502 regular | 0 | — | 448 → 207 ✗ |
| 250, anchored | 300 | 502 regular | 0 | — | 450 → **0: both links dropped at once** (17:59:48) |
| 350, anchored | 900 / 1000 | 390 / 335 | 250 / 334 | 723 / 666 | (as the model predicts: doesn't fit) |

- **Metric lesson:** RADIO READY (TIMER2) counts radio switch-ons, which happen even when the event fails. `COUNT=CRCOK` counts good packets received, and agrees with the per-link counters `conn+0x120` (~200–245/s each; `+0xbc` is the event counter, 500/s). Earlier "zero loss" claims rested on READY; the stock-length 300 µs one holds up under CRCOK.
- **Why the override loses packets:** not yet known. With no slots, CRCOK is unchanged (events can run on into free time); with slots, it halves. Likely the Frame events (and their more-data exchanges) really need more than 250–350 µs, and our high-priority slot ends them.

### Airtime budget at 2 ms
Measured Frame activity for both links back to back is ~625 µs per period (READY phases 0–125 and 300–425, spans ≤ ~200). Pulsar beacon → end of slot 2 is ~1175 µs, +~40 µs ramp. That's ~1840 of 2000 µs, leaving ~160 µs for every switch between users. MPSL's fixed margins for a single timeslot (43 prep + 115 + 122, plus tick rounding) already exceed that, before any margin on the Frame side.

### More Roy crashes (all mine, all recovered by vrserver)
- 17:33:54 and 17:38:10: the stub grew to 1060 bytes past `0x2001d600`, into its private stack, which grows down from `0x2001d900`. A blocking HCI send (`NO_EXTEND`, re-roll disconnects) overwrote the code. Fixed: the stub is back under 1024 bytes (1016, `-Oz`, by merging the lead/follower distance logic).
- 17:42:42: during re-rolls, while the stub's stack was experimentally moved to `0x2001DB20`–`0x2001E080` (with the heap claim at 0x1000). Cause not found (no fault registers captured), so I reverted the stack. The 0x1000 claim stayed.
- 17:56:56: `SDC_LEN=200`.
- 17:16–17:24: not a crash. After a re-roll disconnect, Connection 1 got stuck ("stuck disconnecting, host connection still active" every 15 s) and never reconnected; runs in that window had one link. Cleared with OpenOCD `reset run`.

## Crash history, all resolved

Every Roy reset today (reset reason 4, SREQ) traced to my code:

1. The stub's `starts[64]` ring grew the state struct (`0x2001d900`) past `0x2001DA00`, where the FPB remap table lived.
   - Valve's interval code then executed garbage (HardFault, LR `0x1b30b`).
   - Fixed: the table moved to `0x2001DB00`, `PROBE_HEAP` is now `0xB00`, and a `_Static_assert` in `roy/stock_grant.c` guards the size.
2. NULL returned from low-priority MPSL signals. Fixed.
3. State rewritten while an injected call was still pending; injections run only when `wdt_thread_id` wakes.
   - Fixed: `wait_ran()` waits for a marker word after each injection, and the script never rewrites `resume` (word 39).

The tool for catching faults is in `tracking/stock_roy_coexist.py` `halted()`:
- FPB breakpoints at `0x12b8` (the SDC/MPSL assert handler; r0 = module, r1 = line), plus `0x13dd8`, `0x20cf0` and `0x29ed4` (reboot paths).
- When one hits, it dumps the registers, the stacked frame and CFSR.

## Code

### `roy/stock_grant.c` and `roy/stock_grant.ld`
The injected timeslot stub, linked at the Code RAM alias `0x0081d200`.

Runtime `flags` word at state `+0x1a8`:

| Bits | Meaning |
| --- | --- |
| `0x80000000` | Flags are valid |
| bit 0 | Earliest mode |
| bit 1 | Aligned mode |
| bits 8+ | Priority |

Aligned mode: the first slot comes from an earliest request. Its START then requests a normal slot whose start lands on `target_t4`, a TIMER4 time at state `+0x1ac`. The slot repeats every 2000 µs after that.

HCI passthrough: `hci_command` (`+0xa0`) = `opcode | len<<16`, with the parameters in `starts[]` (`+0xa8`).

### `roy/stock_cadence.c`
The two-session 2 ms cadence stub, ~930 bytes. Load it with `STUB=stock_cadence.c` and use mode `pair` (high priority) or `pair_lowprio`. Its state layout matches `stock_grant.c` up to `0xa8`, plus `flags` at `0x1a8`. Pair fields start at `0x100`:

| Offset | Field |
| --- | --- |
| `0x100` | session ids |
| `0x104` | last START per session (TIMER4) |
| `0x10c` | STARTs per session |
| `0x12c` | locked count |
| `0x130` | corrected count |
| `0x134` | last phase error (µs) |

`stock_grant.c` also gained `FLAG_SWEEP` (bit 2; base distance in `+0x1ac`, step in `+0x1b0`), `block_delay` (`+0x1fc`) and the caller of the first BLOCKED (`+0x1bc`). It sits at 1014 of its 1024 bytes, so the TIMER0 handler is compiled out of BUSY builds.

### `roy/stock_bursts.c`
Up to 3 burst chains × 2 sessions; it sets the MPSL session count itself. Run with `STUB=stock_bursts.c STUB_FLAGS=-Oz` (1016 of 1024 bytes; the code must stay below `0x2001d600`, see crashes) and mode `bursts` (high priority; use this) or `bursts_lowprio`. Set the layout with `BURSTS="offset:length,…"` (default `0:250,575:350,1175:350`; `0:700` is a single 700 µs chain). Times come from MPSL's records (`+0x18`), not TIMER4. With `anchor_conn` (`0xdc`) set, the lead starts `anchor_offset` (`0xe0`) after that connection's event.

| Offset | Field |
| --- | --- |
| `0xc0` | chains |
| `0xc4` | offsets |
| `0xd0` | lengths |
| `0xf0` | session ids |
| `0xdc` / `0xe0` | anchor connection / offset µs |
| `0xfc` | held (hop of exactly 4000) |
| `0x100` | moved |
| `0x104` | STARTs per session |
| `0x11c` | µs each session's target was ahead of a plain hop |
| `0x134` | request structs |
| `0x198` | setup step that failed |

### `roy/stock_timeslots.py`
- `attach`: claims the heap and loads the stub through the data alias.
- `call_in_thread`: halt-free injection into the sleeping `wdt_thread_id`.

### `tracking/stock_roy_coexist.py` (my experiment driver)

Usage: `PYTHONPATH=. python3 tracking/stock_roy_coexist.py EVLEN W1,W2,... MODE[,MODE...] [REROLLS] [REROLL_MODE]`.
- MODE: `normal`, `earliest`, `earliest_lowprio`, `normal_lowprio`, `aligned` or `aligned_lowprio`. Every MODE × window pair is tested.
- REROLLS (default 6): how many times to move links while the largest gap is under max(window) + 60 µs.
- REROLL_MODE: `update` (`0xfd02`, the default; keeps the spacing), `both` (disconnect both links, wait 7 s; the only one that re-rolls) or `disconnect` (one link).
- Environment: `STUB_FLAGS=-DHFCLK_ANY` (extra stub defines), `NO_EXTEND=1` (connection event extension off during the run, restored at the end), `NO_LINKS=1` (controllers off: skip the reconnect and BLE mapping).
- Session 4 additions: `SDC_LEN=µs` (override each live Frame link's MPSL length, `conn+0x34`; never below 250), `ANCHOR=1` (bursts: anchor the lead after the Frame reservations and print whether the frame fits), `COUNT=CRCOK` (TIMER2 counts good packets instead of READY; also `CRCERROR`, `END`), `NO_SLOTS=1` (stop after the reconnect and map). It always prints the live connection structs and their per-link counters with and without slots.
- `tracking/mpsl_dump.py [N] [--raw]`: snapshots MPSL's user table and scheduler state (memory reads only). Note that each OpenOCD session clears the FPB, so Valve's firmware moves the links off 2000 µs afterwards.
- Output per test: grants split regular/earliest, blocked, cancelled, longest run of consecutive slots, and hardware **RADIO READY/s** from TIMER2.

Session 3 commands: `… 300 300,700,1100 earliest,sweep 3 both`, `STUB=stock_cadence.c … 300 300,700,1100 pair 3 both`, `STUB=stock_cadence.c … 300 300 pair 0 both` (geometry check, 3 runs).

Session 2 runs, in order: `300 1250,1100 aligned 6 disconnect`, `300 1250,1100 aligned 8 update`, `300 300,700,1100 normal,normal_lowprio,aligned_lowprio 8 update`, `STUB_FLAGS=-DHFCLK_ANY … 300,700,1100 normal,aligned 3 both`, `NO_EXTEND=1 … 300,700,1100 normal,aligned 2 both`, `NO_LINKS=1 … 0 300,700,1100,1400 normal,aligned 0`.

In one OpenOCD session it:
1. Applies the FPB 2000 µs patch and clears the instruction cache.
2. Optionally writes the event length.
3. Reconnects both links.
4. Maps BLE phases and the largest gap.
5. Runs slot tests.

It must run from `~/nice-touch` on the Frame (rsync the checkout first; it wasn't there at the start of session 2). It needs both Frame controllers connected. They stay connected on a table, but SteamVR powers them off after ~5 min idle, so ask the user to wake them if the log shows "entering standby".

## Suggested next steps

### Options (the user's call)
Through MPSL timeslots, the slot that fits next to both stock Frame links is ~490 µs, and Pulsar needs ~1200 µs in one piece every 2 ms. Ways forward, most robust first:
1. **A second radio for Pulsar** (another nRF52840 dongle running the existing Pulsar host firmware). Roy keeps the Frame links untouched. Everything at 2 ms, no airtime fight.
2. **Relax one of the 2 ms rates:** e.g. Frame links at a longer interval (Valve's firmware chooses 1500/2000 µs; the FPB patch at `0x1b308` sets it) or Pulsar every 4 ms. This only helps if the free stretch reaches ~1200 + ~330 µs, which needs a Frame link to skip periods.
3. **Bypass MPSL's margins** by running Pulsar's radio work inside the BLE controller's own scheduling (hooking its event-end path) instead of as a timeslot. In principle ~160 µs of slack per period exists. Very high risk: SDC internals, asserts, and every mistake resets Roy.

### If continuing on Roy
1. Find out why the override loses packets: compare `conn+0x120` per link with `SDC_LEN` 500/450/400 and 700 µs slots, and look for the more-data / event-close decision in the event-end path (`0xadc2`–`0xae64`, which calls `0x1299c` with `len − 175`).
2. Measure true Frame event length per link (first READY to last DISABLED of the event) instead of single radio spans.
3. **Restore the machine when done:** `systemctl --user enable --now nice-touch.service` (unit is disabled; see machine state), and update `docs/pulsar-host.md`.

Note: Pulsar's beacon period is fixed at 2000 µs, and so is the Frame interval under this plan. That meets "≤ 2 ms", but strictly "< 2 ms" would need a shorter Pulsar period, which the controllers may not support.
