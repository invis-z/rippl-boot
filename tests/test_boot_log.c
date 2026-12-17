/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "check.h"
#include "rb_boot_log.h"

#include <string.h>

static void test_running_session_counts_as_failed_after_power_loss(void)
{
    BootLogHeader hdr;
    rb_boot_log_start(&hdr, 7u);
    CHECK(rb_boot_log_header_valid(&hdr));
    CHECK(rb_boot_log_valid(&hdr, NULL, 0u));
    CHECK(rb_boot_log_failed(&hdr));
    CHECK_EQ(7u, hdr.session_id);
}

static void test_ok_session_clears_failure_and_validates_body(void)
{
    const char *body = "Slot B updated (abc1234)\nVerify OK\n";
    uint32_t len = (uint32_t)strlen(body);
    BootLogHeader hdr;
    rb_boot_log_start(&hdr, 8u);
    rb_boot_log_finish(&hdr, BOOT_LOG_STATUS_OK, (const uint8_t *)body, len, "ignored");
    CHECK(rb_boot_log_valid(&hdr, (const uint8_t *)body, len));
    CHECK(!rb_boot_log_failed(&hdr));
    CHECK_EQ('\0', hdr.last_error[0]);

    /* Corrupt body -> fails validation. */
    uint8_t bad[64];
    memcpy(bad, body, len);
    bad[3] ^= 0xFFu;
    CHECK(!rb_boot_log_valid(&hdr, bad, len));
}

static void test_failed_session_caps_last_error_at_45_chars(void)
{
    const char *long_err = "E: slot B CRC mismatch 0x11223344 != 0x55667788 extra text";
    const char *body = "Transfer complete\nE: CRC mismatch\n";
    uint32_t len = (uint32_t)strlen(body);
    BootLogHeader hdr;
    rb_boot_log_start(&hdr, 9u);
    rb_boot_log_finish(&hdr, BOOT_LOG_STATUS_FAILED, (const uint8_t *)body, len, long_err);
    CHECK(rb_boot_log_valid(&hdr, (const uint8_t *)body, len));
    CHECK(rb_boot_log_failed(&hdr));
    CHECK_EQ(BOOT_LOG_LINE_MAX, strlen(hdr.last_error));
    CHECK(memcmp(hdr.last_error, long_err, BOOT_LOG_LINE_MAX) == 0);
}

int main(void)
{
    RUN_TEST(test_running_session_counts_as_failed_after_power_loss);
    RUN_TEST(test_ok_session_clears_failure_and_validates_body);
    RUN_TEST(test_failed_session_caps_last_error_at_45_chars);
    return rb_test_failures == 0 ? 0 : 1;
}
