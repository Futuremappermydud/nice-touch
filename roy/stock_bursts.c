/* Short MPSL slots at fixed offsets inside every 2000 µs frame, next to the stock Frame BLE
 * links: one chain per Pulsar radio burst (beacon, each controller's receive slot).
 *
 * Why short and chained (docs/stock-roy-coexistence-handoff.md, session 3): with Frame links
 * up, MPSL grants a normal timeslot request only ~4000 µs ahead, and slots of 700 µs or
 * more cost Frame events, while 300 µs slots run every period with no loss. So each burst
 * gets a chain of two sessions taking turns at exactly 4000 µs. Session k = 2c + p is
 * chain c, parity p. Session 0 (chain 0, the beacon) leads; every other session steers
 * once to start at lead + p * 2000 + offset[c] (mod 4000), then holds exactly 4000 µs so
 * all slots stay locked to the RTC the BLE links use.
 *
 * Setup in probe_start, with MPSL's own API: close any sessions an earlier load of ours
 * left open, set the session count to SESSIONS + 1 (one record left for Valve's flash
 * driver) in our claimed heap, open 2 * chains sessions.
 *
 * State layout up to 0x0a8 and flags at 0x1a8 match roy/stock_grant.c, so
 * tracking/stock_roy_coexist.py drives it (STUB=stock_bursts.c, mode bursts). TIMER4 must
 * run at 1 MHz: START times are captured in CC[3]. */
#include <stdint.h>

#define STATE_ADDRESS 0x2001d900u
#define DWT_CYCLES (*(volatile uint32_t *)0xe0001004u)
#define DWT_CONTROL (*(volatile uint32_t *)0xe0001000u)
#define DEMCR (*(volatile uint32_t *)0xe000edfcu)
#define TIMER4_CAPTURE3 (*(volatile uint32_t *)0x4001b04cu)
#define SIGNAL_START 0
#define SIGNAL_BLOCKED 5
#define SIGNAL_CANCELLED 6
#define ACTION_NONE 0
#define ACTION_END 2
#define ACTION_REQUEST 3
#define END_MARGIN_US 50
#define PERIOD_US 2000
#define PAIR_US 4000
#define LOCK_US 40
#define CHAINS 3
#define SESSIONS (2 * CHAINS)
#define STARTS_REGULAR 12
#define STARTS_EARLIEST 13
#define RECORDS 0x2001d0a0u /* SESSIONS + 1 records of 48 bytes, up to 0x2001d1f0 */
/* MPSL's 64-bit µs timeline, shared by the BLE controller and timeslots: a timeslot record's
 * +0x18 is its current slot's start (normal requests start at +0x18 + distance); a BLE
 * connection's +0x308 is its next event's start. Low 32 bits are enough for differences. */
#define SLOT_START(id) (*(volatile uint32_t *)(RECORDS + 48u * (id) + 0x18))
#define CONN_EVENT(conn) (*(volatile uint32_t *)((conn) + 0x308))

struct request {
    uint8_t type; /* 0 earliest, 1 normal */
    uint8_t pad[3];
    uint8_t hfclk;
    uint8_t priority;
    uint16_t reserved;
    uint32_t first;  /* earliest length or normal distance, µs */
    uint32_t second; /* earliest timeout or normal length, µs */
};
struct result {
    uint8_t action;
    uint8_t pad[3];
    const volatile struct request *next;
};
struct state {
    uint32_t window_us, period_us, limit;  /* 0x000; window and period unused here */
    int32_t opened, requested;             /* 0x00c */
    uint32_t first, last, max_error, consecutive, longest;
    uint32_t signals[16];                  /* 0x028 */
    uint32_t done, retries;                /* 0x068 */
    uint32_t pad0[9];                      /* 0x070 */
    struct result result;                  /* 0x094 */
    uint32_t resume;                       /* 0x09c */
    uint32_t hci_command;                  /* 0x0a0 */
    int32_t hci_status;                    /* 0x0a4 */
    uint32_t hci_params[6];                /* 0x0a8 */
    uint32_t chains;                       /* 0x0c0: bursts in use, 1..CHAINS */
    uint32_t offset[CHAINS];               /* 0x0c4: burst start after the beacon, µs */
    uint32_t length[CHAINS];               /* 0x0d0: burst slot length, µs */
    uint32_t anchor_conn;                  /* 0x0dc: BLE connection to anchor the lead to, or 0 */
    int32_t anchor_offset;                 /* 0x0e0: lead start after that link's event, µs */
    uint32_t pad_e4;                       /* 0x0e4 */
    uint32_t lead_t4;                      /* 0x0e8: TIMER4 µs of the lead's latest START */
    uint32_t lead_hop_t4;                  /* 0x0ec: TIMER4 µs between the lead's last two STARTs */
    uint8_t session[SESSIONS];             /* 0x0f0 */
    uint8_t pad2[2];
    uint32_t lead_start;                   /* 0x0f8: MPSL µs time of session 0's latest START */
    uint32_t locked, corrected;            /* 0x0fc */
    uint32_t starts[SESSIONS];             /* 0x104 */
    int32_t error[SESSIONS];               /* 0x11c: latest µs each session's target was ahead of a plain PAIR_US hop */
    struct request request[SESSIONS];      /* 0x134 */
    uint32_t pad3[1];                      /* 0x194 */
    int32_t setup;                         /* 0x198: first failing setup call: 1 close, 2 count, 3 open, 4 request */
    uint32_t lead_hop;                     /* 0x19c: record µs between the lead's last two STARTs */
    uint32_t lead_distance;                /* 0x1a0: distance requested for that hop */
    uint32_t pad4[1];
    uint32_t flags;                        /* 0x1a8: FLAG_RUNTIME | priority << 8 */
};
_Static_assert(__builtin_offsetof(struct state, resume) == 0x9c, "layout");
_Static_assert(__builtin_offsetof(struct state, chains) == 0xc0, "layout");
_Static_assert(__builtin_offsetof(struct state, session) == 0xf0, "layout");
_Static_assert(__builtin_offsetof(struct state, request) == 0x134, "layout");
_Static_assert(__builtin_offsetof(struct state, flags) == 0x1a8, "layout");
_Static_assert(sizeof(struct state) <= 0x200, "state overlaps the FPB remap table");
#define FLAG_RUNTIME 0x80000000u
#define S ((volatile struct state *)STATE_ADDRESS)

typedef const volatile struct result *(*callback_t)(uint8_t, uint32_t);
typedef int32_t (*open_t)(callback_t, volatile uint8_t *);
typedef int32_t (*request_t)(uint8_t, const volatile struct request *);
typedef int32_t (*close_t)(uint8_t);
typedef int32_t (*count_set_t)(void *, uint8_t);
#define OPEN ((open_t)0x10581u)
#define REQUEST ((request_t)0x18949u)
#define CLOSE ((close_t)0x189bfu)          /* mpsl_timeslot_session_close */
#define COUNT_SET ((count_set_t)0x18a01u)  /* mpsl_timeslot_session_count_set: all sessions closed */
#define SESSION_TABLE 0x200003b0u
#define SESSION_SIZE 48
#define STUB_START 0x0081d200u
#define STUB_END 0x0081d600u

static int32_t request_earliest(int k) {
    volatile struct request *r = &S->request[k];
    r->type = 0;
    r->first = S->length[k >> 1];
    r->second = 30000;
    return REQUEST(S->session[k], r);
}

/* Distance to session k's next START: PAIR_US (the shortest distance MPSL grants next to the
 * Frame links) plus however far its target is ahead, modulo PERIOD_US for the lead (anchored
 * to anchor_offset after the anchor link's event) or PAIR_US for every other session (lead
 * + p * PERIOD_US + offset[c]). Within LOCK_US it holds exactly PAIR_US. */
static uint32_t next_distance(int k, uint32_t now) {
    uint32_t target, modulus = PAIR_US;
    if (k == 0) {
        if (!S->anchor_conn) return PAIR_US;
        target = CONN_EVENT(S->anchor_conn) + (uint32_t)S->anchor_offset;
        modulus = PERIOD_US;
    } else {
        if (!S->starts[0]) return PAIR_US;
        target = S->lead_start + (k & 1) * PERIOD_US + S->offset[k >> 1];
    }
    /* Targets are within a few periods of now; + 1000 pairs keeps the difference unsigned. */
    uint32_t ahead = (target - now + 1000u * PAIR_US) % modulus;
    S->error[k] = (int32_t)ahead;
    if (ahead < LOCK_US || ahead > modulus - LOCK_US) {
        ++S->locked;
        return PAIR_US;
    }
    ++S->corrected;
    return PAIR_US + ahead;
}

static const volatile struct result *on_signal(uint8_t session, uint32_t signal) {
    int k = 0;
    while (k < SESSIONS - 1 && S->session[k] != session) ++k;
    if (signal < 16) ++S->signals[signal];
    S->result.action = ACTION_NONE;
    if (signal == SIGNAL_START) {
        uint32_t now = DWT_CYCLES;
        TIMER4_CAPTURE3 = 1; /* for the script's phase map */
        uint32_t start = SLOT_START(session);
        volatile struct request *r = &S->request[k];
        ++S->signals[r->type ? STARTS_REGULAR : STARTS_EARLIEST];
        ++S->starts[k];
        uint32_t length = S->length[k >> 1];
        /* The Pulsar burst (beacon TX or a receive slot) goes here. */
        while (DWT_CYCLES - now < (length - END_MARGIN_US) * 64u) {
        }
        if (S->signals[SIGNAL_START] >= S->limit) {
            S->done = 1;
            S->result.action = ACTION_END;
            return &S->result;
        }
        r->first = next_distance(k, start);
        if (k == 0) S->lead_start = start;
        r->type = 1;
        r->second = length;
        S->result.action = ACTION_REQUEST;
        S->result.next = r;
    } else if ((signal == SIGNAL_BLOCKED || signal == SIGNAL_CANCELLED) && !S->done) {
        if (++S->retries > S->limit || (S->requested = request_earliest(k))) S->done = 1;
    }
    /* Every other signal (SESSION_CLOSED included) must answer NONE, never null. */
    return &S->result;
}

/* Zephyr host HCI helpers in the stock image (see roy/stock_grant.c). */
typedef void *(*hci_create_t)(uint16_t opcode, uint8_t length);
typedef uint8_t *(*buf_add_t)(void *simple, uint32_t length);
typedef int32_t (*hci_send_t)(uint16_t opcode, void *buf, void **response);
#define HCI_CREATE ((hci_create_t)0x21209u)
#define BUF_ADD ((buf_add_t)0x329d3u)
#define HCI_SEND_SYNC ((hci_send_t)0x2127du)

static void send_hci(void) {
    uint16_t opcode = (uint16_t)S->hci_command;
    uint8_t length = (uint8_t)(S->hci_command >> 16);
    uint8_t *buf = HCI_CREATE(opcode, length);
    if (!buf) {
        S->hci_status = -12;
        return;
    }
    uint8_t *p = BUF_ADD(buf + 0xc, length);
    const volatile uint8_t *params = (const volatile uint8_t *)S->hci_params;
    for (uint8_t k = 0; k < length; ++k) p[k] = params[k];
    S->hci_status = HCI_SEND_SYNC(opcode, buf, 0);
}

static void fail(int32_t step, int32_t code) {
    S->setup = step;
    S->opened = code;
    S->done = 1;
}

__attribute__((used)) void probe_start(void) {
    if (S->hci_command) {
        send_hci();
        return;
    }
    DEMCR |= 1u << 24;
    DWT_CONTROL |= 1;
    S->setup = 0;
    /* Close the sessions an earlier load of ours left open (their callback is in this
     * program's range). They are idle between tests, so MPSL closes them at once. */
    uint8_t count = *(volatile uint8_t *)SESSION_TABLE;
    uint8_t *records = *(uint8_t *volatile *)(SESSION_TABLE + 4);
    for (uint8_t k = 0; k < count; ++k) {
        uint8_t *record = records + SESSION_SIZE * k;
        volatile uint32_t *callback = (volatile uint32_t *)(record + 0x20);
        if (record[0x26] && *callback >= STUB_START && *callback < STUB_END) {
            /* Close calls the session's callback with SESSION_CLOSED. The stored one points
             * into whatever stub was loaded before (this load overwrote it): point it at
             * ours first. Skipping this crashed Roy (MemManage inside close, 0x18900). */
            *callback = (uint32_t)on_signal;
            int32_t r = CLOSE(k);
            if (r) return fail(1, r);
        }
    }
    if (count != SESSIONS + 1 || (uint32_t)records != RECORDS) {
        int32_t r = COUNT_SET((void *)RECORDS, SESSIONS + 1);
        if (r) return fail(2, r);
    }
    uint8_t priority = (S->flags & FLAG_RUNTIME) ? (uint8_t)(S->flags >> 8) : 0;
    int sessions = 2 * (int)S->chains;
    /* session ids through the request structs, every byte: leftovers from earlier stubs in
     * a request's padding or hfclk made MPSL reject it with -22. */
    volatile uint32_t *words = (volatile uint32_t *)S->session;
    for (unsigned w = 0; w < (__builtin_offsetof(struct state, pad3) - __builtin_offsetof(struct state, session)) / 4; ++w) words[w] = 0;
    for (int k = 0; k < SESSIONS; ++k) S->request[k].priority = priority;
    for (int k = 0; k < sessions; ++k) {
        uint8_t id;
        int32_t r = OPEN(on_signal, &id);
        if (r) return fail(3, r);
        S->session[k] = id;
    }
    S->opened = 0;
    for (int k = 0; k < sessions; ++k) {
        if ((S->requested = request_earliest(k))) return fail(4, S->requested);
    }
}

/* probe_start's stack: 768 bytes down to the end of the code region (stock_grant.ld). A
 * blocking HCI send needs most of it: never let the code grow past 0x2001d600. */
#define PRIVATE_STACK_TOP 0x2001d900u
__attribute__((naked, section(".text.entry"), used)) void probe_entry(void) {
    __asm volatile(
        "sub sp, #8\n"
        "push {r0-r4, r12, lr}\n"
        "mrs r0, apsr\n"
        "mrs r1, primask\n"
        "push {r0, r1}\n"
        "mov r4, sp\n"
        "ldr r0, =%c1\n"
        "mov sp, r0\n"
        "cpsie i\n"
        "bl probe_start\n"
        "cpsid i\n"
        "mov sp, r4\n"
        "pop {r0, r1}\n"
        "msr primask, r1\n"
        "msr apsr_nzcvqg, r0\n"
        "ldr r0, =%c0\n"
        "ldr r0, [r0]\n"
        "orr r0, r0, #1\n"
        "str r0, [sp, #28]\n"
        "pop {r0-r4, r12, lr}\n"
        "ldr pc, [sp], #8\n"
        :: "i"(STATE_ADDRESS + __builtin_offsetof(struct state, resume)), "i"(PRIVATE_STACK_TOP));
}
