/* The two IMU notifications a Touch Plus can send, depending on its firmware (issue #4):
 *   ID 1:  18 bytes, [u48 timestamp, µs][i16 accel x3][i16 gyro x3]
 *   ID 28: 14 bytes, [low u16 of the timestamp][i16 accel x3][i16 gyro x3]
 * Both become the 18-byte form, which is what Roy's IMU ring and the host use. */
#pragma once
#include <stdint.h>

#define IMU_ID 1
#define IMU_SAMPLE 18
#define IMU_SHORT_ID 28
#define IMU_SHORT_SAMPLE 14
#define IMU_BEACON_US 2000

/* The short timestamp wraps every 65.5 ms, so a longer radio dropout would lose whole
 * wraps. Beacons keep count of time across it: take the value nearest to what they predict. */
static inline uint32_t imu_unwrap(uint16_t low, uint32_t last_timestamp, uint32_t beacons_since) {
    uint32_t expected = last_timestamp + beacons_since * IMU_BEACON_US;
    return expected + (uint32_t)(int32_t)(int16_t)(uint16_t)(low - (uint16_t)expected);
}

static inline void imu_expand(const volatile uint8_t *in, int has_last, uint32_t last_timestamp,
                              uint32_t beacons_since, uint8_t out[IMU_SAMPLE]) {
    uint16_t low = (uint16_t)(in[0] | in[1] << 8);
    uint32_t timestamp = has_last ? imu_unwrap(low, last_timestamp, beacons_since) : low;
    for (unsigned i = 0; i < 4; ++i) {
        out[i] = (uint8_t)(timestamp >> (8 * i));
    }
    out[4] = out[5] = 0;
    for (unsigned i = 0; i < 12; ++i) {
        out[6 + i] = in[2 + i];
    }
}
