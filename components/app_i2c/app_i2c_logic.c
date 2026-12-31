// SPDX-License-Identifier: Apache-2.0
/* Portable validation and framing of the I2C tool; see private/app_i2c_logic.h.
 * The only non-portable dependency is the esp_err codes, which the host shim and
 * ESP-IDF both provide. */
#include "app_i2c_logic.h"

#include "app_record_tools.h"

bool app_i2c_addr_valid(uint8_t addr)
{
    return addr >= APP_I2C_SCAN_FIRST && addr <= APP_I2C_SCAN_LAST;
}

esp_err_t app_i2c_scan_frame(uint8_t *out_addrs, size_t cap)
{
    if (out_addrs == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t n = cap < APP_I2C_SCAN_TARGETS ? cap : APP_I2C_SCAN_TARGETS;
    for (size_t i = 0; i < n; i++) {
        out_addrs[i] = (uint8_t)(APP_I2C_SCAN_FIRST + i);
    }
    return ESP_OK;
}

bool app_i2c_xfer_valid(uint8_t addr, size_t len, uint16_t reg_width)
{
    return app_i2c_addr_valid(addr) && len >= 1 && len <= 255 &&
           (reg_width == 8 || reg_width == 16);
}

bool app_i2c_reg_valid(uint16_t reg, uint16_t reg_width)
{
    return reg_width == 16 || reg <= 0xFF;
}

void app_i2c_op_header(uint8_t op, uint16_t addr, uint16_t len, uint16_t result, uint8_t out[8])
{
    const app_tool_op_t header = {
        .op = op,
        .addr = addr,
        .len = len,
        .result = result,
        .pad = { 0 },
    };
    app_tool_op_encode(&header, out);
}
