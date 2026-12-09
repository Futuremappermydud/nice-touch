/* A slot every 2000 µs next to the stock Frame BLE links, for the Pulsar host.
 *
 * With Frame links up, MPSL blocks every normal timeslot request less than about two
 * periods ahead (distance 1500-3900 µs blocked, 4000-4400 granted; see
 * docs/stock-roy-coexistence-handoff.md). So two sessions take turns: each one, at its
 * START, requests its next slot ~4000 µs later, placed 2000 µs after the other
 * session's last start (session 1 follows session 0). Once in step every distance is exactly 4000 µs, so
 * the slots stay locked to the same RTC the BLE links run on.
 *
 * The script must first grow MPSL's session table (stock: 1 record) so two sessions can
 * be open: tracking/stock_roy_coexist.py grow_sessions().
 *
 * State layout up to 0x0a8 and the flags word at 0x1a8 match roy/stock_grant.c, so the
 * same experiment driver loads, injects and reads either stub. TIMER4 must run at 1 MHz
 * (the driver sets it up): START times are captured in CC[3]. */
#include <stdint.h>

#define STATE_ADDRESS 0x2001d900u
#define DWT_CYCLES (*(volatile uint32_t *)0xe0001004u)
#define DWT_CONTROL (*(volatile uint32_t *)0xe0001000u)
#define DEMCR (*(volatile uint32_t *)0xe000edfcu)
#define TIMER4_CAPTURE3 (*(volatile uint32_t *)0x4001b04cu)
#define TIMER4_CC3 (*(volatile uint32_t *)0x4001b54cu)
#define SIGNAL_START 0
#define SIGNAL_BLOCKED 5
#define SIGNAL_CANCELLED 6
#define ACTION_NONE 0
#define ACTION_END 2
#define ACTION_REQUEST 3
#define END_MARGIN_US 50
#define PERIOD_US 2000
#define PAIR_US (2 * PERIOD_US) /* each session's own period */
#define LOCK_US 40              /* phase errors this small are jitter: keep exactly PAIR_US */
#define PENDING_REGULAR 11
#define STARTS_REGULAR 12
#define STARTS_EARLIEST 13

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
    uint32_t window_us, period_us, limit;           /* 0x000 */
    int32_t opened, requested;                      /* 0x00c */
    uint32_t first, last, max_error, consecutive, longest;
    uint32_t signals[16];                           /* 0x028 */
    uint32_t done, retries;                         /* 0x068 */
    uint8_t session_pad[4];                         /* 0x070 */
    struct request earliest;                        /* 0x074 */
    struct request regular0;                        /* 0x084 */
    struct result result;                           /* 0x094 */
    uint32_t resume;                                /* 0x09c */
    uint32_t hci_command;                           /* 0x0a0 */
    int32_t hci_status;                             /* 0x0a4 */
    uint32_t hci_params[22];                        /* 0x0a8 */
    /* 0x100: the pair */
    uint8_t session[2];
    uint8_t pad2[2];
    uint32_t last_start[2];      /* 0x104: TIMER4 µs of each session's latest START */
    uint32_t starts[2];          /* 0x10c: STARTs per session */
    uint32_t pending_regular[2]; /* 0x114 */
    struct request regular1;     /* 0x11c */
    uint32_t locked;             /* 0x12c: requests at exactly PAIR_US */
    uint32_t corrected;          /* 0x130: requests that moved a session into step */
    int32_t last_error;          /* 0x134: latest phase error against the other session, µs */
    uint32_t reserved2[28];
    uint32_t flags;              /* 0x1a8: FLAG_RUNTIME | priority << 8 */
};
_Static_assert(__builtin_offsetof(struct state, resume) == 0x9c, "layout");
_Static_assert(__builtin_offsetof(struct state, session) == 0x100, "layout");
_Static_assert(__builtin_offsetof(struct state, flags) == 0x1a8, "layout");
_Static_assert(sizeof(struct state) <= 0x200, "state overlaps the FPB remap table");
#define FLAG_RUNTIME 0x80000000u
#define S ((volatile struct state *)STATE_ADDRESS)

typedef const volatile struct result *(*callback_t)(uint8_t, uint32_t);
typedef int32_t (*open_t)(callback_t, volatile uint8_t *);
typedef int32_t (*request_t)(uint8_t, const volatile struct request *);
#define OPEN ((open_t)0x10581u)
#define REQUEST ((request_t)0x18949u)
#define SESSION_TABLE 0x200003b0u /* count byte, then record array pointer */
#define SESSION_SIZE 48
#define STUB_START 0x0081d200u
#define STUB_END 0x0081d600u

static volatile struct request *regular(int i) { return i ? &S->regular1 : &S->regular0; }

/* Distance from this START to the next one of the same session: PAIR_US, moved so it
 * lands PERIOD_US after the other session's latest start. Never under PAIR_US, the
 * shortest distance MPSL grants next to the Frame links. */
static uint32_t next_distance(int i, uint32_t now) {
    /* Session 0 leads: its chain stays exactly where MPSL first put it (an earliest slot,
     * so in a free gap). Only session 1 moves; when both corrected against each other's
     * latest start they chased each other and never locked. */
    if (i == 0) return PAIR_US;
    int o = 0;
    uint32_t since = now - S->last_start[o];
    if (!S->starts[o] || since > PAIR_US + PERIOD_US) return PAIR_US; /* other not running */
    /* In step, since ≡ PERIOD_US (mod PAIR_US). error = since - PERIOD_US folded into
     * [-PERIOD_US, PERIOD_US): > 0 means this session runs late. */
    int32_t error = (int32_t)(since % PAIR_US) - PERIOD_US;
    S->last_error = error;
    if (error >= -LOCK_US && error <= LOCK_US) {
        ++S->locked;
        return PAIR_US;
    }
    ++S->corrected;
    int32_t distance = PAIR_US - error;
    if (distance < PAIR_US) distance += PAIR_US;
    return (uint32_t)distance;
}

static const volatile struct result *on_signal(uint8_t session, uint32_t signal) {
    int i = session == S->session[1];
    if (signal < 16) ++S->signals[signal];
    if (signal == SIGNAL_START) {
        uint32_t now = DWT_CYCLES;
        TIMER4_CAPTURE3 = 1;
        uint32_t now4 = TIMER4_CC3;
        int was_regular = S->pending_regular[i];
        ++S->signals[was_regular ? STARTS_REGULAR : STARTS_EARLIEST];
        ++S->starts[i];
        if (S->signals[SIGNAL_START] == 1) S->first = now;
        S->last = now;
        if (++S->consecutive > S->longest) S->longest = S->consecutive;
        /* The Pulsar beacon and receive slots will go here. */
        while (DWT_CYCLES - now < (S->window_us - END_MARGIN_US) * 64u) {
        }
        if (S->signals[SIGNAL_START] >= S->limit) {
            S->done = 1;
            S->result.action = ACTION_END;
            return &S->result;
        }
        uint32_t distance = next_distance(i, now4);
        S->last_start[i] = now4;
        regular(i)->first = distance;
        S->pending_regular[i] = 1;
        S->result.action = ACTION_REQUEST;
        S->result.next = regular(i);
        return &S->result;
    }
    if ((signal == SIGNAL_BLOCKED || signal == SIGNAL_CANCELLED) && !S->done) {
        /* Out of step or crowded out: start this session over from an earliest slot. */
        S->consecutive = 0;
        S->pending_regular[i] = 0;
        if (++S->retries > S->limit) {
            S->done = 1;
        } else {
            S->requested = REQUEST(session, &S->earliest);
            if (S->requested) S->done = 1;
        }
    }
    /* Low-priority signals must answer with action NONE, never a null pointer. */
    S->result.action = ACTION_NONE;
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

__attribute__((used)) void probe_start(void) {
    if (S->hci_command) {
        send_hci();
        return;
    }
    DEMCR |= 1u << 24;
    DWT_CONTROL |= 1;
    uint8_t priority = (S->flags & FLAG_RUNTIME) ? (uint8_t)(S->flags >> 8) : 0;
    S->earliest.type = 0;
    /* Bootstrap at the chosen priority too: at normal priority, earliest slots of 700 µs
     * or more were all CANCELLED next to the Frame links (MPSL counts their reserved event
     * time, which leaves ~500 µs). */
    S->earliest.priority = priority;
    S->earliest.first = S->window_us;
    S->earliest.second = 30000;
    for (int i = 0; i < 2; ++i) {
        regular(i)->type = 1;
        regular(i)->priority = priority;
        regular(i)->second = S->window_us;
        S->pending_regular[i] = 0;
        S->starts[i] = 0;
    }
    /* Reuse sessions an earlier load left open (their callback is in this program's
     * range), then open new ones for the rest. */
    int n = 0;
    uint8_t count = *(volatile uint8_t *)SESSION_TABLE;
    uint8_t *records = *(uint8_t *volatile *)(SESSION_TABLE + 4);
    for (uint8_t k = 0; k < count && n < 2; ++k) {
        volatile uint32_t *callback = (volatile uint32_t *)(records + SESSION_SIZE * k + 0x20);
        if (records[SESSION_SIZE * k + 0x26] && *callback >= STUB_START && *callback < STUB_END) {
            *callback = (uint32_t)on_signal;
            S->session[n++] = k;
        }
    }
    while (n < 2) {
        uint8_t id;
        S->opened = OPEN(on_signal, &id);
        if (S->opened) {
            S->done = 1;
            return;
        }
        S->session[n++] = id;
    }
    S->opened = 0;
    for (int i = 0; i < 2; ++i) {
        S->requested = REQUEST(S->session[i], &S->earliest);
        if (S->requested) {
            S->done = 1;
            return;
        }
    }
}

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
