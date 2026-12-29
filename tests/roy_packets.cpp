// Issue #4. Feed Roy the same motion and button changes on both firmware formats.
#include <cassert>

#define ROY_PACKET_TEST
#include "../roy/host.cpp"

static void put16(volatile uint8_t *dst, int value) {
    dst[0] = value;
    dst[1] = value >> 8;
}

static void report(volatile struct mailbox *endpoint, fusion *filter, unsigned beacon, unsigned time,
                   bool compact, bool truncated = false) {
    const unsigned size = (compact ? 14 : 18) - truncated;
    plain_packet[1] = 5 + size + 3;
    auto *p = plain_packet + 3;
    p[0] = 1;  // slot
    p[1] = p[2] = 0;
    p[3] = (compact ? 28 : 1) | ((size & 7) << 5);
    p[4] = 0x80 | (size >> 3);
    put16(p + 5, time);
    if (!compact) {
        put16(p + 7, time >> 16);
        put16(p + 9, 0);
    }
    // Gravity and a 90 degree/s turn about world up, both on raw -Z.
    auto *axes = p + (compact ? 7 : 11);
    put16(axes, 0);
    put16(axes + 2, 0);
    put16(axes + 4, -1000);
    put16(axes + 6, 0);
    put16(axes + 8, 0);
    put16(axes + 10, -738);
    p[5 + size] = 4 | 32;  // notification 4, one byte of buttons
    p[6 + size] = 0x80;
    p[7 + size] = beacon % 2;
    publish(endpoint, filter, beacon, 1);
    write_frame(endpoint, filter);
}

int main() {
    fusion_reset(&primary_fusion);
    fusion_reset(&secondary_fusion);
    unsigned time = 62400;
    for (unsigned i = 0; i < 520; ++i, time += 1980) {
        report(&mailbox, &primary_fusion, i, time, false);
        report(&secondary, &secondary_fusion, i, time, true);
        auto &a = mailbox.frames[i % FRAMES], &b = secondary.frames[i % FRAMES];
        assert(a.imu_count == i + 1 && a.imu_count == b.imu_count);
        assert(a.imu_timestamp == time && b.imu_timestamp == time);
        assert(a.input[0] == i % 2 && a.input[0] == b.input[0]);
        assert(a.accel[1] == 1 && a.gyro[1] > 1.57 && a.gyro[1] < 1.58);
        for (int j = 0; j < 4; ++j) assert(a.q[j] == b.q[j]);
        for (int j = 0; j < IMU_SAMPLE; ++j)
            assert(mailbox.imu[i % IMU_ENTRIES].data[j] == secondary.imu[i % IMU_ENTRIES].data[j]);
    }
    assert(mailbox.frames[7].flags == 1 && secondary.frames[7].flags == 1);
    assert(secondary.frames[7].q[2] > .7);
    report(&secondary, &secondary_fusion, 520, time, true, true);
    assert(secondary.imu_count == 520 && secondary.frames[0].input[0] == 0);

    // Keep a valid ordinary report even if the timestamp contains the marker.
    auto *p = plain_packet + 3;
    report(&mailbox, &primary_fusion, 520, time, false);
    p[2] = 0x40;
    p[7] = 0x41;
    p[8] = 0x82;
    publish(&mailbox, &primary_fusion, 521, 1);
    assert(mailbox.imu_count == 522);
    assert(primary_fusion.last_timestamp == (0x82410000u | (time & 0xffff)));

    // Insert the four-byte prefix ahead of the IMU and button notifications.
    for (unsigned i = plain_packet[1]; i > 3; --i) p[i + 3] = p[i - 1];
    for (unsigned i = 3; i < 7; ++i) p[i] = 0;
    p[29] = 1;
    unsigned buttons = mailbox.notifications[4].count;
    plain_packet[1] = 26; // truncated IMU
    publish(&mailbox, &primary_fusion, 522, 1);
    plain_packet[1] = 30;
    p[2] = 0; // missing flag
    publish(&mailbox, &primary_fusion, 523, 1);
    p[2] = 0x40;
    p[7] = 0x42; // wrong notification ID
    publish(&mailbox, &primary_fusion, 524, 1);
    assert(mailbox.imu_count == 522 && mailbox.notifications[4].count == buttons);
    p[7] = 0x41;
    publish(&mailbox, &primary_fusion, 525, 1);
    write_frame(&mailbox, &primary_fusion);
    assert(mailbox.imu_count == 523 && mailbox.notifications[4].count == buttons + 1);
    assert(mailbox.frames[(mailbox.frame_count - 1) % FRAMES].input[0] == 1);
}
