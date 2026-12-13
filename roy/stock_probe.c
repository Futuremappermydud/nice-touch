/* Touch Plus wake probe, injected into Valve's stock Roy firmware next to the Frame BLE links.
 *
 * A seeking Touch Plus asks to connect only after two consecutive Pulsar beacons, 2000 µs
 * apart; its request comes in the following interval, about 350 µs after that interval's
 * beacon time, on the next hop channel (docs/controller-switching.md, measured with
 * roy/host.cpp probe mode). So each probe cycle is three short MPSL timeslots:
 *
 *   A  at S          beacon 1 on a seek channel (0, 17, 36 in turn)
 *   B  at S + 2000   beacon 2 on that channel + hop
 *   C  at S + c_offset   receive on channel + 2 hops, for the connection request
 *
 * Each slot is its own MPSL session repeating every period_us (>= 4000: with Frame links up,
 * MPSL grants normal requests only about two periods ahead; see
 * docs/stock-roy-coexistence-handoff.md). Session A leads at exactly period_us; B and C steer
 * to their offset after A's latest start, as in roy/stock_bursts.c.
 *
 * roy/stock_probe.py writes the radio setup and the beacon packets into the state block, so
 * this stub only points the radio at them. Every RADIO register it changes is saved at the
 * start of a slot and restored at the end, and RADIO interrupts stay masked meanwhile: the BLE
 * controller owns the radio between slots. A CRC-valid packet on the connection-request
 * address (prefix 1 on the bonded host's base address) counts as heard and is copied out for
 * the host to decrypt.
 *
 * The host can change period_us at any time; B and C follow A within a cycle. While paused, the
 * slots still come (at whatever period the host set, normally a long one) but the radio is left
 * alone, so resuming needs no new sessions.
 *
 * The sessions end on their own when the host stops incrementing keepalive for idle_limit_us, or
 * when it sets stop.
 *
 * Every Roy build moves the stock heap, so the stub is position-independent (-fropi) and the
 * host loads it at the same offset into whichever heap it claimed (app/wake_radio.cpp). The
 * claim, from the heap base B (0x2001D090 in the stock build roy/stock_probe.ld is linked for):
 *
 *   B + 0x010   SESSIONS + 1 MPSL records of 48 bytes
 *   ...         private stack, down from the state block
 *   B + 0x870   state block (0x280 bytes)
 *   B + 0xaf0   this code, run through the Code RAM alias, up to B + 0x13f0
 *
 * The stock MPSL entry points come from the host too (state.links), found in the running
 * build by app/stock_image.h. */
#define static_assert _Static_assert
#include <stdint.h>

#define SESSIONS 3
#define DATA_ALIAS (0x20000000u - 0x00800000u) /* SRAM address minus its Code RAM alias */
#define STATE_SIZE 0x280u
#define RECORDS_BELOW_STATE 0x860u
#define CODE_SIZE 0x900u
#define OLDER_STUBS 0x980u /* roy/stock_bursts.c also loaded its code this far below ours */

#define MMIO(a) (*(volatile uint32_t *)(a))
#define RADIO(o) MMIO(0x40001000u + (o))
#define DWT_CYCLES MMIO(0xe0001004u)
#define DWT_CONTROL MMIO(0xe0001000u)
#define DEMCR MMIO(0xe000edfcu)
#define US(x) ((uint32_t)(x) * 64u)

#define SIGNAL_START 0
#define SIGNAL_BLOCKED 5
#define SIGNAL_CANCELLED 6
#define SIGNAL_SESSION_IDLE 7
#define ACTION_NONE 0
#define ACTION_END 2
#define ACTION_REQUEST 3
#define LOCK_US 40
#define MIN_DISTANCE_US 4000

/* MPSL's µs timeline: a timeslot record's +0x18 is its current slot's start. */
#define SLOT_START(id) (*(volatile uint32_t *)(RECORDS + 48u * (id) + 0x18))

struct request {
    uint8_t type; /* 0 earliest, 1 normal */
    uint8_t pad[3];
    uint8_t hfclk; /* 0: XTAL guaranteed */
    uint8_t priority; /* 0: high */
    uint16_t reserved;
    uint32_t first;  /* earliest length, or normal distance, µs */
    uint32_t second; /* earliest timeout, or normal length, µs */
};
struct result {
    uint8_t action;
    uint8_t pad[3];
    const volatile struct request *next;
};

/* Registers the probe sets, in the order of radio_values. */
static const uint16_t radio_registers[] = {
    0x200, /* SHORTS */
    0x504, /* PACKETPTR */
    0x508, /* FREQUENCY */
    0x50c, /* TXPOWER */
    0x510, /* MODE */
    0x514, /* PCNF0 */
    0x518, /* PCNF1 */
    0x51c, /* BASE0 */
    0x520, /* BASE1 */
    0x524, /* PREFIX0 */
    0x528, /* PREFIX1 */
    0x52c, /* TXADDRESS */
    0x530, /* RXADDRESSES */
    0x534, /* CRCCNF */
    0x538, /* CRCPOLY */
    0x53c, /* CRCINIT */
    0x650, /* MODECNF0 */
};
#define RADIO_REGISTERS (sizeof radio_registers / sizeof radio_registers[0])

struct state {
    uint32_t magic;            /* 0x000 'PRBE' once the sessions are open */
    int32_t setup;             /* 0x004 first failing step: 1 close, 2 count, 3 open, 4 request */
    int32_t code;              /* 0x008 its error code */
    uint32_t stop;             /* 0x00c host: end the sessions */
    uint32_t keepalive;        /* 0x010 host increments it */
    uint32_t idle_limit_us;    /* 0x014 time without a keepalive change before stopping */
    uint32_t period_us;        /* 0x018 */
    uint32_t c_offset_us;      /* 0x01c C's start after A's */
    uint32_t length_us[3];     /* 0x020 slot lengths A, B, C */
    uint32_t tx_at_us;         /* 0x02c TXEN this long after a beacon slot's START */
    uint32_t radio_values[RADIO_REGISTERS]; /* 0x030 PACKETPTR and FREQUENCY are set per slot */
    uint8_t frequency[3][3];   /* 0x074 per seek channel: beacon 1, beacon 2, request */
    uint8_t pad0[3];
    uint8_t beacon[3][2][20];  /* 0x080 per seek channel: S0, LENGTH, S1, 17 payload bytes */
    uint8_t rx_packet[48];     /* 0x0f8 */
    /* Results */
    uint32_t cycles;           /* 0x128 A starts */
    uint32_t starts[3];        /* 0x12c */
    uint32_t locked, corrected; /* 0x138 */
    uint32_t blocked, cancelled; /* 0x140 */
    uint32_t heard;            /* 0x148 connection requests */
    uint32_t heard_cycle;      /* 0x14c cycle of the latest */
    uint32_t heard_seek;       /* 0x150 its seek channel index */
    uint32_t heard_end_us;     /* 0x154 its END, µs after C's START */
    uint8_t heard_packet[48];  /* 0x158 */
    uint32_t crc_failed;       /* 0x188 */
    uint32_t other_address;    /* 0x18c */
    uint32_t done;             /* 0x190 */
    uint32_t lead_start;       /* 0x194 MPSL µs of A's latest start */
    uint32_t seek;             /* 0x198 seek channel index of the current cycle */
    uint32_t last_keepalive;   /* 0x19c */
    uint32_t idle;             /* 0x1a0 */
    int32_t error[3];          /* 0x1a4 µs each session was off its target */
    uint32_t overrun;          /* 0x1b0 slots whose radio work didn't finish in time */
    uint32_t resume;           /* 0x1b4 for roy/stock_timeslots.py call_in_thread */
    struct result result;      /* 0x1b8 */
    struct request request[3]; /* 0x1c0 */
    uint8_t session[3];        /* 0x1f0 */
    uint8_t pad1;
    uint32_t saved[RADIO_REGISTERS + 1]; /* 0x1f4 INTENSET last */
    uint32_t heard_timestamp;  /* 0x23c low word of the heard cycle's first beacon timestamp */
    uint32_t idle_signals;     /* 0x240 SESSION_IDLE: a session had nothing pending */
    uint32_t paused;           /* 0x244 host: keep the sessions but leave the radio alone */
    struct {                   /* 0x248 host: the running build's MPSL, Thumb bit set */
        uint32_t open, request, close, count_set;
        uint32_t session_table; /* 0x258 */
    } links;
};
static_assert(__builtin_offsetof(struct state, frequency) == 0x74, "layout");
static_assert(__builtin_offsetof(struct state, beacon) == 0x80, "layout");
static_assert(__builtin_offsetof(struct state, cycles) == 0x128, "layout");
static_assert(__builtin_offsetof(struct state, crc_failed) == 0x188, "layout");
static_assert(__builtin_offsetof(struct state, resume) == 0x1b4, "layout");
static_assert(__builtin_offsetof(struct state, request) == 0x1c0, "layout");
static_assert(__builtin_offsetof(struct state, heard_timestamp) == 0x23c, "layout");
static_assert(__builtin_offsetof(struct state, idle_signals) == 0x240, "layout");
static_assert(__builtin_offsetof(struct state, links) == 0x248, "layout");
static_assert(sizeof(struct state) <= STATE_SIZE, "state overlaps the stub");
#define MAGIC 0x45425250u /* 'PRBE' */

typedef const volatile struct result *(*callback_t)(uint8_t, uint32_t);
typedef int32_t (*open_t)(callback_t, volatile uint8_t *);
typedef int32_t (*request_t)(uint8_t, const volatile struct request *);
typedef int32_t (*close_t)(uint8_t);
typedef int32_t (*count_set_t)(void *, uint8_t);
#define OPEN ((open_t)S->links.open)
#define REQUEST ((request_t)S->links.request)
#define CLOSE ((close_t)S->links.close)
#define COUNT_SET ((count_set_t)S->links.count_set)
#define SESSION_TABLE (S->links.session_table)
#define SESSION_SIZE 48

void probe_entry(void);

/* Where this load runs: -fropi makes the address of code PC-relative. */
static inline uint32_t stub_start(void) { return (uint32_t)&probe_entry & ~1u; }
static inline volatile struct state *state_block(void) {
    return (volatile struct state *)(stub_start() + DATA_ALIAS - STATE_SIZE);
}
__attribute__((used)) volatile struct state *probe_state(void) { return state_block(); }
#define S (state_block())
#define RECORDS ((uint32_t)S - RECORDS_BELOW_STATE)

static int before(uint32_t deadline) {
    return (int32_t)(DWT_CYCLES - deadline) < 0;
}

static void radio_take(void) {
    for (unsigned i = 0; i < RADIO_REGISTERS; ++i) {
        S->saved[i] = RADIO(radio_registers[i]);
        RADIO(radio_registers[i]) = S->radio_values[i];
    }
    S->saved[RADIO_REGISTERS] = RADIO(0x304);
    RADIO(0x308) = 0xffffffffu; /* INTENCLR */
}

static void radio_events_clear(void) {
    RADIO(0x100) = 0; /* READY */
    RADIO(0x104) = 0; /* ADDRESS */
    RADIO(0x108) = 0; /* PAYLOAD */
    RADIO(0x10c) = 0; /* END */
    RADIO(0x110) = 0; /* DISABLED */
}

static void radio_give_back(void) {
    if (RADIO(0x550) != 0) { /* STATE: not DISABLED */
        RADIO(0x110) = 0;
        RADIO(0x010) = 1; /* TASKS_DISABLE */
        while (!RADIO(0x110)) {
        }
    }
    radio_events_clear();
    for (unsigned i = 0; i < RADIO_REGISTERS; ++i) RADIO(radio_registers[i]) = S->saved[i];
    RADIO(0x304) = S->saved[RADIO_REGISTERS]; /* INTENSET */
}

/* Beacon slot: transmit one beacon tx_at_us after START. */
static void send_beacon(uint32_t entered, const volatile uint8_t *packet, uint8_t frequency, uint32_t end) {
    RADIO(0x504) = (uint32_t)packet;
    RADIO(0x508) = frequency;
    radio_events_clear();
    while (before(entered + US(S->tx_at_us - 40))) {
    }
    RADIO(0x000) = 1; /* TASKS_TXEN; READY_START and END_DISABLE shorts do the rest */
    while (!RADIO(0x110)) {
        if (!before(end)) {
            ++S->overrun;
            return;
        }
    }
}

/* Request slot: receive until end, keeping the first good request. */
static void listen(uint32_t entered, uint8_t frequency, uint32_t end) {
    RADIO(0x504) = (uint32_t)S->rx_packet;
    RADIO(0x508) = frequency;
    while (before(end - US(60))) {
        radio_events_clear();
        RADIO(0x004) = 1; /* TASKS_RXEN */
        while (!RADIO(0x110) && before(end)) {
        }
        if (!RADIO(0x110)) return; /* radio_give_back disables it */
        if (!RADIO(0x10c)) continue;
        if (!RADIO(0x400)) {
            ++S->crc_failed;
            continue;
        }
        if (RADIO(0x408) != 1) {
            ++S->other_address;
            continue;
        }
        S->heard_end_us = (DWT_CYCLES - entered) / 64u;
        for (unsigned i = 0; i < sizeof S->heard_packet; ++i) S->heard_packet[i] = S->rx_packet[i];
        S->heard_cycle = S->cycles;
        S->heard_timestamp = S->lead_start + S->tx_at_us;
        S->heard_seek = S->seek;
        ++S->heard;
    }
}

static int32_t request_earliest(int k) {
    volatile struct request *r = &S->request[k];
    r->type = 0;
    r->first = S->length_us[k];
    r->second = 30000;
    return REQUEST(S->session[k], r);
}

/* Distance to session k's next START: a plain period for the lead; for B and C, the time to
 * their offset after the lead's latest start, at least MIN_DISTANCE_US ahead. */
static uint32_t next_distance(int k, uint32_t now) {
    uint32_t period = S->period_us;
    if (k == 0 || !S->lead_start) return period;
    uint32_t target = S->lead_start + (k == 1 ? 2000u : S->c_offset_us);
    uint32_t ahead = (target - now + 1000u * period) % period;
    S->error[k] = (int32_t)ahead;
    if (ahead < LOCK_US || ahead > period - LOCK_US) {
        ++S->locked;
        return period;
    }
    ++S->corrected;
    return ahead < MIN_DISTANCE_US ? ahead + period : ahead;
}

static const volatile struct result *on_signal(uint8_t session, uint32_t signal) {
    int k = 0;
    while (k < SESSIONS - 1 && S->session[k] != session) ++k;
    S->result.action = ACTION_NONE;
    if (signal == SIGNAL_START) {
        uint32_t entered = DWT_CYCLES;
        uint32_t length = S->length_us[k];
        uint32_t end = entered + US(length - 25);
        uint32_t start = SLOT_START(session);
        ++S->starts[k];
        if (k == 0) {
            ++S->cycles;
            S->seek = S->cycles % 3;
            S->lead_start = start;
            /* Beacon timestamps follow MPSL's µs timeline, so they never step backwards
             * between bursts. The host fixed bytes 15-16 (the high word). */
            uint32_t timestamp = start + S->tx_at_us;
            for (unsigned b = 0; b < 2; ++b, timestamp += 2000u) {
                volatile uint8_t *t = &S->beacon[S->cycles % 3][b][11];
                t[0] = (uint8_t)timestamp;
                t[1] = (uint8_t)(timestamp >> 8);
                t[2] = (uint8_t)(timestamp >> 16);
                t[3] = (uint8_t)(timestamp >> 24);
            }
            if (S->keepalive != S->last_keepalive) {
                S->last_keepalive = S->keepalive;
                S->idle = 0;
            } else {
                S->idle += S->period_us;
            }
        }
        if (S->stop || S->idle > S->idle_limit_us) {
            S->done = 1;
            S->result.action = ACTION_END;
            return &S->result;
        }
        unsigned seek = S->seek;
        if (!S->paused) {
            radio_take();
            if (k == 2) {
                listen(entered, S->frequency[seek][2], end);
            } else {
                send_beacon(entered, S->beacon[seek][k], S->frequency[seek][k], end);
            }
            radio_give_back();
        }
        volatile struct request *r = &S->request[k];
        r->type = 1;
        r->first = next_distance(k, start);
        r->second = length;
        S->result.action = ACTION_REQUEST;
        S->result.next = r;
    } else if (signal == SIGNAL_BLOCKED || signal == SIGNAL_CANCELLED) {
        if (signal == SIGNAL_BLOCKED) ++S->blocked; else ++S->cancelled;
        /* Back to an earliest request; the next START steers again. */
        if (!S->done && !S->stop && request_earliest(k)) S->done = 1;
    } else if (signal == SIGNAL_SESSION_IDLE) {
        /* Nothing pending, e.g. an earliest request timed out while Valve's firmware scanned
         * for its controllers (no links up). Ask again unless we are ending. */
        ++S->idle_signals;
        if (!S->done && !S->stop && request_earliest(k)) S->done = 1;
    }
    /* Every other signal (SESSION_CLOSED included) must answer NONE, never null. */
    return &S->result;
}

static void fail(int32_t step, int32_t code) {
    S->setup = step;
    S->code = code;
    S->done = 1;
}

__attribute__((used)) void probe_start(void) {
    DEMCR |= 1u << 24;
    DWT_CONTROL |= 1;
    /* Close the sessions an earlier load of ours left open. Close calls the callback with
     * SESSION_CLOSED, so point it at this load's code first (roy/stock_bursts.c crash). */
    uint8_t count = *(volatile uint8_t *)SESSION_TABLE;
    uint8_t *records = *(uint8_t *volatile *)(SESSION_TABLE + 4);
    for (uint8_t k = 0; k < count; ++k) {
        uint8_t *record = records + SESSION_SIZE * k;
        volatile uint32_t *callback = (volatile uint32_t *)(record + 0x20);
        if (record[0x26] && *callback >= stub_start() - OLDER_STUBS && *callback < stub_start() + CODE_SIZE) {
            *callback = (uint32_t)on_signal;
            int32_t r = CLOSE(k);
            if (r) return fail(1, r);
        }
    }
    if (S->stop) return; /* only closing */
    if (count != SESSIONS + 1 || (uint32_t)records != RECORDS) {
        int32_t r = COUNT_SET((void *)RECORDS, SESSIONS + 1);
        if (r) return fail(2, r);
    }
    for (int k = 0; k < SESSIONS; ++k) {
        volatile uint32_t *words = (volatile uint32_t *)&S->request[k];
        words[0] = words[1] = words[2] = words[3] = 0;
        uint8_t id;
        int32_t r = OPEN(on_signal, &id);
        if (r) return fail(3, r);
        S->session[k] = id;
    }
    for (int k = 0; k < SESSIONS; ++k) {
        int32_t r = request_earliest(k);
        if (r) return fail(4, r);
    }
    S->magic = MAGIC;
}

/* Runs once from the sleeping wdt_thread_id (app/wake_radio.cpp dispatch), on a private stack
 * that ends at the state block, with interrupts enabled as MPSL's API requires, then returns to
 * arch_swap at state.resume. */
__attribute__((naked, section(".text.entry"), used)) void probe_entry(void) {
    __asm volatile(
        "sub sp, #8\n"
        "push {r0-r5, r12, lr}\n"
        "mrs r0, apsr\n"
        "mrs r1, primask\n"
        "push {r0, r1}\n"
        "mov r4, sp\n"
        "bl probe_state\n"
        "mov r5, r0\n"
        "mov sp, r0\n"
        "cpsie i\n"
        "bl probe_start\n"
        "cpsid i\n"
        "mov sp, r4\n"
        "pop {r0, r1}\n"
        "msr primask, r1\n"
        "msr apsr_nzcvqg, r0\n"
        "ldr r0, [r5, #%c0]\n"
        "orr r0, r0, #1\n"
        "str r0, [sp, #32]\n"
        "pop {r0-r5, r12, lr}\n"
        "ldr pc, [sp], #8\n"
        :: "i"(__builtin_offsetof(struct state, resume)));
}
