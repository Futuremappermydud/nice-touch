/*
 * Pulsar host link layer for up to two bonded Touch Plus controllers.
 *
 * Roy transmits a beacon every 2000 us on the controller's hop sequence and
 * records every CRC-valid uplink in a ring that the SWD host drains. The host
 * decrypts uplinks and supplies the connection-layer accept through the
 * mailbox. Roy also decrypts the connected controller's uplink, keeps the
 * latest value of each notification, and runs an orientation filter on every
 * IMU sample, because SWD is too slow to copy the 500 Hz IMU stream to Linux.
 * Each beacon interval ends with a compact frame that the host reads in one
 * access. Keep the mailbox layout in sync with roy/host.py and the filter in
 * sync with tracking/imu_fusion.py.
 */
#include <stdint.h>
#include <stddef.h>

#include "imu_format.h"

#define MMIO(base, offset) (*(volatile uint32_t *)((base) + (offset)))
#define CLOCK(offset) MMIO(0x40000000u, offset)
#define RADIO(offset) MMIO(0x40001000u, offset)
#define WDT(offset) MMIO(0x40010000u, offset)
#define DWT_CONTROL MMIO(0xe0001000u, 0)
#define DWT_CYCLES MMIO(0xe0001000u, 4)
#define DEMCR MMIO(0xe000edfcu, 0)
#define AIRCR MMIO(0xe000ed0cu, 0)

#define US(x) ((uint32_t)(x) * 64u)
#define BEACON_PERIOD US(2000)
#define TX_RAMP US(40)
#define RX_STOP_BEFORE_BEACON US(150)
#define KEEPALIVE_TIMEOUT US(3000000)

#define CCM(offset) MMIO(0x4000f000u, offset)
#define GPIOTE(offset) MMIO(0x40006000u, offset)
#define TIMER1(offset) MMIO(0x40009000u, offset)
#define PPI(offset) MMIO(0x4001f000u, offset)
#define P0_PIN_CNF(pin) MMIO(0x50000700u, 4u * (pin))
/* Roy's P0.26 is the Frame's gpiochip9 line 11, "nrf_time_sync", a host output. */
#define TIME_SYNC_PIN 26u

#define NUM_CHANNELS 37
#define RING_ENTRIES 64
#define RING_PACKET 136
#define NOTIFICATIONS 48
#define NOTIFICATION_DATA 24
#define IMU_ENTRIES 128
#define FRAMES 8
#define LOG_ID 26
#define LOG_CHUNK 4
#define LOG_ENTRIES 512
#define DOWNLINK_MAX 32 /* TL_HOST_MAX_PAYLOAD_LEN */
#define TL_ENTRIES 32
#define TL_BYTES 39
#define RX_WINDOWS 4
#define RX_SLOTS 5
#define BLE_TARGETS 2
#define BLE_SCAN_LAST_US 1920

struct rx_entry {
    uint32_t beacon;   /* Beacon index whose interval contained the packet */
    uint8_t channel;   /* Logical channel of that beacon */
    uint8_t address;   /* RXMATCH logical address, equal to the prefix */
    uint16_t offset;   /* Microseconds after the beacon's TXEN deadline */
    uint8_t packet[RING_PACKET]; /* S0, LENGTH, S1, payload */
};

/* Latest value of each controller notification, filled from decrypted uplinks. */
struct notification {
    uint32_t count;
    uint32_t beacon;
    uint8_t length;
    uint8_t reserved[3];
    uint8_t data[NOTIFICATION_DATA];
};

/* Every IMU notification, in arrival order. seq is the sample's index plus one. */
struct imu_entry {
    uint32_t seq;
    uint8_t data[IMU_SAMPLE];
    uint16_t reserved;
};

/* Everything the host needs each poll, written once per beacon interval. */
struct frame {
    uint32_t index;          /* frame number plus one */
    uint32_t beacons;
    uint32_t uplinks;
    uint32_t last_uplink;
    uint32_t rx_count;
    uint32_t imu_count;
    uint32_t imu_timestamp;  /* controller microseconds of the newest sample */
    uint32_t flags;          /* bit 0: orientation valid */
    float q[4];              /* w, x, y, z: controller frame to gravity-aligned world */
    float rate[3];           /* bias-corrected angular rate, world frame, rad/s */
    uint8_t input[12];       /* buttons, battery, touch[2], trigger/grip[3], stick[4], seen */
    uint32_t mic_failed;
    uint32_t crc_failed;
    float accel[3];          /* newest IMU sample, controller frame, g */
    float gyro[3];           /* newest IMU sample, controller frame, rad/s */
};

/* An uplink transport-layer frame: [TL header 0 (register)][TL header 1 (flags)][data]. */
struct tl_entry {
    uint32_t beacon;
    uint8_t length;            /* Bytes after the slot byte, before truncation */
    uint8_t data[TL_BYTES];
};

struct rx_window {
    uint32_t begin_us; /* RXEN relative to the beacon deadline */
    uint32_t end_us;
};

struct rx_timing {
    uint32_t count;
    uint32_t earliest_start_us;
    uint32_t latest_end_us;
    uint32_t max_payload;
};

struct ble_target {
    uint8_t advertiser[6];
    uint8_t reserved[2];
    uint32_t directed;
    uint32_t other;
    uint8_t last_target[6];
    uint8_t last_header;
    uint8_t last_channel;
};

struct mailbox {
    uint32_t magic;          /* 0x00 'PLSR' once the program runs */
    uint32_t host_id;        /* 0x04 Bonded network address */
    uint32_t session_nonce;  /* 0x08 Low 16 bits go into every beacon */
    uint32_t keepalive;      /* 0x0c Host increments at least every second */
    uint32_t beacon_count;   /* 0x10 */
    uint32_t accept_count;   /* 0x14 Beacons still to carry the accept */
    uint8_t accept[16];      /* 0x18 Connection-layer accept payload */
    uint32_t accept_length;  /* 0x28 */
    uint32_t rx_count;       /* 0x2c Entries written to the ring */
    uint32_t crc_failed;     /* 0x30 */
    uint32_t ack_slots;      /* 0x34 Slots to acknowledge when heard */
    uint32_t timestamp_base; /* 0x38 Microseconds for beacon zero */
    uint32_t status;         /* 0x3c Reason the program stopped */
    uint8_t device_key[16];  /* 0x40 Bonded per-device link key */
    uint32_t uplinks;        /* 0x50 Uplinks that passed the MIC check */
    uint32_t mic_failed;     /* 0x54 */
    uint32_t last_uplink;    /* 0x58 Beacon index of the latest uplink */
    uint32_t decrypt_slot;   /* 0x5c Endpoint whose uplinks Roy decrypts */
    uint32_t imu_count;      /* 0x60 IMU samples written to imu */
    uint32_t frame_count;    /* 0x64 Frames written to frames */
    int32_t timestamp_adjust;  /* 0x68 Target µs added to beacon timestamps; Roy slews to it (ADJUST_SLEW_PER_BEACON) */
    uint32_t beacon_timestamp; /* 0x6c Low word of the newest beacon's timestamp */
    /* Time sync: the latest rising edge on TIME_SYNC_PIN, captured by hardware. */
    uint32_t sync_beacon;    /* 0x70 Beacon whose TX deadline the edge is measured from */
    int32_t sync_cycles;     /* 0x74 64 MHz cycles from that deadline to the edge */
    uint32_t sync_timestamp; /* 0x78 Low word of that beacon's timestamp, adjustment included */
    uint32_t sync_seq;       /* 0x7c Edges captured; written last */
    struct rx_entry ring[RING_ENTRIES];               /* 0x80 */
    struct notification notifications[NOTIFICATIONS]; /* 0x2480 */
    struct imu_entry imu[IMU_ENTRIES];                /* 0x2b40 */
    struct frame frames[FRAMES];                      /* 0x3740 */
    uint32_t log_count;                               /* 0x3a80 Controller log chunks seen */
    uint8_t log[LOG_ENTRIES][LOG_CHUNK];              /* 0x3a84 Every controller log chunk */
    /* Downlink: a transport-layer register frame carried in the beacon after the
     * connection-layer [destination mask][ack mask]. The host fills it, then sets
     * dl_remaining to the number of beacons to repeat it in; the controller drops
     * repeats with the same register, sequence and direction. */
    uint32_t dl_mask;                                 /* 0x4284 Destination slots */
    uint32_t dl_remaining;                            /* 0x4288 Beacons still to carry it */
    uint32_t dl_length;                               /* 0x428c Data bytes */
    uint8_t dl_header[4];                             /* 0x4290 Register, flags (seq 0-3, bit 4 read) */
    uint8_t dl_data[DOWNLINK_MAX];                    /* 0x4294 */
    uint8_t tl_ignore[32];                            /* 0x42b4 Bitmap of TL header 0 values not to capture */
    uint32_t tl_count;                                /* 0x42d4 Frames written to tl */
    struct tl_entry tl[TL_ENTRIES];                   /* 0x42d8 */
    uint64_t rx_timestamps[RING_ENTRIES];             /* 0x4858 On-air beacon timestamps */
    uint32_t rx_window_count;                        /* 0x4a58 0 = continuous receive */
    struct rx_window rx_windows[RX_WINDOWS];         /* 0x4a5c */
    struct rx_timing rx_timing[RX_SLOTS];             /* 0x4a7c */
    uint32_t ble_target_count;                       /* 0x4acc, zero disables BLE sampling */
    struct ble_target ble_targets[BLE_TARGETS];      /* 0x4ad0 */
    uint32_t ble_valid;                              /* 0x4b00 */
    /* Probe mode, for finding the sparsest beacon pattern a waking Touch Plus answers
     * (docs/controller-switching.md). Every probe_period beacon intervals, transmit
     * probe_burst consecutive beacons, the first on a seek channel (0, 17, 36 in turn),
     * and receive through the interval after the last one. Other intervals are silent.
     * 0 = normal host. */
    uint32_t probe_period;                           /* 0x4b04 */
    uint32_t probe_burst;                            /* 0x4b08 */
    uint32_t probe_bursts;                           /* 0x4b0c Bursts sent */
};
static_assert(offsetof(struct mailbox, rx_timestamps) == 0x4858, "RX timestamp ring layout");

// The native packet test runs publish(), fusion_update() and write_frame() unchanged,
// without the Cortex-M entry point or memory-mapped radio peripherals.
#ifdef ROY_PACKET_TEST
static volatile struct mailbox mailbox, secondary;
static volatile uint8_t plain_packet[RING_PACKET + 4];
#else
__attribute__((section(".mailbox")))
static volatile struct mailbox mailbox;
/* Same layout for the second endpoint. Beacon control and the RX ring stay in mailbox. */
__attribute__((section(".secondary_mailbox")))
static volatile struct mailbox secondary;
static volatile uint8_t beacon_packet[64] __attribute__((aligned(4)));
static volatile uint8_t rx_packet[RING_PACKET + 4] __attribute__((aligned(4)));
static volatile uint8_t ble_packet[40] __attribute__((aligned(4)));
static volatile uint8_t plain_packet[RING_PACKET + 4] __attribute__((aligned(4)));
static volatile uint8_t ccm_scratch[272] __attribute__((aligned(4)));
/* nRF CCM configuration: key, 39-bit counter, direction, IV. */
static volatile uint8_t ccm_config[33] __attribute__((aligned(4)));

static const uint8_t frequencies[NUM_CHANNELS] = {
    4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 28, 30, 32, 34, 36, 38, 40, 42,
    44, 46, 48, 50, 52, 54, 56, 58, 60, 62, 64, 66, 68, 70, 72, 74, 76, 78,
};

static uint32_t keepalive_deadline;
static uint32_t last_keepalive;

#ifdef ROY_SPI_FRAMES
#define SPIS(offset) MMIO(0x40003000u, offset)
#define SPI_FRAME_MAGIC 0x3146544eu     /* "NTF1": the primary endpoint */
#define SPI_SECONDARY_MAGIC 0x3246544eu /* "NTF2": the secondary endpoint */
/* Most raw IMU samples per reply: 64 ms at one sample per 2 ms. The request
 * names the first sample the host still needs, so a reply usually carries a few. */
#define SPI_IMU_TAIL 32

/* Stock driver_cv transactions observed on this bus are at most 256 bytes.
 * Keep their entire reply zero and only expose our data after that prefix. */
static volatile struct {
    uint8_t padding[256];
    uint32_t magic;
    uint32_t token;
    struct frame frame;
    uint32_t imu_count;                     /* the endpoint's imu_count */
    uint32_t imu_first;                     /* imu[0] is sample imu_first + 1 */
    uint32_t imu_entries;                   /* entries filled: samples imu_first + 1 .. imu_count */
    struct imu_entry imu[SPI_IMU_TAIL];
} spi_reply;
/* magic, token, and the number of samples the host already has */
static volatile uint32_t spi_request[3];
static_assert(sizeof(struct frame) == 104, "SPI frame layout");
static_assert(sizeof(struct imu_entry) == 24, "SPI IMU entry layout");

static void spi_init(void) {
    /* SPIS0 pins and mode from the stock Roy firmware on the Frame. */
    SPIS(0x500) = 0;
    P0_PIN_CNF(27) = 0;
    P0_PIN_CNF(5) = 0;
    P0_PIN_CNF(4) = 0;
    P0_PIN_CNF(12) = 3u << 2; /* pull CSN up */
    SPIS(0x508) = 27; /* SCK */
    SPIS(0x50c) = 5;  /* MISO */
    SPIS(0x510) = 4;  /* MOSI */
    SPIS(0x514) = 12; /* CSN */
    SPIS(0x554) = 0;  /* mode 0, MSB first */
    SPIS(0x55c) = 0;
    SPIS(0x5c0) = 0;
    for (unsigned i = 0; i < sizeof spi_reply.padding; ++i) {
        spi_reply.padding[i] = 0;
    }
    spi_reply.magic = 0;
    SPIS(0x500) = 2;      /* ENABLE */
    SPIS(0x200) = 4;      /* END -> ACQUIRE, so DMA is idle when we inspect RX */
    SPIS(0x128) = 0;
    SPIS(0x024) = 1;      /* TASKS_ACQUIRE */
    while (!SPIS(0x128)) {
    }
    SPIS(0x128) = 0;
    SPIS(0x104) = 0;
    SPIS(0x534) = (uintptr_t)spi_request;
    SPIS(0x538) = sizeof spi_request;
    SPIS(0x544) = (uintptr_t)&spi_reply;
    SPIS(0x548) = sizeof spi_reply;
    SPIS(0x028) = 1;      /* TASKS_RELEASE */
}

static void spi_poll(void) {
    if (!SPIS(0x128)) {   /* EVENTS_ACQUIRED */
        return;
    }
    SPIS(0x128) = 0;
    SPIS(0x104) = 0;
    uint32_t magic = spi_request[0];
    volatile struct mailbox *endpoint = magic == SPI_FRAME_MAGIC       ? &mailbox
                                        : magic == SPI_SECONDARY_MAGIC ? &secondary
                                                                       : 0;
    uint32_t count = endpoint ? endpoint->frame_count : 0;
    if (SPIS(0x53c) == sizeof spi_request && count != 0) {
        /* This runs inside the radio loop's waits: keep it to a few dozen word copies. */
        const volatile uint32_t *src = (const volatile uint32_t *)&endpoint->frames[(count - 1) % FRAMES];
        volatile uint32_t *dst = (volatile uint32_t *)&spi_reply.frame;
        for (unsigned i = 0; i < sizeof spi_reply.frame / 4; ++i) {
            dst[i] = src[i];
        }
        /* The host checks each entry's seq, so a slot being rewritten is skipped, not misread. */
        uint32_t imu = endpoint->imu_count;
        uint32_t first = spi_request[2];
        if (first > imu) {
            first = imu; /* Roy restarted under the host */
        }
        if (imu - first > SPI_IMU_TAIL) {
            first = imu - SPI_IMU_TAIL;
        }
        spi_reply.imu_count = imu;
        spi_reply.imu_first = first;
        spi_reply.imu_entries = imu - first;
        for (uint32_t k = 0; k < imu - first; ++k) {
            const volatile uint32_t *from = (const volatile uint32_t *)&endpoint->imu[(first + k) % IMU_ENTRIES];
            volatile uint32_t *to = (volatile uint32_t *)&spi_reply.imu[k];
            for (unsigned i = 0; i < sizeof(struct imu_entry) / 4; ++i) {
                to[i] = from[i];
            }
        }
        spi_reply.token = spi_request[1];
        spi_reply.magic = magic;
    }
    SPIS(0x440) = 3;      /* clear OVERREAD/OVERFLOW */
    __asm volatile("dmb" ::: "memory");
    SPIS(0x028) = 1;
}
#endif

/* The beacon the time-sync edges are measured from. */
static uint32_t sync_ref_beacon;
static uint32_t sync_ref_start;
static uint32_t sync_ref_timestamp;
static int sync_ref_valid;

/* GPIOTE IN[0] on the sync pin's rising edge -> PPI CH0 -> TIMER1 CAPTURE[0], free running at 16 MHz. */
static void time_sync_init(void) {
    P0_PIN_CNF(TIME_SYNC_PIN) = 0;  /* input, buffer connected, no pull */
    TIMER1(0x004) = 1;              /* TASKS_STOP */
    TIMER1(0x504) = 0;              /* MODE: timer */
    TIMER1(0x508) = 3;              /* BITMODE: 32-bit */
    TIMER1(0x510) = 0;              /* PRESCALER: 16 MHz */
    TIMER1(0x00c) = 1;              /* TASKS_CLEAR */
    GPIOTE(0x510) = 1u | (TIME_SYNC_PIN << 8) | (1u << 16); /* CONFIG[0]: event, LoToHi */
    GPIOTE(0x100) = 0;              /* EVENTS_IN[0] */
    PPI(0x510) = 0x40006100u;       /* CH[0].EEP: GPIOTE EVENTS_IN[0] */
    PPI(0x514) = 0x40009040u;       /* CH[0].TEP: TIMER1 TASKS_CAPTURE[0] */
    PPI(0x504) = 1;                 /* CHENSET: CH0 */
    TIMER1(0x000) = 1;              /* TASKS_START */
    mailbox.sync_seq = 0;
}

/* Convert a captured edge to DWT cycles: sample TIMER1 and the DWT counter together. */
static void time_sync_poll(void) {
    if (!GPIOTE(0x100)) {
        return;
    }
    GPIOTE(0x100) = 0;
    uint32_t now = DWT_CYCLES;
    TIMER1(0x044) = 1; /* TASKS_CAPTURE[1] */
    uint32_t edge = now - (TIMER1(0x544) - TIMER1(0x540)) * 4u;
    if (!sync_ref_valid) {
        return;
    }
    mailbox.sync_beacon = sync_ref_beacon;
    mailbox.sync_cycles = (int32_t)(edge - sync_ref_start);
    mailbox.sync_timestamp = sync_ref_timestamp;
    mailbox.sync_seq = mailbox.sync_seq + 1;
}

static void reset_roy(uint32_t reason) {
    mailbox.status = reason;
    RADIO(0x010) = 1; /* TASKS_DISABLE */
    AIRCR = 0x05fa0004;
    for (;;) {
    }
}

static void service(void) {
#ifdef ROY_SPI_FRAMES
    spi_poll();
#endif
    time_sync_poll();
    uint32_t now = DWT_CYCLES;
    if (mailbox.keepalive != last_keepalive) {
        last_keepalive = mailbox.keepalive;
        keepalive_deadline = now + KEEPALIVE_TIMEOUT;
    } else if ((int32_t)(now - keepalive_deadline) >= 0) {
        reset_roy(1); /* The SWD host went away; return to the stock image */
    }
    if (WDT(0x400)) { /* RUNSTATUS */
        uint32_t enabled = WDT(0x508);
        for (unsigned slot = 0; slot < 8; ++slot) {
            if (enabled & (1u << slot)) {
                WDT(0x600 + 4 * slot) = 0x6e524635u;
            }
        }
    }
}

static int before(uint32_t deadline) {
    return (int32_t)(DWT_CYCLES - deadline) < 0;
}

/* service() can take tens of µs (an SPI reply copy); never start it so close to a
 * radio deadline that it would delay the beacon. */
#define SERVICE_MARGIN US(50)

static void wait_until(uint32_t deadline) {
    while (before(deadline - SERVICE_MARGIN)) {
        service();
    }
    while (before(deadline)) {
    }
}

static void radio_disable(void) {
    RADIO(0x110) = 0;
    RADIO(0x010) = 1; /* TASKS_DISABLE */
    while (!RADIO(0x110)) {
    }
}

static void radio_pulsar(uint32_t host_id) {
    RADIO(0x510) = 1;          /* MODE: Nordic 2 Mbit */
    RADIO(0x514) = 0x00100108; /* PCNF0: LFLEN 8, S0LEN 1, S1INCL */
    RADIO(0x518) = 0x01040082; /* PCNF1: MAXLEN 130, BALEN 4, big endian */
    RADIO(0x51c) = host_id;    /* BASE0 */
    RADIO(0x520) = host_id;    /* BASE1 */
    RADIO(0x524) = 0x030201f0; /* PREFIX0: beacon, then device slots 0-2 */
    RADIO(0x528) = 0x00000504; /* PREFIX1: device slots 3-4 */
    RADIO(0x52c) = 0;          /* TXADDRESS: beacon */
    RADIO(0x530) = 0x3e;       /* RXADDRESSES: device prefixes 1-5 */
    RADIO(0x534) = 3;          /* CRCCNF: 3 bytes including address */
    RADIO(0x538) = 0x108421;
    RADIO(0x53c) = 0xffffff;
    RADIO(0x50c) = 4;          /* TXPOWER: +4 dBm */
    RADIO(0x650) = 1;          /* MODECNF0: fast ramp-up */
    RADIO(0x200) = 3;          /* SHORTS: READY_START, END_DISABLE */
}

/* A passive sample on a BLE primary advertising channel. The caller reserves
 * time after the final Pulsar window and restores the RADIO before the beacon. */
static void scan_ble(uint32_t channel, uint32_t deadline) {
    static const uint8_t frequencies[] = {2, 26, 80};
    RADIO(0x510) = 3;          /* BLE 1 Mbit */
    RADIO(0x514) = 0x00000108; /* 8-bit LENGTH and one-byte S0 */
    RADIO(0x518) = 0x02030025; /* Whitening, 3-byte BASE + prefix, max payload 37 */
    RADIO(0x51c) = 0x89bed600; /* Advertising access address 0x8e89bed6 */
    RADIO(0x524) = 0x8e;
    RADIO(0x530) = 1;
    RADIO(0x534) = 0x103;      /* 3-byte CRC, skip access address */
    RADIO(0x538) = 0x65b;
    RADIO(0x53c) = 0x555555;
    RADIO(0x554) = channel + 37; /* DATAWHITEIV */
    RADIO(0x508) = frequencies[channel];
    RADIO(0x504) = (uintptr_t)ble_packet;
    RADIO(0x10c) = 0;
    RADIO(0x110) = 0;
    RADIO(0x004) = 1;
    while (!RADIO(0x110) && before(deadline)) service();
    if (!RADIO(0x110)) {
        radio_disable();
        return;
    }
    if (!RADIO(0x10c) || !RADIO(0x400)) return;
    ++mailbox.ble_valid;
    uint8_t header = ble_packet[0];
    uint8_t type = header & 0xf;
    uint8_t length = ble_packet[1] & 0x3f;
    /* Legacy advertising PDUs with AdvA first. */
    if ((type != 0 && type != 1 && type != 2 && type != 4 && type != 6) || length < 6) return;
    for (unsigned i = 0; i < mailbox.ble_target_count; ++i) {
        volatile struct ble_target *target = &mailbox.ble_targets[i];
        unsigned j = 0;
        while (j < 6 && target->advertiser[j] == ble_packet[2 + j]) ++j;
        if (j != 6) continue;
        if (type == 1 && length == 12) {
            for (j = 0; j < 6; ++j) target->last_target[j] = ble_packet[8 + j];
            target->last_header = header;
            target->last_channel = (uint8_t)(channel + 37);
            ++target->directed;
        } else {
            ++target->other;
        }
    }
}

/* Timestamp of the current beacon interval; uplinks in it are bound to this value. */
static uint64_t beacon_timestamp;

/*
 * The controller's time translator (Elk time_translator.c, 0x25580) rejects a beacon
 * whose timestamp moved backwards, or whose delta differs from its local clock's by
 * more than 50 us + 50 ppm since the last accepted beacon. Rejected beacons do not
 * move its reference, so a jump of J us is ignored for about J/50 seconds, and the LED
 * phase stays where it was. Slew the adjustment instead: at most this much per beacon,
 * which still passes if the controller misses four beacons in a row.
 */
#define ADJUST_SLEW_PER_BEACON 10
static int32_t applied_adjust;
static int sent_accept;

static void build_beacon(uint32_t index, uint8_t channel, uint8_t acks) {
    volatile uint8_t *p = beacon_packet;
    uint32_t cl_length = 2;
    int32_t step = mailbox.timestamp_adjust - applied_adjust;
    /* Before the first accept there is no controller using this timebase. */
    if (sent_accept) {
        if (step > ADJUST_SLEW_PER_BEACON) {
            step = ADJUST_SLEW_PER_BEACON;
        } else if (step < -ADJUST_SLEW_PER_BEACON) {
            step = -ADJUST_SLEW_PER_BEACON;
        }
    }
    applied_adjust += step;
    uint64_t timestamp = (uint64_t)mailbox.timestamp_base + (uint64_t)index * 2000u +
                         (uint64_t)(int64_t)applied_adjust;
    beacon_timestamp = timestamp;
    mailbox.beacon_timestamp = (uint32_t)timestamp;
    uint32_t nonce = mailbox.session_nonce;

    p[0] = 4; /* S0: Pulsar data header */
    p[2] = 0; /* S1 placeholder, not transmitted */
    /* All 37 channels in the map, no auxiliary beacon. */
    p[3] = 0xf8;
    p[4] = 0xff;
    p[5] = 0xff;
    p[6] = 0xff;
    p[7] = 0xff;
    p[8] = channel;
    p[9] = (uint8_t)nonce;
    p[10] = (uint8_t)(nonce >> 8);
    for (unsigned i = 0; i < 6; ++i) {
        p[11 + i] = (uint8_t)(timestamp >> (8 * i));
    }
    if (!mailbox.accept_count && mailbox.dl_remaining) {
        uint32_t length = mailbox.dl_length;
        if (length > DOWNLINK_MAX) {
            length = DOWNLINK_MAX;
        }
        p[17] = (uint8_t)mailbox.dl_mask;
        p[18] = acks;
        p[19] = mailbox.dl_header[0];
        p[20] = mailbox.dl_header[1];
        for (unsigned i = 0; i < length; ++i) {
            p[21 + i] = mailbox.dl_data[i];
        }
        cl_length = 4 + length;
        --mailbox.dl_remaining;
    } else if (mailbox.accept_count) {
        sent_accept = 1;
        cl_length = mailbox.accept_length;
        if (cl_length > 16) {
            cl_length = 16;
        }
        for (unsigned i = 0; i < cl_length; ++i) {
            p[17 + i] = mailbox.accept[i];
        }
        p[18] = acks;
        --mailbox.accept_count;
    } else {
        p[17] = 0;    /* No downlink destination */
        p[18] = acks; /* Uplink acknowledgements by slot */
    }
    p[1] = (uint8_t)(14 + cl_length);
}

static void store(uint32_t beacon, uint8_t channel, uint32_t start) {
    uint32_t index = mailbox.rx_count;
    unsigned slot = index % RING_ENTRIES;
    volatile struct rx_entry *entry = &mailbox.ring[slot];
    unsigned length = rx_packet[1] + 3u;
    if (length > RING_PACKET) {
        length = RING_PACKET;
    }
    entry->beacon = beacon;
    entry->channel = channel;
    entry->address = (uint8_t)RADIO(0x408); /* RXMATCH */
    entry->offset = (uint16_t)((DWT_CYCLES - start) / 64u);
    for (unsigned i = 0; i < length; ++i) {
        entry->packet[i] = rx_packet[i];
    }
    mailbox.rx_timestamps[slot] = beacon_timestamp;
    mailbox.rx_count = index + 1;
}

static void ccm_init(void) {
    CCM(0x500) = 2;                       /* ENABLE */
    CCM(0x504) = 0x01010001;              /* Decrypt, 2 Mbit, 8-bit length */
    CCM(0x508) = (uintptr_t)ccm_config;   /* CNFPTR */
    CCM(0x50c) = (uintptr_t)rx_packet;    /* INPTR */
    CCM(0x510) = (uintptr_t)plain_packet; /* OUTPTR */
    CCM(0x514) = (uintptr_t)ccm_scratch;  /* SCRATCHPTR */
    CCM(0x518) = 0xfb;                    /* MAXPACKETSIZE */
    CCM(0x200) = 1;                       /* SHORTS: ENDKSGEN_CRYPT */
}

/* Decrypt with the legacy nonce: counter zero and the beacon's timestamp IV. */
static int decrypt_uplink(const volatile struct mailbox *endpoint) {
    uint64_t iv = beacon_timestamp & 0xffffffffffffull;
    iv |= (uint64_t)(mailbox.session_nonce & 0xffff) << 48;
    for (unsigned i = 0; i < 16; ++i) {
        ccm_config[i] = endpoint->device_key[i];
    }
    for (unsigned i = 16; i < 25; ++i) {
        ccm_config[i] = 0;
    }
    for (unsigned i = 0; i < 8; ++i) {
        ccm_config[25 + i] = (uint8_t)(iv >> (8 * i));
    }
    CCM(0x100) = 0;
    CCM(0x104) = 0;
    CCM(0x108) = 0;
    CCM(0x000) = 1; /* TASKS_KSGEN, then CRYPT through the shortcut */
    while (!CCM(0x104) && !CCM(0x108)) {
    }
    return CCM(0x104) && !CCM(0x108) && CCM(0x400);
}

#endif  // ROY_PACKET_TEST

/* Complementary (Mahony) filter; see tracking/imu_fusion.py for the derivation of the constants. */
#define GYRO_SCALE (3.14159265f / 180.0f / 8.192f) /* rad/s per count */
#define ACCEL_SCALE (1.0f / 1000.0f)              /* g per count */
#define KP 1.0f
#define KP_SETTLING 10.0f
#define ACCEL_GATE 0.08f
#define STILL_RATE 0.0349f /* 2 deg/s */
#define STILL_SECONDS 0.4f
#define BIAS_RATE 0.5f

struct fusion {
    float q[4];
    float bias[3];
    float rate[3];
    float accel[3]; /* newest sample, controller frame, g */
    float gyro[3];  /* newest sample, controller frame, rad/s, not bias-corrected */
    float still_for;
    float elapsed;
    uint32_t last_timestamp;
    uint32_t last_beacon; /* beacon interval that carried the newest sample */
    uint8_t initialized;
    uint8_t has_timestamp;
};

static struct fusion primary_fusion, secondary_fusion;

static float fsqrt(float x) { return __builtin_sqrtf(x); }

static void rotate(const float q[4], int inverse, const float v[3], float out[3]) {
    float w = q[0], x = inverse ? -q[1] : q[1], y = inverse ? -q[2] : q[2], z = inverse ? -q[3] : q[3];
    float cx = y * v[2] - z * v[1], cy = z * v[0] - x * v[2], cz = x * v[1] - y * v[0];
    out[0] = v[0] + 2 * (w * cx + y * cz - z * cy);
    out[1] = v[1] + 2 * (w * cy + z * cx - x * cz);
    out[2] = v[2] + 2 * (w * cz + x * cy - y * cx);
}

static void fusion_reset(struct fusion *fusion) {
    volatile uint8_t *bytes = (volatile uint8_t *)fusion;
    for (unsigned i = 0; i < sizeof *fusion; ++i) {
        bytes[i] = 0;
    }
    fusion->q[0] = 1;
}

static void fusion_update(struct fusion *fusion, const volatile uint8_t *data) {
    uint32_t timestamp = data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
    int16_t raw[6];
    for (int i = 0; i < 6; ++i) {
        raw[i] = (int16_t)(data[6 + 2 * i] | data[7 + 2 * i] << 8);
    }
    /* Factory axis permutation: controller (x, y, z) = raw (x, -z, y). */
    float a[3] = {raw[0] * ACCEL_SCALE, -raw[2] * ACCEL_SCALE, raw[1] * ACCEL_SCALE};
    float g[3] = {raw[3] * GYRO_SCALE, -raw[5] * GYRO_SCALE, raw[4] * GYRO_SCALE};
    for (int i = 0; i < 3; ++i) {
        fusion->accel[i] = a[i];
        fusion->gyro[i] = g[i];
    }

    float dt = 0;
    if (fusion->has_timestamp) {
        uint32_t delta = timestamp - fusion->last_timestamp;
        dt = delta < 100000u ? (float)delta * 1e-6f : 0;
    }
    fusion->last_timestamp = timestamp;
    fusion->has_timestamp = 1;
    float norm = fsqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
    if (!fusion->initialized) {
        if (norm > 0.8f && norm < 1.2f) {
            /* Shortest rotation taking the measured up vector onto +Y. */
            float ux = a[0] / norm, uy = a[1] / norm, uz = a[2] / norm;
            float q[4] = {1 + uy, -uz, 0, ux};
            if (q[0] < 1e-4f) {
                q[0] = 0, q[1] = 1, q[2] = 0, q[3] = 0;
            }
            float n = fsqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            for (int i = 0; i < 4; ++i) {
                fusion->q[i] = q[i] / n;
            }
            fusion->initialized = 1;
        }
        return;
    }

    float w[3];
    for (int i = 0; i < 3; ++i) {
        w[i] = g[i] - fusion->bias[i];
        fusion->rate[i] = w[i];
    }
    float speed = fsqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    float error = norm > 1 ? norm - 1 : 1 - norm;
    int steady = error < ACCEL_GATE;
    fusion->still_for = steady && speed < STILL_RATE ? fusion->still_for + dt : 0;
    if (fusion->still_for > STILL_SECONDS && dt > 0) {
        float k = BIAS_RATE * dt;
        for (int i = 0; i < 3; ++i) {
            fusion->bias[i] += k * w[i];
        }
    }
    if (steady && dt > 0) {
        static const float world_up[3] = {0, 1, 0};
        float up[3];
        rotate(fusion->q, 1, world_up, up);
        float m[3] = {a[0] / norm, a[1] / norm, a[2] / norm};
        float gain = fusion->elapsed < 1.0f ? KP_SETTLING : KP;
        w[0] += gain * (m[1] * up[2] - m[2] * up[1]);
        w[1] += gain * (m[2] * up[0] - m[0] * up[2]);
        w[2] += gain * (m[0] * up[1] - m[1] * up[0]);
    }
    fusion->elapsed += dt;
    /* q += dt/2 * q (x) (0, w), then normalize. */
    float *q = fusion->q;
    float h = 0.5f * dt;
    float dq[4] = {
        -q[1] * w[0] - q[2] * w[1] - q[3] * w[2],
        q[0] * w[0] + q[2] * w[2] - q[3] * w[1],
        q[0] * w[1] - q[1] * w[2] + q[3] * w[0],
        q[0] * w[2] + q[1] * w[1] - q[2] * w[0],
    };
    for (int i = 0; i < 4; ++i) {
        q[i] += h * dq[i];
    }
    float n = fsqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (int i = 0; i < 4; ++i) {
        q[i] /= n;
    }
}

static void write_frame(volatile struct mailbox *endpoint, const struct fusion *fusion) {
    uint32_t number = endpoint->frame_count;
    volatile struct frame *frame = &endpoint->frames[number % FRAMES];
    frame->index = 0;
    frame->beacons = mailbox.beacon_count;
    frame->uplinks = endpoint->uplinks;
    frame->last_uplink = endpoint->last_uplink;
    frame->rx_count = mailbox.rx_count;
    frame->imu_count = endpoint->imu_count;
    frame->imu_timestamp = fusion->last_timestamp;
    frame->flags = fusion->initialized && fusion->elapsed > 0.5f;
    for (int i = 0; i < 4; ++i) {
        frame->q[i] = fusion->q[i];
    }
    float world[3];
    rotate(fusion->q, 0, fusion->rate, world);
    for (int i = 0; i < 3; ++i) {
        frame->rate[i] = world[i];
    }
    /* Raw notification bytes; the host decodes them with pulsar/touch_input.py. */
    static const uint8_t ids[5] = {4, 0, 9, 3, 2};
    static const uint8_t sizes[5] = {1, 1, 2, 3, 4};
    unsigned at = 0;
    uint8_t seen = 0;
    for (unsigned k = 0; k < 5; ++k) {
        volatile struct notification *n = &endpoint->notifications[ids[k]];
        if (n->count) {
            seen |= (uint8_t)(1u << k);
        }
        for (unsigned i = 0; i < sizes[k]; ++i) {
            frame->input[at++] = n->data[i];
        }
    }
    frame->input[11] = seen;
    frame->mic_failed = endpoint->mic_failed;
    frame->crc_failed = mailbox.crc_failed;
    for (int i = 0; i < 3; ++i) {
        frame->accel[i] = fusion->accel[i];
        frame->gyro[i] = fusion->gyro[i];
    }
    frame->index = number + 1;
    endpoint->frame_count = number + 1;
}

/* Split the connection-layer payload into notification chunks. */
static void publish(volatile struct mailbox *endpoint, struct fusion *fusion, uint32_t beacon, uint8_t slot) {
    unsigned length = plain_packet[1];
    volatile uint8_t *payload = plain_packet + 3;
    if (length < 3 || payload[0] != slot) {
        return;
    }
    uint8_t register_id = payload[1];
    if (!(endpoint->tl_ignore[register_id >> 3] & (1u << (register_id & 7)))) {
        uint32_t index = endpoint->tl_count;
        volatile struct tl_entry *entry = &endpoint->tl[index % TL_ENTRIES];
        entry->beacon = beacon;
        entry->length = (uint8_t)(length - 1);
        for (unsigned i = 0; i < TL_BYTES; ++i) {
            entry->data[i] = i + 1 < length ? payload[1 + i] : 0;
        }
        endpoint->tl_count = index + 1;
    }
    unsigned offset = 3;
    // Some Touch Plus uplinks have four extra bytes before the first full
    // IMU report. Prefer a valid normal chunk even if its data contains
    // the same marker. Decide before publishing any notifications.
    if (length >= 7 + 2 + IMU_SAMPLE && (payload[2] & 0x40)) {
        const unsigned size = (payload[3] >> 5) | (unsigned)(payload[4] & 7) << 3;
        const bool normal = (payload[4] & 0x80) && 5 + size <= length;
        if (!normal && payload[7] == 0x41 && payload[8] == 0x82) offset = 7;
    }
    while (offset + 2 <= length) {
        uint8_t first = payload[offset];
        uint8_t second = payload[offset + 1];
        if (!(second & 0x80)) {
            break;
        }
        unsigned chunk = (unsigned)(first >> 5) | (unsigned)(second & 7) << 3;
        unsigned id = (first & 0x1fu) | (unsigned)(second >> 3 & 1) << 5;
        offset += 2;
        if (offset + chunk > length) {
            break;
        }
        if (id < NOTIFICATIONS) {
            volatile struct notification *entry = &endpoint->notifications[id];
            unsigned stored = chunk < NOTIFICATION_DATA ? chunk : NOTIFICATION_DATA;
            for (unsigned i = 0; i < stored; ++i) {
                entry->data[i] = payload[offset + i];
            }
            entry->length = (uint8_t)chunk;
            entry->beacon = beacon;
            entry->count = entry->count + 1;
        }
        if (id == LOG_ID && chunk <= LOG_CHUNK) {
            uint32_t index = endpoint->log_count;
            for (unsigned i = 0; i < LOG_CHUNK; ++i) {
                endpoint->log[index % LOG_ENTRIES][i] = i < chunk ? payload[offset + i] : 0;
            }
            endpoint->log_count = index + 1;
        }
        int short_imu = id == IMU_SHORT_ID && chunk == IMU_SHORT_SAMPLE;
        if (short_imu || (id == IMU_ID && chunk == IMU_SAMPLE)) {
            uint8_t expanded[IMU_SAMPLE];
            const volatile uint8_t *data = payload + offset;
            if (short_imu) {
                imu_expand(data, fusion->has_timestamp, fusion->last_timestamp, beacon - fusion->last_beacon, expanded);
                data = expanded;
            }
            fusion->last_beacon = beacon;
            uint32_t index = endpoint->imu_count;
            volatile struct imu_entry *sample = &endpoint->imu[index % IMU_ENTRIES];
            sample->seq = 0;
            for (unsigned i = 0; i < IMU_SAMPLE; ++i) {
                sample->data[i] = data[i];
            }
            sample->seq = index + 1;
            endpoint->imu_count = index + 1;
            fusion_update(fusion, data);
        }
        offset += chunk;
    }
}

#ifndef ROY_PACKET_TEST
/* POLL latency, radio shutdown and software overhead make these approximate.
 * Nordic 2 Mbit without whitening: preamble (2), address (5), S0/LEN (2), CRC (3). */
static void observe_rx(uint32_t address, uint32_t start, uint32_t end) {
    if (address < 1 || address > RX_SLOTS) return;
    volatile struct rx_timing *timing = &mailbox.rx_timing[address - 1];
    uint32_t end_us = (end - start) / 64u;
    uint32_t payload = rx_packet[1];
    uint32_t airtime = (12u + payload) * 4u;
    uint32_t start_us = end_us > airtime ? end_us - airtime : 0;
    if (start_us < timing->earliest_start_us) timing->earliest_start_us = start_us;
    if (end_us > timing->latest_end_us) timing->latest_end_us = end_us;
    if (payload > timing->max_payload) timing->max_payload = payload;
    ++timing->count;
}

static uint8_t receive_until(uint32_t deadline, uint32_t beacon, uint8_t channel, uint32_t start) {
    uint8_t heard = 0;
    RADIO(0x504) = (uintptr_t)rx_packet;
    while (before(deadline - US(60))) {
        RADIO(0x10c) = 0; /* EVENTS_END */
        RADIO(0x110) = 0; /* EVENTS_DISABLED */
        RADIO(0x004) = 1; /* TASKS_RXEN */
        while (!RADIO(0x110) && before(deadline)) {
            service();
        }
        if (!RADIO(0x110)) {
            radio_disable();
            break;
        }
        uint32_t end = DWT_CYCLES;
        if (!RADIO(0x10c)) {
            continue;
        }
        if (!RADIO(0x400)) { /* CRCSTATUS */
            ++mailbox.crc_failed;
            continue;
        }
        uint32_t address = RADIO(0x408);
        observe_rx(address, start, end);
        uint32_t slot = address - 1;
        if (address >= 2 && address <= 5) {
            volatile struct mailbox *endpoint = 0;
            struct fusion *fusion = 0;
            if (slot == mailbox.decrypt_slot) {
                endpoint = &mailbox;
                fusion = &primary_fusion;
            } else if (slot == secondary.decrypt_slot) {
                endpoint = &secondary;
                fusion = &secondary_fusion;
            }
            if (endpoint && decrypt_uplink(endpoint)) {
                heard |= (uint8_t)(1u << slot);
                ++endpoint->uplinks;
                endpoint->last_uplink = beacon;
                publish(endpoint, fusion, beacon, (uint8_t)slot);
                continue;
            }
            if (endpoint) {
                ++endpoint->mic_failed;
            }
        }
        store(beacon, channel, start);
    }
    return heard;
}

static void reset_endpoint(volatile struct mailbox *endpoint, struct fusion *fusion) {
    endpoint->uplinks = 0;
    endpoint->last_uplink = 0;
    endpoint->mic_failed = 0;
    endpoint->imu_count = 0;
    endpoint->frame_count = 0;
    endpoint->log_count = 0;
    endpoint->tl_count = 0;
    for (unsigned i = 0; i < sizeof endpoint->tl_ignore; ++i) {
        endpoint->tl_ignore[i] = 0;
    }
    for (unsigned id = 0; id < NOTIFICATIONS; ++id) {
        endpoint->notifications[id].count = 0;
    }
    fusion_reset(fusion);
}

extern "C" [[noreturn]] void host_run(void);

/* Entry point: enable the FPU (CPACR CP10/CP11) before any code that may use it. */
extern "C" __attribute__((section(".text.entry"), naked))
void host(void) {
    __asm volatile(
        "cpsid i\n"
        "movw r0, #0xed88\n"
        "movt r0, #0xe000\n"
        "ldr r1, [r0]\n"
        "orr r1, r1, #0xf00000\n"
        "str r1, [r0]\n"
        "dsb\n"
        "isb\n"
        "b host_run\n");
}

__attribute__((used))
void host_run(void) {
    DEMCR |= 1u << 24;
    DWT_CONTROL |= 1;
    mailbox.magic = 0;
    mailbox.status = 0;
    mailbox.beacon_count = 0;
    mailbox.rx_count = 0;
    mailbox.crc_failed = 0;
    for (unsigned i = 0; i < RX_SLOTS; ++i) {
        mailbox.rx_timing[i].count = 0;
        mailbox.rx_timing[i].earliest_start_us = UINT32_MAX;
        mailbox.rx_timing[i].latest_end_us = 0;
        mailbox.rx_timing[i].max_payload = 0;
    }
    uint32_t window_count = mailbox.rx_window_count;
    uint32_t ble_count = mailbox.ble_target_count;
    if (window_count > RX_WINDOWS || ble_count > BLE_TARGETS ||
        (ble_count && (!window_count || mailbox.rx_windows[window_count - 1].end_us > 1550))) {
        reset_roy(3);
    }
    mailbox.ble_valid = 0;
    for (unsigned i = 0; i < ble_count; ++i) {
        mailbox.ble_targets[i].directed = 0;
        mailbox.ble_targets[i].other = 0;
    }
    reset_endpoint(&mailbox, &primary_fusion);
    reset_endpoint(&secondary, &secondary_fusion);
    mailbox.dl_remaining = 0;
    applied_adjust = mailbox.timestamp_adjust;
    sent_accept = 0;
    last_keepalive = mailbox.keepalive;
    keepalive_deadline = DWT_CYCLES + KEEPALIVE_TIMEOUT;

    CLOCK(0x100) = 0;
    CLOCK(0x000) = 1; /* HFXO for an accurate beacon period */
    while ((CLOCK(0x40c) & 0x10001u) != 0x10001u) {
        service();
    }

    uint32_t host_id = mailbox.host_id;
    if (!host_id) {
        reset_roy(2);
    }
    RADIO(0xffc) = 0;
    RADIO(0xffc) = 1;          /* POWER cycle to a known state */
    radio_pulsar(host_id);
    ccm_init();
    time_sync_init();
#ifdef ROY_SPI_FRAMES
    spi_init();
#endif
    uint8_t hop = (uint8_t)((host_id & 0xff) % 11 + 5);
    uint8_t channel = 0;
    uint8_t acks = 0;
    mailbox.magic = 0x504c5352;

    uint32_t next = DWT_CYCLES + US(10000);
    static const uint8_t seek_channels[3] = {0, 17, 36};
    uint32_t probe_period = mailbox.probe_period;
    uint32_t probe_burst = mailbox.probe_burst;
    if (probe_period && (probe_burst < 1 || probe_burst + 1 > probe_period)) {
        reset_roy(3);
    }
    for (uint32_t beacon = 0;; ++beacon) {
        if (probe_period) {
            uint32_t phase = beacon % probe_period;
            if (phase == 0) {
                channel = seek_channels[(beacon / probe_period) % 3];
                ++mailbox.probe_bursts;
            }
            if (phase >= probe_burst) {
                /* Silent interval; the one right after the burst still listens. */
                uint32_t start = next;
                RADIO(0x508) = frequencies[channel];
                next += BEACON_PERIOD;
                mailbox.beacon_count = beacon + 1;
                if (phase == probe_burst) {
                    receive_until(next - RX_STOP_BEFORE_BEACON, beacon, channel, start);
                } else {
                    wait_until(next - US(200));
                }
                channel = (uint8_t)((channel + hop) % NUM_CHANNELS);
                continue;
            }
        }
        build_beacon(beacon, channel, acks & (uint8_t)mailbox.ack_slots);
        RADIO(0x508) = frequencies[channel];
        RADIO(0x504) = (uintptr_t)beacon_packet;
        RADIO(0x52c) = 0;
        RADIO(0x110) = 0;
        wait_until(next - TX_RAMP);
        RADIO(0x000) = 1; /* TASKS_TXEN, timed by the busy wait above */
        uint32_t start = next;
        sync_ref_beacon = beacon;
        sync_ref_start = start;
        sync_ref_timestamp = (uint32_t)beacon_timestamp;
        sync_ref_valid = 1;
        while (!RADIO(0x110)) {
        }
        mailbox.beacon_count = beacon + 1;

        next += BEACON_PERIOD;
        uint8_t heard = 0;
        if (!window_count) {
            heard = receive_until(next - RX_STOP_BEFORE_BEACON, beacon, channel, start);
        } else {
            for (unsigned i = 0; i < window_count; ++i) {
                wait_until(start + US(mailbox.rx_windows[i].begin_us));
                heard |= receive_until(start + US(mailbox.rx_windows[i].end_us), beacon, channel, start);
            }
        }
        write_frame(&mailbox, &primary_fusion);
        if (secondary.decrypt_slot) {
            write_frame(&secondary, &secondary_fusion);
        }
        if (ble_count && before(start + US(BLE_SCAN_LAST_US - 240))) {
            scan_ble(beacon % 3, start + US(BLE_SCAN_LAST_US));
            radio_pulsar(host_id);
        }
        /* Slot 0 is connection negotiation and is never acknowledged. */
        acks = (uint8_t)(heard & ~1u);
        channel = (uint8_t)((channel + hop) % NUM_CHANNELS);
    }
}

#endif  // ROY_PACKET_TEST

static_assert(__builtin_offsetof(struct mailbox, imu_count) == 0x60, "mailbox layout");
static_assert(__builtin_offsetof(struct mailbox, sync_seq) == 0x7c, "mailbox layout");
static_assert(__builtin_offsetof(struct mailbox, ring) == 0x80, "mailbox layout");
static_assert(__builtin_offsetof(struct mailbox, notifications) == 0x2480, "mailbox layout");
static_assert(__builtin_offsetof(struct mailbox, imu) == 0x2b40, "mailbox layout");
static_assert(sizeof(struct imu_entry) == 24, "imu entry layout");
static_assert(__builtin_offsetof(struct mailbox, frames) == 0x3740, "mailbox layout");
static_assert(sizeof(struct frame) == 104, "frame layout");
static_assert(__builtin_offsetof(struct mailbox, log_count) == 0x3a80, "mailbox layout");
static_assert(__builtin_offsetof(struct mailbox, dl_mask) == 0x4284, "mailbox layout");
static_assert(__builtin_offsetof(struct mailbox, tl_count) == 0x42d4, "mailbox layout");
static_assert(sizeof(struct tl_entry) == 44, "tl entry layout");

static_assert(offsetof(struct mailbox, rx_window_count) == 0x4a58, "RX window layout");
static_assert(offsetof(struct mailbox, rx_timing) == 0x4a7c, "RX timing layout");

static_assert(offsetof(struct mailbox, ble_target_count) == 0x4acc, "BLE scan layout");
static_assert(sizeof(struct ble_target) == 24, "BLE target layout");
