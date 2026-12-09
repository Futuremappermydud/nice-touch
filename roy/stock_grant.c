/* RAM-only second-client test for the audited stock Roy firmware.
 * No RADIO accesses. The callback records timing and returns the slot to MPSL. */
#include <stdint.h>

#define STATE_ADDRESS 0x2001d900u
#define DWT_CYCLES (*(volatile uint32_t *)0xe0001004u)
#define DWT_CONTROL (*(volatile uint32_t *)0xe0001000u)
#define DEMCR (*(volatile uint32_t *)0xe000edfcu)
#define SIGNAL_START 0
#define SIGNAL_TIMER0 1
#define TIMER0(offset) (*(volatile uint32_t *)(0x40008000u + (offset)))
#define END_MARGIN_US 50
#define SIGNAL_IDLE 7
#define SIGNAL_BLOCKED 5
#define SIGNAL_CANCELLED 6
#define ACTION_NONE 0
#define ACTION_END 2
#define ACTION_REQUEST 3
/* signals[] entries no MPSL signal uses (signals end at OVERSTAYED = 10). */
#define PENDING_REGULAR 11 /* 1 while the outstanding request is the normal (periodic) one */
#define STARTS_REGULAR 12  /* START count for normal requests */
#define STARTS_EARLIEST 13 /* START count for earliest requests */

struct request {
    uint8_t type;   /* 0 earliest, 1 normal */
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
    uint32_t window_us, period_us, limit;
    int32_t opened, requested;
    uint32_t first, last, max_error, consecutive, longest;
    uint32_t signals[16];
    uint32_t done, retries;
    uint8_t session;
    struct request earliest, regular;
    struct result result;
    uint32_t resume; /* Thread PC to return to after probe_entry */
    uint32_t hci_command;     /* 0x0a0: nonzero: opcode | length << 16, parameters in starts[] */
    int32_t hci_status;       /* 0x0a4 */
    uint32_t starts[64];      /* 0x0a8: DWT cycles at each START, ring indexed by grant count */
    uint32_t flags;           /* 0x1a8: FLAG_RUNTIME | FLAG_EARLIEST | FLAG_ALIGN | priority << 8 */
    uint32_t target_t4;       /* 0x1ac: FLAG_ALIGN: TIMER4 time (1 MHz) a periodic slot should start at */
    uint32_t align_distance;  /* 0x1b0: distance chosen for the first aligned request */
    uint32_t start_t4;        /* 0x1b4: TIMER4 time of the first slot START */
    uint32_t sweep_index;     /* 0x1b8: FLAG_SWEEP: table entry of the outstanding normal request */
    uint32_t blocked_stack[16]; /* 0x1bc: first BLOCKED of a normal request: return address, then the stack */
    uint32_t block_delay;     /* 0x1fc: µs from the last slot START to the latest BLOCKED (TIMER4) */
};
/* The FPB remap table follows at 0x2001db00; the claimed heap ends at 0x2001db90. */
_Static_assert(sizeof(struct state) <= 0x200, "state overlaps the FPB remap table");
#define FLAG_EARLIEST 1u
#define FLAG_ALIGN 2u
/* FLAG_SWEEP: every normal request uses the next distance target_t4 + align_distance * k,
 * k = 0..SWEEP_STEPS-1, and starts[k] / starts[SWEEP_STEPS + k] count its grants / blocks.
 * Maps which distances from a slot start MPSL considers free. */
#define FLAG_SWEEP 4u
#define SWEEP_STEPS 32u
#define FLAG_RUNTIME 0x80000000u /* flags valid: overrides the EARLIEST/PRIORITY build options */
static int use_earliest(void);
#define S ((volatile struct state *)STATE_ADDRESS)

typedef const volatile struct result *(*callback_t)(uint8_t, uint32_t);
typedef int32_t (*open_t)(callback_t, volatile uint8_t *);
typedef int32_t (*request_t)(uint8_t, const volatile struct request *);
#define OPEN ((open_t)0x10581u)
#define SESSION_TABLE 0x200003b0u /* count byte, then record array pointer */
#define SESSION_SIZE 48
#define STUB_START 0x0081d200u /* this program's code, as linked */
#define STUB_END 0x0081d600u
#define REQUEST ((request_t)0x18949u)

static const volatile struct result *on_signal(uint8_t session, uint32_t signal) {
    if (signal < 16) ++S->signals[signal];
    if (signal == SIGNAL_START) {
        uint32_t now = DWT_CYCLES;
        ++S->signals[S->signals[PENDING_REGULAR] ? STARTS_REGULAR : STARTS_EARLIEST];
        int sweep = (S->flags & FLAG_RUNTIME) && (S->flags & FLAG_SWEEP);
        if (sweep && S->signals[PENDING_REGULAR]) ++S->starts[S->sweep_index];
        if (S->signals[SIGNAL_START] == 1) S->first = now;
        if (!sweep) S->starts[(S->signals[SIGNAL_START] - 1) & 63] = now;
        *(volatile uint32_t *)0x4001b04cu = 1; /* TIMER4 CAPTURE[3]: slot start for the radio monitor */
        uint32_t now4 = *(volatile uint32_t *)0x4001b54cu; /* TIMER4 CC[3] */
        (void)now4;
        if (S->signals[SIGNAL_START] == 2) S->regular.first = S->period_us;
        if (S->consecutive) {
            uint32_t delta = now - S->last;
            uint32_t period = S->period_us * 64;
            uint32_t error = delta > period ? delta - period : period - delta;
            if (error > S->max_error) S->max_error = error;
        }
        S->last = now;
        if (++S->consecutive > S->longest) S->longest = S->consecutive;
#ifdef INSPECT
        TIMER0(0x044) = 1; /* CAPTURE[1] */
        S->signals[11] = TIMER0(0x504) | TIMER0(0x508) << 8 | TIMER0(0x510) << 16;
        S->signals[12] = TIMER0(0x544);
        S->signals[13] = TIMER0(0x304);
        S->signals[14] = *(volatile uint32_t *)0xe000e100u; /* NVIC ISER0 */
        S->signals[15] = *(volatile uint32_t *)0xe000ed04u; /* ICSR */
        S->done = 1;
        S->result.action = ACTION_END;
        return &S->result;
#endif
#ifdef BUSY
        while (DWT_CYCLES - now < (S->window_us - END_MARGIN_US) * 64u) {
        }
        if (S->signals[SIGNAL_START] >= S->limit) {
            S->done = 1;
            S->result.action = ACTION_END;
        } else if (sweep) {
            uint32_t k = (S->sweep_index + 1) % SWEEP_STEPS;
            S->sweep_index = k;
            S->regular.first = S->target_t4 + S->align_distance * k;
            S->signals[PENDING_REGULAR] = 1;
            S->result.action = ACTION_REQUEST;
            S->result.next = &S->regular;
        } else if ((S->flags & FLAG_RUNTIME) && (S->flags & FLAG_ALIGN) && S->signals[SIGNAL_START] == 1) {
            /* First slot: schedule the periodic slot on the TIMER4 target phase. */
            /* MPSL measures distance from this slot's start, which TIMER4 captured as now4.
             * target_t4 is in the future, so the unsigned difference is positive. */
            uint32_t period = S->period_us;
            uint32_t distance = (S->target_t4 - now4) % period;
            while (distance < S->window_us + 200u) distance += period;
            S->start_t4 = now4;
            S->align_distance = distance;
            S->regular.first = distance;
            S->signals[PENDING_REGULAR] = 1;
            S->result.action = ACTION_REQUEST;
            S->result.next = &S->regular;
        } else if (use_earliest()) {
            /* Earliest requests are not allowed from inside a timeslot: end it and
             * request again from SESSION_IDLE. */
            S->result.action = ACTION_END;
        } else {
            S->signals[PENDING_REGULAR] = 1;
            S->result.action = ACTION_REQUEST;
            S->result.next = &S->regular;
        }
        return &S->result;
#endif
        /* MPSL starts TIMER0 at 1 MHz from zero. End the slot from its interrupt. */
        TIMER0(0x540) = S->window_us - END_MARGIN_US; /* CC[0] */
        TIMER0(0x140) = 0;                            /* EVENTS_COMPARE[0] */
        TIMER0(0x304) = 1u << 16;                     /* INTENSET COMPARE0 */
        return 0;
    }
#ifndef BUSY /* BUSY slots end from START; TIMER0 is never armed */
    if (signal == SIGNAL_TIMER0) {
        TIMER0(0x308) = 1u << 16; /* INTENCLR COMPARE0 */
        TIMER0(0x140) = 0;
        if (S->signals[SIGNAL_START] >= S->limit) {
            S->done = 1;
            S->result.action = ACTION_END;
        } else {
            S->signals[PENDING_REGULAR] = 1;
            S->result.action = ACTION_REQUEST;
            S->result.next = &S->regular;
        }
        return &S->result;
    }
#endif
    if ((signal == SIGNAL_BLOCKED || signal == SIGNAL_CANCELLED) && !S->done) {
        S->consecutive = 0;
        if (signal == SIGNAL_BLOCKED) {
            *(volatile uint32_t *)0x4001b048u = 1; /* TIMER4 CAPTURE[2] */
            S->block_delay = *(volatile uint32_t *)0x4001b548u - *(volatile uint32_t *)0x4001b54cu;
        }
        if (signal == SIGNAL_BLOCKED && S->signals[PENDING_REGULAR]) {
            if ((S->flags & FLAG_RUNTIME) && (S->flags & FLAG_SWEEP)) ++S->starts[SWEEP_STEPS + S->sweep_index];
            /* The caller is MPSL's scheduler loop: BLOCKED comes from 0x103b6 (callback
             * called at 0x103bc), reached from the result dispatch at 0x1131a. */
            if (!S->blocked_stack[0]) S->blocked_stack[0] = (uint32_t)__builtin_return_address(0);
        }
        if (++S->retries > S->limit) {
            S->done = 1;
        } else {
            S->signals[PENDING_REGULAR] = 0;
            S->requested = REQUEST(session, &S->earliest);
            if (S->requested) S->done = 1;
        }
    } else if (signal == SIGNAL_IDLE && !S->done && use_earliest()) {
        S->signals[PENDING_REGULAR] = 0;
        S->requested = REQUEST(session, &S->earliest);
        if (S->requested) S->done = 1;
    }
    /* Low-priority signals must answer with action NONE, never a null pointer. */
    S->result.action = ACTION_NONE;
    return &S->result;
}

/* Zephyr host HCI helpers in the stock image (see the 0xfd05 call at 0x1b04c). */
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
    const volatile uint8_t *params = (const volatile uint8_t *)S->starts;
    for (uint8_t i = 0; i < length; ++i) p[i] = params[i];
    S->hci_status = HCI_SEND_SYNC(opcode, buf, 0);
}

__attribute__((used)) void probe_start(void) {
    if (S->hci_command) {
        send_hci();
        return;
    }
#ifdef INJECT_ONLY
    S->opened = 0;
    DEMCR |= 1u << 24;
    DWT_CONTROL |= 1;
    uint32_t t0 = DWT_CYCLES;
    while (DWT_CYCLES - t0 < 64000u) {
    }
    S->requested = 0;
    S->done = 1;
    return;
#endif
    DEMCR |= 1u << 24;
    DWT_CONTROL |= 1;
    S->earliest.first = S->window_us;
    S->earliest.second = 30000;
#ifndef PRIORITY
#define PRIORITY 1 /* MPSL: 0 high, 1 normal */
#endif
#ifdef HFCLK_ANY
    S->earliest.hfclk = 1;
    S->regular.hfclk = 1;
#endif
    uint8_t priority = (S->flags & FLAG_RUNTIME) ? (uint8_t)(S->flags >> 8) : PRIORITY;
    S->earliest.priority = priority;
    S->regular.type = 1;
    S->regular.priority = priority;
    S->regular.first = S->period_us;
    S->regular.second = S->window_us;
    S->opened = OPEN(on_signal, &S->session);
    if (S->opened == -12) {
        /* A session from an earlier load is still open: reuse the record whose
         * callback is ours (MPSL record: callback at +0x20, state at +0x26). */
        uint8_t count = *(volatile uint8_t *)SESSION_TABLE;
        uint8_t *records = *(uint8_t *volatile *)(SESSION_TABLE + 4);
        for (uint8_t i = 0; i < count; ++i) {
            uint32_t callback = *(volatile uint32_t *)(records + SESSION_SIZE * i + 0x20);
            if (callback >= STUB_START && callback < STUB_END) {
                *(volatile uint32_t *)(records + SESSION_SIZE * i + 0x20) = (uint32_t)on_signal;
                S->session = i;
                S->opened = 0;
            }
        }
    }
    S->signals[PENDING_REGULAR] = 0;
    if (!S->opened) S->requested = REQUEST(S->session, &S->earliest);
    if (S->opened || S->requested) S->done = 1;
}

/* Called by redirecting a halted thread (the idle thread) here. MPSL requests
 * must not start during pre-kernel init: their deferred work would run before
 * Zephyr's work queues exist. The idle thread's stack is too small for MPSL's
 * request path, so the call runs on a private stack in the reserved heap.
 * Preserves every register and the flags. */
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
        /* MPSL expects its interrupts to preempt API calls. */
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

static int use_earliest(void) {
    if (S->flags & FLAG_RUNTIME) return (S->flags & FLAG_EARLIEST) != 0;
#ifdef EARLIEST
    return 1;
#else
    return 0;
#endif
}
