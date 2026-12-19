/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_crc.h"
#include "rb_rc4.h"

#include <string.h>

static void test_ieee_crc32_known_vector(void)
{
    const uint8_t msg[] = "123456789";
    CHECK_EQ(0xCBF43926u, rb_crc32_ieee(msg, 9u));
    uint32_t s = rb_crc32_ieee_update(0xFFFFFFFFu, msg, 4u);
    s = rb_crc32_ieee_update(s, msg + 4u, 5u);
    CHECK_EQ(0xCBF43926u, ~s);
}

static void test_crc16_ccitt_empty_sector_matches_idb(void)
{
    uint8_t zeros[512];
    memset(zeros, 0, sizeof(zeros));
    CHECK_EQ(0x1634u, rb_crc16_ccitt(0xFFFFu, zeros, sizeof(zeros)));
    CHECK_EQ(0x0000u, rb_crc16_ccitt(0x0000u, zeros, sizeof(zeros)));
}

static void test_rk_rc4_magic_round_trip(void)
{
    uint8_t buf[4] = {0x55u, 0xAAu, 0xF0u, 0x0Fu}; /* 0x0FF0AA55 */
    rb_rk_rc4(buf, sizeof(buf));
    uint32_t scrambled = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
                         ((uint32_t)buf[3] << 24);
    CHECK_EQ(0xFCDC8C3Bu, scrambled);
    rb_rk_rc4(buf, sizeof(buf));
    uint32_t plain = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) | ((uint32_t)buf[2] << 16) |
                     ((uint32_t)buf[3] << 24);
    CHECK_EQ(0x0FF0AA55u, plain);
}

static void test_rk_crc32_streaming_matches_oneshot(void)
{
    const uint8_t msg[] = "RKnanoD-IDB-test-vector";
    size_t len = sizeof(msg) - 1u;
    uint32_t oneshot = rb_crc32_rk(msg, len);
    uint32_t s = rb_crc32_rk_update(0u, msg, 7u);
    s = rb_crc32_rk_update(s, msg + 7u, len - 7u);
    CHECK_EQ(oneshot, s);
}

static void test_fast_ieee_crc32_matches_the_nibble_table(void)
{
    uint8_t data[1031];
    uint32_t x = 0x12345678u;
    for (size_t i = 0u; i < sizeof(data); i++) {
        x = x * 1103515245u + 12345u;
        data[i] = (uint8_t)(x >> 16);
    }
    for (size_t len = 0u; len <= sizeof(data); len += 97u) {
        uint32_t small = rb_crc32_ieee_update(0xFFFFFFFFu, data, len);
        CHECK_EQ(small, rb_crc32_ieee_update_fast(0xFFFFFFFFu, data, len));
        uint32_t split = rb_crc32_ieee_update_fast(0xFFFFFFFFu, data, len / 3u);
        split = rb_crc32_ieee_update_fast(split, data + len / 3u, len - len / 3u);
        CHECK_EQ(small, split);
    }
    for (size_t start = 0u; start < 4u; start++) {
        uint32_t small = rb_crc32_ieee_update(0xFFFFFFFFu, data + start, 101u);
        CHECK_EQ(small, rb_crc32_ieee_update_fast(0xFFFFFFFFu, data + start, 101u));
    }
    const uint8_t check[] = "123456789";
    CHECK_EQ(0xCBF43926u, ~rb_crc32_ieee_update_fast(0xFFFFFFFFu, check, 9u));
}

int main(void)
{
    RUN_TEST(test_ieee_crc32_known_vector);
    RUN_TEST(test_crc16_ccitt_empty_sector_matches_idb);
    RUN_TEST(test_rk_rc4_magic_round_trip);
    RUN_TEST(test_rk_crc32_streaming_matches_oneshot);
    RUN_TEST(test_fast_ieee_crc32_matches_the_nibble_table);
    return rb_test_failures == 0 ? 0 : 1;
}
