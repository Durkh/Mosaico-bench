// SPDX-License-Identifier: Apache-2.0
/* Portable validation and framing of the I2C tool. No drivers, no tasks, no heap:
 * the same file runs on the host (tests/host/test_i2c_logic.c) and in the firmware.
 * The record op codes and the rates live in the public app_i2c.h. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_I2C_SCAN_FIRST 0x03u /* Scan targets: 0x00-0x02 and 0x78-0x7F are reserved. */
#define APP_I2C_SCAN_LAST  0x77u
#define APP_I2C_SCAN_TARGETS (APP_I2C_SCAN_LAST - APP_I2C_SCAN_FIRST + 1) /* 117. */

/* A 7-bit address a scan may target and a transfer may name. */
bool app_i2c_addr_valid(uint8_t addr);

/* Fills min(cap, APP_I2C_SCAN_TARGETS) addresses in probe order, 0x03 ascending.
 * ESP_ERR_INVALID_ARG for a NULL buffer or cap 0. */
esp_err_t app_i2c_scan_frame(uint8_t *out_addrs, size_t cap);

/* A transfer may name a valid address, move 1..255 bytes, and use a register width
 * of 8 or 16; the raw ops pass 8, since they have no register phase. */
bool app_i2c_xfer_valid(uint8_t addr, size_t len, uint16_t reg_width);

/* An 8-bit register width carries one wire byte, so it can only name a register
 * within 0x00..0xFF; 16-bit width carries both bytes of the 0..0xFFFF space. */
bool app_i2c_reg_valid(uint16_t reg, uint16_t reg_width);

/* Builds the 8-byte record header of one op: the app_tool_op_t layout, little-endian
 * (op, addr, len, result, zero pad). app_record_tools.h decodes and renders it. */
void app_i2c_op_header(uint8_t op, uint16_t addr, uint16_t len, uint16_t result, uint8_t out[8]);

#ifdef __cplusplus
}
#endif
