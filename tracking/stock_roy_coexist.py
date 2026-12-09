#!/usr/bin/env python3
# Run on the Frame from ~/nice-touch: python3 tracking/stock_roy_coexist.py EVLEN WINDOWS MODE
# (copy to ~/nice-touch root, or run with PYTHONPATH=. so roy.* imports resolve). See docs/stock-roy-coexistence-handoff.md.
"""One OpenOCD session: force 2000 us Frame interval (FPB + icache flush), set SDC event length,
reconnect both links, measure BLE airtime and periodic MPSL slot grants for Pulsar-sized windows."""
import tempfile, sys, time, subprocess
from collections import Counter
from pathlib import Path
from roy.host import program_lock
from roy.openocd import RoyLink, openocd_session, build_firmware
from roy import stock_timeslots as st
UNSET=0x7fffffff; T4=0x4001B000; T1=0x40009000; PPI=0x4001F000; TABLE=0x2001DB00; ICACHECNF=0x4001E540
EVLEN=int(sys.argv[1]); WINDOWS=[int(w) for w in sys.argv[2].split(",")]
SLOT_MODES=(sys.argv[3] if len(sys.argv) > 3 else "normal").split(",")   # one or more, comma-separated
REROLLS=int(sys.argv[4]) if len(sys.argv) > 4 else 6   # link moves allowed to widen the BLE gap
# How to move a link: "update" = VS connection update 0xfd02 at the same 2000 us interval (the
# controller picks a new anchor), "disconnect" = HCI disconnect and let Valve reconnect.
REROLL_MODE=sys.argv[5] if len(sys.argv) > 5 else "update"
T2=0x4000A000
COUNT_EVENTS = {"READY": 0x40001100, "CRCOK": 0x40001130, "CRCERROR": 0x40001134, "END": 0x4000110C}
def bins(values, width=50):
    h=Counter(v//width*width for v in values); return " ".join(f"{k}:{h[k]}" for k in sorted(h))
def halted(link):
    dhcsr, = link.read_words(0xE000EDF0, 1)
    if not dhcsr & (1 << 17): return False
    link.command("halt")
    regs = {}
    for r in ("r0", "r1", "r2", "lr", "pc", "sp", "psp", "msp", "xpsr"):
        out = link.command(f"reg {r}")
        regs[r] = out.split(":")[-1].strip()
    print("HALTED at breakpoint:", regs, flush=True)
    try:
        sp = int(regs["sp"], 16); words = link.read_words(sp, 24)
        print("   stack:", " ".join(hex(w) for w in words), flush=True)
        for w in set(words):
            if 0x20000000 <= w < 0x20020000 and w % 4 == 0 and w != sp:
                f = link.read_words(w, 8)
                if 0 < f[6] < 0x40000 or 0x800000 <= f[6] < 0x820000:
                    print(f"   frame@{w:#x}: r0-3 {[hex(x) for x in f[:4]]} r12 {f[4]:#x} lr {f[5]:#x} pc {f[6]:#x} psr {f[7]:#x}", flush=True)
        cf = link.read_words(0xE000ED28, 4); print("   CFSR %#x HFSR %#x DFSR %#x MMFAR %#x" % tuple(cf), "BFAR", hex(link.read_words(0xE000ED38,1)[0]))
    except Exception as e: print("   stack read failed", e)
    sig = link.read_words(st.PROBE_STATE, 28); print("   stub signals", sig[10:26], "done", sig[26], flush=True)
    return True
def log_tail(n=4):
    out=subprocess.run(["sh","-c","grep -a 'RoyConsoleD' ~/.local/share/Steam/logs/vrserver.txt | grep -a 'interval\\|main()\\|disconnected' | tail -%d | cut -c12-27,70-140"%n],capture_output=True,text=True).stdout
    print(out.rstrip(), flush=True)
loaded = False
with program_lock(), openocd_session() as c, tempfile.TemporaryDirectory() as t:
    link = RoyLink(c)
    # STUB_FLAGS adds compiler defines to the stub, e.g. STUB_FLAGS=-DHFCLK_ANY.
    import os
    # STUB=stock_cadence.c loads the two-session 2 ms cadence stub instead (modes pair*).
    STUB = os.environ.get("STUB", "stock_grant.c")
    LINKER = STUB[:-2] + ".ld" if (Path(st.__file__).parent / (STUB[:-2] + ".ld")).exists() else "stock_grant.ld"
    firmware = build_firmware(STUB, LINKER, Path(t)/"grant.elf", "-Os", "-DBUSY",
                              *os.environ.get("STUB_FLAGS", "").split())
    MODES = {"normal": 0, "earliest": 1, "normal_lowprio": 1 << 8, "earliest_lowprio": 1 | 1 << 8, "aligned": 2, "aligned_lowprio": 2 | 1 << 8,
             "sweep": 4, "sweep_lowprio": 4 | 1 << 8, "pair": 0, "pair_lowprio": 1 << 8,
             "bursts": 0, "bursts_lowprio": 1 << 8}
    # STUB=stock_bursts.c STUB_FLAGS=-Oz, mode bursts: one slot chain per Pulsar radio burst,
    # BURSTS="offset:length,..." in µs after the beacon (chain 0 is the beacon, offset 0).
    BURSTS = [tuple(int(x) for x in b.split(":")) for b in os.environ.get("BURSTS", "0:250,575:350,1175:350").split(",")]
    assert 1 <= len(BURSTS) <= 3 and BURSTS[0][0] == 0
    SWEEP_BASE = int(os.environ.get("SWEEP_BASE", "1400")); SWEEP_STEP = int(os.environ.get("SWEEP_STEP", "100"))
    pending = {"word": None}
    def wait_ran(timeout=5.0):
        """Block until the last injected call has run (its marker word left UNSET)."""
        if pending["word"] is None: return
        t0 = time.time()
        while time.time() - t0 < timeout:
            if link.read_words(st.PROBE_STATE + pending["word"], 1)[0] != UNSET:
                pending["word"] = None; time.sleep(0.05); return
            time.sleep(0.02)
        raise RuntimeError("injected call did not run")
    def run_stub(mode, words, extra=None):
        global loaded
        wait_ran()
        if not loaded:
            st.attach(link, firmware, st.PROBE_HEAP); loaded = True
        else:
            link.write_words(st.PROBE_STATE + 8, 0)   # limit 0: stop the previous session
            for k in range(50):
                if link.read_words(st.PROBE_STATE + 0x68, 1)[0]: break
                time.sleep(0.02)
            time.sleep(0.05)
        # Never rewrite word 39 (resume): the thread may still need it.
        link.write_words(st.PROBE_STATE, *words[:39])
        link.write_words(st.PROBE_STATE + 0xa0, *words[40:42])
        link.write_words(st.PROBE_STATE + 0x1a8, 0x80000000 | MODES[mode])
        if extra: link.write_words(st.PROBE_STATE + 0xa8, *extra)
        for k in range(60):
            try:
                st.call_in_thread(link, "wdt_thread_id", st.PROBE_CALL, st.PROBE_STATE + st.RESUME_OFFSET)
                pending["word"] = 0xa4 if words[40] else 0xc   # hci_status or opened
                return
            except RuntimeError: time.sleep(0.05)
        raise RuntimeError("could not inject")
    orig, = link.read_words(0x1b308, 1); assert orig == 0xbf0c57dc
    st.claim_heap(link, st.PROBE_HEAP)
    SESSIONS = 0x2001D0A0   # 3 MPSL session records (48 bytes each) in our claimed heap, below the stub
    def grow_sessions():
        """Give MPSL three session records (stock: one) without a reset: two for the cadence
        stub, one left free for Valve's flash driver. Only while no session is open, as
        mpsl_timeslot_session_count_set (0x105f4) requires: an open session's scheduler
        entry keeps a pointer to its record, so moving an open record trips the timeslot
        module's assert (0x1031c, line 0x1a1) on its next event. That crashed Roy once."""
        count, records = st.table(link)
        if (count, records) == (3, SESSIONS):
            return
        if count != 1:
            raise RuntimeError(f"unexpected MPSL session table: {count} at {records:#x}")
        state = link.read_bytes(records + 0x26, 1)[0]
        if state:
            raise RuntimeError(f"MPSL session 0 is open (state {state}); reset Roy first (OpenOCD reset run)")
        link.write_words(SESSIONS, *([0] * 36))
        link.write_words(st.TABLE + 4, SESSIONS)
        link.write_words(st.TABLE, 3)
        if link.read_bytes(records + 0x26, 1)[0]:
            raise RuntimeError("a session opened while the table was being replaced; reset Roy")
        print("MPSL session table:", st.table(link), flush=True)
    if STUB == "stock_cadence.c":
        grow_sessions()
    link.write_words(TABLE, (orig & 0xFFFF0000) | 0x77D0); link.write_words(0xE0002004, TABLE & 0x1FFFFFE0)
    link.write_words(0xE0002008, 0x1b308 | 1); link.write_words(0xE0002000, 3)
    # Breakpoints: 0x12b8 SDC/MPSL assert (r0 module, r1 line), 0x13dd8/0x20cf0/0x29ed4 reboot paths.
    BREAKS = (0x12b8, 0x13dd8, 0x20cf0, 0x29ed4)
    for i, addr in enumerate(BREAKS, 1):
        link.write_words(0xE0002008 + 4 * i, (addr & 0x1FFFFFFC) | (0x80000000 if addr & 2 else 0x40000000) | 1)
    cache, = link.read_words(ICACHECNF, 1); link.write_words(ICACHECNF, 0); link.write_words(ICACHECNF, cache)
    if EVLEN:
        link.write_words(0x20001a10, EVLEN)
    print("event length", link.read_words(0x20001a10, 1)[0], "icache", hex(cache), flush=True)
    def disconnect(handle):
        words=[0]*42; words[40]=0x0406 | 3 << 16; words[41]=UNSET
        run_stub("normal", words, [handle | 0x13 << 16]); time.sleep(0.4)
        wait_ran(); print("disconnect", handle, "status", link.read_words(st.PROBE_STATE + 0xa4, 1)[0], flush=True)
    def conn_update(handle, interval_us=2000, latency=0, timeout=400):
        """VS 0xfd02 as Zephyr sends it: handle u16, interval us u32, latency u16, timeout u16 (10 ms)."""
        params = handle.to_bytes(2, "little") + interval_us.to_bytes(4, "little") + \
            latency.to_bytes(2, "little") + timeout.to_bytes(2, "little") + bytes(2)
        words=[0]*42; words[40]=0xfd02 | 10 << 16; words[41]=UNSET
        run_stub("normal", words, [int.from_bytes(params[i:i + 4], "little") for i in range(0, 12, 4)])
        time.sleep(0.4); wait_ran()
        print("conn update", handle, "status", link.read_words(st.PROBE_STATE + 0xa4, 1)[0], flush=True)
    def conn_event_extend(enable):
        """VS 0xfd03: connection event extension, which Valve enables at boot."""
        words=[0]*42; words[40]=0xfd03 | 1 << 16; words[41]=UNSET
        run_stub("normal", words, [1 if enable else 0]); time.sleep(0.2); wait_ran()
        print("conn event extend", enable, "status", link.read_words(st.PROBE_STATE + 0xa4, 1)[0], flush=True)
    NO_EXTEND = os.environ.get("NO_EXTEND") == "1"
    def move(handle):
        if REROLL_MODE == "update": conn_update(handle); time.sleep(1.0)
        elif REROLL_MODE == "both":   # only reconnecting both links re-rolls their spacing
            disconnect(0); disconnect(1); time.sleep(7)
        else: disconnect(handle); time.sleep(2.5)
    NO_LINKS = os.environ.get("NO_LINKS") == "1"   # controllers asleep: no BLE links to map
    if not NO_LINKS:
        for handle in (0, 1): disconnect(handle)   # reconnect both so the event length applies
        time.sleep(7); log_tail()
    def ends():
        """BLE events seen: distinct READY captures over 0.3 s, scaled to per second."""
        seen=set(); t0=time.time()
        while time.time()-t0<0.3: seen.add(link.read_words(T4+0x540,1)[0])
        return len(seen)/0.3
    # TIMER4 1 MHz: CC0 last RADIO READY, CC1 last DISABLED, CC3 last slot START. TIMER1 counts RADIO END.
    link.write_words(T4+0x004, 1); link.write_words(T4+0x504, 0, 3, 0, 4); link.write_words(T4+0x00C, 1)
    link.write_words(PPI+0x510+8*8, 0x40001100, T4+0x040, 0x40001110, T4+0x044)
    link.write_words(PPI+0x504, 3<<8); link.write_words(T4+0x000, 1)
    # TIMER2 (no literal reference in the stock image) counts RADIO READY through PPI channel 10,
    # so stolen BLE events show up as a lower rate. Only if it is idle.
    # Free means every register still at its reset value (no task is fired to find out), and
    # PPI channel 10 unconfigured.
    t2 = dict(shorts=link.read_words(T2+0x200, 1)[0], inten=link.read_words(T2+0x304, 1)[0],
              mode=link.read_words(T2+0x504, 1)[0], bitmode=link.read_words(T2+0x508, 1)[0],
              prescaler=link.read_words(T2+0x510, 1)[0], cc=tuple(link.read_words(T2+0x540, 6)),
              ppi10=tuple(link.read_words(PPI+0x510+8*10, 2)), chen=link.read_words(PPI+0x500, 1)[0] >> 10 & 1)
    reset = dict(shorts=0, inten=0, mode=0, bitmode=0, prescaler=4, cc=(0,)*6, ppi10=(0, 0), chen=0)
    ours = {**t2, "bitmode": 0, "cc": (0,)*6, "ppi10": (0, 0)}   # a run before the full teardown existed
    COUNTER = t2 == reset or (ours == reset and t2["ppi10"][1] == T2 + 0x008 and t2["ppi10"][0] in COUNT_EVENTS.values())
    # COUNT=CRCOK: count Frame packets received intact instead of radio switch-ons (READY):
    # READY can't show a Frame event cut short, CRCOK can.
    COUNT = os.environ.get("COUNT", "READY")
    print("TIMER2", f"free: counting RADIO {COUNT}" if COUNTER else f"in use, not touched: {t2}", flush=True)
    if COUNTER:
        link.write_words(T2+0x504, 2); link.write_words(T2+0x508, 3); link.write_words(T2+0x00C, 1)
        link.write_words(PPI+0x510+8*10, COUNT_EVENTS[COUNT], T2+0x008); link.write_words(PPI+0x504, 1<<10)
        link.write_words(T2+0x000, 1)
    def ready_rate(seconds=1.0):
        """RADIO READY events per second, counted in hardware (None without TIMER2)."""
        if not COUNTER: return None
        link.write_words(T2+0x040, 1); c0, = link.read_words(T2+0x540, 1); t0 = time.time()
        time.sleep(seconds)
        link.write_words(T2+0x040, 1); c1, = link.read_words(T2+0x540, 1)
        return round(((c1 - c0) & 0xFFFFFFFF) / (time.time() - t0))
    def measure():
        """Map BLE radio activity over 1.5 s: (ref, largest gap length, its start phase)."""
        print("BLE READY samples/s", round(ends()), f"RADIO {COUNT}/s", ready_rate(), flush=True)
        spans=set(); t0=time.time()
        while time.time()-t0<1.5:
            r,d=link.read_words(T4+0x540,2)
            if 0<d-r<3000: spans.add((r,d))
        ref=min(spans)[0]
        print("BLE READY phase:", bins([(r-ref)%2000 for r,d in spans]))
        print("BLE span length:", bins([d-r for r,d in spans], 25))
        # Largest gap between actual BLE radio activity (10 us bins, 30 us guard).
        busy = [False] * 200
        for r, d in spans:
            if d - r > 600: continue
            ph = (r - ref) % 2000
            for b in range((ph - 30) // 10, (ph + (d - r) + 30) // 10 + 1): busy[b % 200] = True
        best = (0, 0)
        for start in range(200):
            if busy[start] or not busy[start - 1]: continue
            n = 0
            while n < 200 and not busy[(start + n) % 200]: n += 1
            best = max(best, (n * 10, start * 10))
        print(f"largest BLE gap: {best[0]} us starting at phase {best[1]}", flush=True)
        return ref, best[0], best[1]
    try:
        if NO_EXTEND: conn_event_extend(False)
        ref, gap_len, gap_start = (0, 2000, 0) if NO_LINKS else measure()
        if NO_LINKS: print(f"RADIO {COUNT}/s", ready_rate(), "(no links)", flush=True)
        # Re-roll the link spacing (each reconnect lands somewhere new) until the largest
        # window fits in the gap with 60 us to spare.
        for attempt in range(REROLLS):
            if NO_LINKS or gap_len >= max(WINDOWS) + 60: break
            print(f"gap too small for {max(WINDOWS)} us; re-rolling (attempt {attempt + 1}/{REROLLS})", flush=True)
            move(attempt % 2)
            ref, gap_len, gap_start = measure()
        # SDC_LEN=µs: overwrite what the BLE controller asks MPSL for per Frame connection
        # event (conn+0x34; stock computes 657 = one max-size packet pair at the negotiated
        # data length + ~191 µs margin, whatever the event length setting). Recomputed only
        # on a data-length or PHY update, so it holds once the links are up.
        # Connection pool: 0x388-byte structs from 0x20002d10 (0x20002988 and below are other
        # roles). +0x14 interval µs, +0x30 event length setting, +0x34 requested length,
        # +0x308 / +0x388 64-bit event times (two scheduling paths), +0x328 state.
        SDC_POOL = [0x20002d10 + 0x388 * k for k in range(4)]
        evlen_setting = link.read_words(0x20001a10, 1)[0]
        def conn_report():
            rows = []
            for c in SDC_POOL:
                a = link.read_words(c + 0x308, 2) + link.read_words(c + 0x388, 2)
                time.sleep(0.01)
                b = link.read_words(c + 0x308, 2) + link.read_words(c + 0x388, 2)
                rows.append((c, link.read_words(c + 0x14, 1)[0], link.read_words(c + 0x30, 2), (b[0] - a[0]) & 0xffffffff, (b[2] - a[2]) & 0xffffffff, a[0] % 2000, a[2] % 2000))
            for c, iv, (setting, length), m308, m388, ph308, ph388 in rows:
                print(f"   conn {c:#x}: interval {iv} setting {setting} length {length} +308 moved {m308} (phase {ph308}) +388 moved {m388} (phase {ph388})", flush=True)
            return [c for c, iv, (setting, _), m308, m388, *_ in rows if setting == evlen_setting and (m308 or m388)]
        SDC_CONNS = conn_report()
        CONN_COUNTERS = (0xbc, 0xc0, 0xc2, 0x120, 0x128)   # u16 fields that count per event/packet
        def conn_rates(seconds=1.0):
            """Per live link, counts/s of the candidate u16 counters in its struct."""
            a = [link.read(c, 0x130, 8) for c in SDC_CONNS]; t = time.time(); time.sleep(seconds)
            b = [link.read(c, 0x130, 8) for c in SDC_CONNS]; dt = time.time() - t
            return [{f"+{o:#x}": round(((y[o] | y[o + 1] << 8) - (x[o] | x[o + 1] << 8) & 0xffff) / dt) for o in CONN_COUNTERS} for x, y in zip(a, b)]
        def sdc_lengths():
            return [link.read_words(c + 0x34, 1)[0] for c in SDC_CONNS]
        if os.environ.get("SDC_LEN"):
            for c in SDC_CONNS:
                link.write_words(c + 0x34, int(os.environ["SDC_LEN"]))
            time.sleep(0.5)
            print("SDC event lengths", sdc_lengths(), f"RADIO {COUNT}/s", ready_rate(), flush=True)
        if SDC_CONNS:
            print("   link counters/s, no slots:", conn_rates(), flush=True)
        # NO_SLOTS=1: stop after the reconnect and BLE map (e.g. to read MPSL's reservations).
        for SLOT_BUILD, window in ([] if os.environ.get("NO_SLOTS") == "1" else [(m, w) for m in SLOT_MODES for w in WINDOWS]):
            words=[0]*42; words[0]=window; words[1]=2000; words[2]=100000; words[3]=UNSET; words[4]=UNSET; words[41]=UNSET
            if SLOT_BUILD.startswith("pair"):
                link.write_words(st.PROBE_STATE + 0x100, *([0] * 16))
            if SLOT_BUILD.startswith("bursts"):
                offsets = [o for o, _ in BURSTS] + [0] * (3 - len(BURSTS))
                lengths = [l for _, l in BURSTS] + [0] * (3 - len(BURSTS))
                link.write_words(st.PROBE_STATE + 0xc0, len(BURSTS), *offsets, *lengths)
                # ANCHOR=1: put the lead right after the Frame links' MPSL reservations. MPSL
                # reserves [start - prep, start + length + constant + 2 µs], ticks rounded up:
                # BLE prep 110, constant 74; timeslot length slot + 115, prep 43, constant 122.
                anchor = (0, 0)
                if os.environ.get("ANCHOR") == "1" and SDC_CONNS:
                    events = [link.read_words(c + 0x308, 1)[0] for c in SDC_CONNS]
                    busy = [False] * 2000
                    arc_ends = {}
                    for c, e, l in zip(SDC_CONNS, events, sdc_lengths()):
                        ph = (e - events[0]) % 2000
                        for t in range(ph - 110, ph + l + 76 + 31):
                            busy[t % 2000] = True
                        arc_ends[(ph + l + 76 + 31) % 2000] = (c, ph)
                    runs, t0 = [], None
                    for t in range(4000):
                        if not busy[t % 2000] and t0 is None: t0 = t
                        if busy[t % 2000] and t0 is not None: runs.append((t - t0, t0 % 2000)); t0 = None
                    free, start = max(runs)
                    c, ph = arc_ends.get(start, (SDC_CONNS[0], 0))
                    need = BURSTS[-1][0] + BURSTS[-1][1] + 115 + 122 + 2 + 43 + 31 + 20
                    anchor = (c, (start - ph) % 2000 + 43 + 20)
                    print(f"   MPSL free stretch {free} us after conn {c:#x} (+{(start - ph) % 2000}); Pulsar frame needs {need}: {'fits' if need <= free else 'DOES NOT FIT'}", flush=True)
                link.write_words(st.PROBE_STATE + 0xdc, *anchor, 0)
                link.write_words(st.PROBE_STATE + 0xf8, *([0] * 15))
                link.write_words(st.PROBE_STATE + 0x198, 0)
            if SLOT_BUILD.startswith("sweep"):
                # Clear the per-distance counters, the sweep index and the stack snapshot.
                link.write_words(st.PROBE_STATE + 0xa8, *([0] * 64))
                link.write_words(st.PROBE_STATE + 0x1ac, max(SWEEP_BASE, window + 100), SWEEP_STEP)
                link.write_words(st.PROBE_STATE + 0x1b8, *([0] * 18))
            if SLOT_BUILD.startswith("aligned"):
                link.write_words(T4 + 0x048, 1); now4, = link.read_words(T4 + 0x548, 1)
                k = (now4 + 200000 - ref) // 2000 + 1
                link.write_words(st.PROBE_STATE + 0x1ac, ref + k * 2000 + gap_start + 20)
            run_stub(SLOT_BUILD, words)
            time.sleep(0.5); g0=link.read_words(st.PROBE_STATE,28)
            starts=set(); live=set(); t0=time.time()
            n_ = 0
            if COUNTER: link.write_words(T2+0x040, 1); c0, = link.read_words(T2+0x540, 1)
            while time.time()-t0<2:
                r_, d_, _, s_ = link.read_words(T4+0x540, 4); starts.add(s_); n_ += 1
                if 0 < d_ - r_ < 600: live.add(r_)
                if n_ % 25 == 0 and halted(link): raise SystemExit("caught")
            if COUNTER: link.write_words(T2+0x040, 1); c1, = link.read_words(T2+0x540, 1)
            rate = round(((c1 - c0) & 0xFFFFFFFF) / (time.time() - t0)) if COUNTER else None
            g1=link.read_words(st.PROBE_STATE,28); e1=ends()
            print(f"{SLOT_BUILD} {window}us: grants/s {(g1[10]-g0[10])/2:.0f} (regular {(g1[22]-g0[22])/2:.0f} earliest {(g1[23]-g0[23])/2:.0f}) blocked/s {(g1[15]-g0[15])/2:.0f} cancelled/s {(g1[16]-g0[16])/2:.0f} longest {g1[9]} BLE samples/s {e1:.0f} RADIO {COUNT}/s {rate}", flush=True)
            print("   SDC event lengths", sdc_lengths(), flush=True)
            if SDC_CONNS and not halted(link):
                print("   link counters/s, slots running:", conn_rates(), flush=True)
            # Phases against BLE READY seen in the same 2 s, so TIMER4/RTC drift since measure() drops out.
            lref = min(live) if live else ref
            print("   live BLE READY phase:", bins([(r-lref)%2000 for r in live], 25))
            print("   slot START phase:   ", bins([(s-lref)%2000 for s in starts], 25))
            if SLOT_BUILD.startswith("bursts"):
                ids = link.read_bytes(st.PROBE_STATE + 0xf0, 6)
                locked, corrected = link.read_words(st.PROBE_STATE + 0xfc, 2)
                starts = link.read_words(st.PROBE_STATE + 0x104, 6)
                errors = [e - (1 << 32) if e >> 31 else e for e in link.read_words(st.PROBE_STATE + 0x11c, 6)]
                setup, = link.read_words(st.PROBE_STATE + 0x198, 1)
                sig = link.read_words(st.PROBE_STATE + 0x28, 16)
                done, retries = link.read_words(st.PROBE_STATE + 0x68, 2)
                requested, = link.read_words(st.PROBE_STATE + 0x10, 1)
                reqs = link.read_words(st.PROBE_STATE + 0x134, 4 * 2)
                print(f"   signals {sig[:8]} done {done} retries {retries} last request status {requested - (1 << 32) if requested >> 31 else requested}", flush=True)
                print(f"   requests 0/1 (type, first, second): {[(reqs[4*i] & 0xff, reqs[4*i+2], reqs[4*i+3]) for i in range(2)]}", flush=True)
                opened, = link.read_words(st.PROBE_STATE + 0xc, 1)
                print(f"   bursts {BURSTS}: sessions {list(ids)}, setup step {setup} (opened {opened - (1 << 32) if opened >> 31 else opened})", flush=True)
                print(f"   starts per session {starts}, held {locked}, moved {corrected}, last µs ahead of a plain hop {errors}", flush=True)
                print("   table", st.table(link), flush=True)
            elif SLOT_BUILD.startswith("pair"):
                sessions, last0, last1, n0, n1 = link.read_words(st.PROBE_STATE + 0x100, 5)
                locked, corrected, err = link.read_words(st.PROBE_STATE + 0x12c, 3)
                err = err - (1 << 32) if err >> 31 else err
                print(f"   sessions {sessions & 0xff},{sessions >> 8 & 0xff}: starts {n0}/{n1}, locked {locked}, corrected {corrected}, last phase error {err} us", flush=True)
            else:
                print("   last BLOCKED came", link.read_words(st.PROBE_STATE + 0x1fc, 1)[0], "us after the slot START before it", flush=True)
            if SLOT_BUILD.startswith("sweep"):
                counts = link.read_words(st.PROBE_STATE + 0xa8, 64)
                base = max(SWEEP_BASE, window + 100)
                print("   distance us: granted/blocked", flush=True)
                print("   " + "  ".join(f"{base + SWEEP_STEP * k}:{counts[k]}/{counts[32 + k]}" for k in range(32)), flush=True)
                stack = link.read_words(st.PROBE_STATE + 0x1bc, 16)
                print("   first BLOCKED: return", hex(stack[0]), "stack", " ".join(hex(w) for w in stack[1:]), flush=True)
            if SLOT_BUILD.startswith("aligned"):
                dist, s4 = link.read_words(st.PROBE_STATE + 0x1b0, 2)
                print(f"   first slot at phase {(s4-ref)%2000}, aligned distance {dist}", flush=True)
            if halted(link): raise SystemExit("caught")
            link.write_words(st.PROBE_STATE + 8, 0); time.sleep(0.3)
    finally:
        try:
            for t_ in range(30):
                if halted(link): break
                time.sleep(0.1)
        except Exception as e:
            print("halt check failed:", e)
        if NO_EXTEND:
            try:
                link.write_words(st.PROBE_STATE + 8, 0); time.sleep(0.3)   # end our session first
                conn_event_extend(True)
            except Exception as e: print("could not re-enable conn event extension:", e)
        for i in range(1, 5): link.write_words(0xE0002008 + 4 * i, 0)
        if link.read_words(0xE000EDF0, 1)[0] & (1 << 17): link.command("resume")
        link.write_words(PPI+0x508, 7<<8); link.write_words(T4+0x004, 1)
        if COUNTER:   # back to reset values, so the next run sees TIMER2 as free
            link.write_words(PPI+0x508, 1<<10); link.write_words(PPI+0x510+8*10, 0, 0)
            link.write_words(T2+0x004, 1); link.write_words(T2+0x00C, 1)
            link.write_words(T2+0x504, 0, 0); link.write_words(T2+0x540, 0, 0, 0, 0, 0, 0)
    log_tail(3)
