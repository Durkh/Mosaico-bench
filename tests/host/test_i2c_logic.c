// SPDX-License-Identifier: Apache-2.0
/* Portable validation and framing of the I2C tool: scan order, address and
 * transfer checks, and the 8-byte record op header. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "app_i2c.h"
#include "app_i2c_logic.h"
#include "app_record_tools.h"
#include "test_util.h"

static void test_scan_frame_fills_all_targets_ascending(void)
{
    uint8_t addrs[APP_I2C_SCAN_TARGETS];
    CHECK(app_i2c_scan_frame(addrs, sizeof(addrs)) == ESP_OK);
    CHECK(APP_I2C_SCAN_TARGETS == 117);
    for (size_t i = 0; i < sizeof(addrs); i++) {
        CHECK(addrs[i] == (uint8_t)(APP_I2C_SCAN_FIRST + i));
    }
    CHECK(addrs[0] == 0x03);
    CHECK(addrs[sizeof(addrs) - 1] == 0x77);
}

static void test_scan_frame_respects_the_cap(void)
{
    uint8_t addrs[5];
    memset(addrs, 0xEE, sizeof(addrs));
    CHECK(app_i2c_scan_frame(addrs, sizeof(addrs)) == ESP_OK);
    CHECK(addrs[0] == 0x03 && addrs[4] == 0x07);
    CHECK(app_i2c_scan_frame(NULL, 4) == ESP_ERR_INVALID_ARG);
    CHECK(app_i2c_scan_frame(addrs, 0) == ESP_ERR_INVALID_ARG);
}

static void test_addr_valid_covers_the_scan_range(void)
{
    CHECK(!app_i2c_addr_valid(0x00));
    CHECK(!app_i2c_addr_valid(0x02));
    CHECK(app_i2c_addr_valid(0x03));
    CHECK(app_i2c_addr_valid(0x50));
    CHECK(app_i2c_addr_valid(0x77));
    CHECK(!app_i2c_addr_valid(0x78));
    CHECK(!app_i2c_addr_valid(0xFF));
}

static void test_xfer_valid_checks_len_and_width(void)
{
    CHECK(!app_i2c_xfer_valid(0x50, 0, 8));
    CHECK(app_i2c_xfer_valid(0x50, 1, 8));
    CHECK(app_i2c_xfer_valid(0x50, 255, 8));
    CHECK(!app_i2c_xfer_valid(0x50, 256, 8));
    CHECK(app_i2c_xfer_valid(0x50, 2, 8));
    CHECK(app_i2c_xfer_valid(0x50, 2, 16));
    CHECK(!app_i2c_xfer_valid(0x50, 2, 12));
    CHECK(!app_i2c_xfer_valid(0x50, 2, 0));
}

static void test_xfer_valid_rejects_bad_addresses(void)
{
    CHECK(!app_i2c_xfer_valid(0x02, 2, 8));
    CHECK(!app_i2c_xfer_valid(0x78, 2, 8));
    CHECK(app_i2c_xfer_valid(0x03, 2, 8));
    CHECK(app_i2c_xfer_valid(0x77, 2, 8));
}

static void test_reg_valid_covers_the_register_space(void)
{
    CHECK(app_i2c_reg_valid(0x00, 8));
    CHECK(app_i2c_reg_valid(0xFF, 8));
    CHECK(!app_i2c_reg_valid(0x100, 8));
    CHECK(!app_i2c_reg_valid(0xFFFF, 8));
    CHECK(app_i2c_reg_valid(0x00, 16));
    CHECK(app_i2c_reg_valid(0x1234, 16));
    CHECK(app_i2c_reg_valid(0xFFFF, 16));
}

static void test_op_header_for_write_encodes_the_pinned_layout(void)
{
    uint8_t hdr[8];
    app_i2c_op_header(APP_I2C_OP_WRITE, 0x50, 2, 0, hdr);
    app_tool_op_t op;
    CHECK(app_tool_op_decode(hdr, &op));
    CHECK(op.op == APP_I2C_OP_WRITE && op.op == 1);
    CHECK(op.addr == 0x0050);
    CHECK(op.len == 2);
    CHECK(op.result == 0);
}

static void test_op_header_carries_the_result(void)
{
    uint8_t hdr[8];
    app_i2c_op_header(APP_I2C_OP_SCAN, 0x00, 0, 0x105, hdr);
    app_tool_op_t op;
    CHECK(app_tool_op_decode(hdr, &op));
    CHECK(op.op == APP_I2C_OP_SCAN && op.op == 5);
    CHECK(op.result == 0x105);
}

int main(void)
{
    RUN_TEST(test_scan_frame_fills_all_targets_ascending);
    RUN_TEST(test_scan_frame_respects_the_cap);
    RUN_TEST(test_addr_valid_covers_the_scan_range);
    RUN_TEST(test_xfer_valid_checks_len_and_width);
    RUN_TEST(test_xfer_valid_rejects_bad_addresses);
    RUN_TEST(test_reg_valid_covers_the_register_space);
    RUN_TEST(test_op_header_for_write_encodes_the_pinned_layout);
    RUN_TEST(test_op_header_carries_the_result);
    return 0;
}
