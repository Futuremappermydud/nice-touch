#include <stdint.h>

#define MMIO(base, offset) (*(volatile uint32_t *)((base) + (offset)))
#define CLOCK(offset) MMIO(0x40000000u, offset)
#define RADIO(offset) MMIO(0x40001000u, offset)
#define WDT(offset) MMIO(0x40010000u, offset)
#define DWT_CONTROL MMIO(0xe0001000u, 0)
#define DWT_CYCLES MMIO(0xe0001000u, 4)
#define DEMCR MMIO(0xe000edfcu, 0)
#define AIRCR MMIO(0xe000ed0cu, 0)

/* This section is read through SWD. Keep the layout in sync with capture.py. */
struct capture {
    uint32_t magic;
    uint32_t crc_ok;
    uint32_t crc_failed;
    uint8_t packets[16][256];
};

__attribute__((section(".capture")))
static volatile struct capture capture;
static volatile uint8_t packet[256] __attribute__((aligned(4)));

/* The linker keeps the SWD mailbox separate from packet captures. */
struct mailbox {
    uint32_t target_address;
    uint32_t request;
    uint32_t complete;
    uint32_t responses;
    uint8_t tx[256];
    uint8_t rx[256];
    uint32_t target_high;
    uint32_t advertisements;
    uint32_t transmitted;
    uint32_t bad_crc;
    uint32_t last_reply;
    uint32_t last_poll;
    uint32_t pending_replies;
};

__attribute__((section(".mailbox")))
static volatile struct mailbox mailbox;
static uint32_t reset_deadline;
static unsigned intervals_remaining;

static void feed_watchdog(void) {
    /* Recover the stock runtime if the host loses its SWD connection. */
    if ((int32_t)(DWT_CYCLES - reset_deadline) >= 0) {
        reset_deadline += 640000000;
        if (--intervals_remaining == 0) {
            AIRCR = 0x05fa0004;
            for (;;) {
            }
        }
    }
    if (!WDT(0x400)) { /* RUNSTATUS */
        return;
    }
    uint32_t enabled = WDT(0x508); /* RREN */
    for (unsigned slot = 0; slot < 8; ++slot) {
        if (enabled & (1u << slot)) {
            WDT(0x600 + 4 * slot) = 0x6e524635u;
        }
    }
}

static int before(uint32_t deadline) {
    return (int32_t)(DWT_CYCLES - deadline) < 0;
}

static uint32_t little_endian_word(unsigned offset) {
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) {
        word |= (uint32_t)packet[offset + i] << (8 * i);
    }
    return word;
}

static void receive_enable(void) {
    RADIO(0x110) = 0; /* EVENTS_DISABLED */
    RADIO(0x004) = 1; /* TASKS_RXEN */
}

static uint32_t wait_for_advertisement(uint32_t address) {
    RADIO(0x508) = 2;
    RADIO(0x520) = 0xfaceb00c;
    for (;;) {
        receive_enable();
        while (!RADIO(0x110)) {
            feed_watchdog();
        }
        uint32_t end = DWT_CYCLES;
        if (RADIO(0x400) && packet[0] == 32 && packet[1] == 2 &&
            little_endian_word(6) == address && little_endian_word(10) == mailbox.target_high) {
            ++mailbox.advertisements;
            return end;
        }
    }
}

static void dmm_session(uint32_t address) {
    mailbox.request = 0;
    mailbox.complete = 0;
    mailbox.responses = 0;
    mailbox.advertisements = 0;
    mailbox.transmitted = 0;
    mailbox.bad_crc = 0;
    mailbox.last_reply = 0;
    mailbox.last_poll = 0;
    mailbox.pending_replies = 0;
    RADIO(0x52c) = 1;           /* TXADDRESS: logical address 1 */
    uint32_t next_tx = wait_for_advertisement(address) + 64 * 1000;
    RADIO(0x508) = 26;          /* 2426 MHz */
    RADIO(0x520) = address;     /* Peer-specific base address */
    uint8_t sequence = 0;
    uint32_t last_request = 0;
    unsigned missed = 0;
    for (;;) {
        while (before(next_tx)) {
            feed_watchdog();
        }
        uint32_t request = mailbox.request;
        if (request != last_request) {
            last_request = request;
            mailbox.pending_replies = 0;
            ++sequence;
        }
        int pending = request != mailbox.complete;
        packet[0] = pending ? mailbox.tx[0] : 2;
        packet[1] = pending ? mailbox.tx[1] : 0;
        packet[2] = sequence;
        mailbox.last_poll = (uint32_t)packet[0] | (uint32_t)packet[1] << 8 | (uint32_t)sequence << 16;
        for (unsigned i = 3; i <= packet[0]; ++i) {
            packet[i] = mailbox.tx[i];
        }
        RADIO(0x110) = 0; /* EVENTS_DISABLED */
        RADIO(0x000) = 1; /* TASKS_TXEN */
        while (!RADIO(0x110)) {
            feed_watchdog();
        }
        ++mailbox.transmitted;

        uint32_t tx_end = DWT_CYCLES;
        uint32_t rx_deadline = tx_end + 64 * 2000;
        receive_enable();
        while (!RADIO(0x110) && before(rx_deadline)) {
            feed_watchdog();
        }
        if (!RADIO(0x110)) {
            RADIO(0x010) = 1; /* TASKS_DISABLE */
            while (!RADIO(0x110)) {
                feed_watchdog();
            }
            next_tx = tx_end + 64 * 3000;
            if (++missed == 8 && !mailbox.responses) {
                next_tx = wait_for_advertisement(address) + 64 * 1000;
                RADIO(0x508) = 26;
                RADIO(0x520) = address;
                missed = 0;
            }
            continue;
        }

        next_tx = DWT_CYCLES + 64 * 1000;
        if (!RADIO(0x400) || packet[0] < 2) {
            ++mailbox.bad_crc;
            continue;
        }
        missed = 0;
        ++mailbox.responses;
        mailbox.last_reply = (uint32_t)packet[0] | (uint32_t)packet[1] << 8 | (uint32_t)packet[2] << 16;
        if (pending) {
            ++mailbox.pending_replies;
        }
        if (!pending || packet[2] != sequence || packet[1] & 1) {
            continue;
        }
        for (unsigned i = 0; i <= packet[0]; ++i) {
            mailbox.rx[i] = packet[i];
        }
        mailbox.complete = request;
        ++sequence;
    }
}

extern "C" __attribute__((section(".text.entry")))
void listen(void) {
    __asm volatile("cpsid i" ::: "memory");
    DEMCR |= 1u << 24; /* Enable trace and DWT */
    DWT_CONTROL |= 1;  /* Enable CYCCNT */
    reset_deadline = DWT_CYCLES + 640000000;
    intervals_remaining = 12;
    capture.magic = 0;
    capture.crc_ok = 0;
    capture.crc_failed = 0;

    CLOCK(0x100) = 0; /* EVENTS_HFCLKSTARTED */
    CLOCK(0x000) = 1; /* TASKS_HFCLKSTART */
    while ((CLOCK(0x40c) & 0x10001u) != 0x10001u) { /* HFCLKSTAT */
        feed_watchdog();
    }

    RADIO(0xffc) = 1;          /* POWER */
    RADIO(0x504) = (uintptr_t)packet; /* PACKETPTR */
    RADIO(0x508) = 2;          /* FREQUENCY: 2402 MHz */
    RADIO(0x510) = 1;          /* MODE: Nordic 2 Mbit */
    RADIO(0x514) = 8;          /* PCNF0: eight-bit length, no S0/S1 */
    RADIO(0x518) = 0x010400ff; /* PCNF1: big-endian, four base bytes, max 255 */
    RADIO(0x520) = 0xfaceb00c; /* BASE1 for logical address 1 */
    RADIO(0x524) = 0x0000aa00; /* PREFIX0: AP1 */
    RADIO(0x530) = 2;          /* RXADDRESSES: logical address 1 */
    RADIO(0x534) = 3;          /* CRCCNF: 3-byte CRC, include address */
    RADIO(0x538) = 0x108421;   /* CRCPOLY */
    RADIO(0x53c) = 0xffffff;   /* CRCINIT */
    RADIO(0x650) = 1;          /* MODECNF0: fast ramp-up */
    RADIO(0x200) = 3;          /* SHORTS: READY_START and END_DISABLE */
    capture.magic = 0x524f5931;

    if (mailbox.target_address) {
        dmm_session(mailbox.target_address);
    }

    for (;;) {
        RADIO(0x110) = 0; /* EVENTS_DISABLED */
        RADIO(0x004) = 1; /* TASKS_RXEN */
        while (!RADIO(0x110)) {
            feed_watchdog();
        }

        if (!RADIO(0x400)) { /* CRCSTATUS */
            ++capture.crc_failed;
            continue;
        }

        volatile uint8_t *entry = capture.packets[capture.crc_ok % 16];
        unsigned length = packet[0];
        for (unsigned i = 0; i <= length; ++i) {
            entry[i] = packet[i];
        }
        ++capture.crc_ok;
    }
}
