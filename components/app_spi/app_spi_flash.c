// SPDX-License-Identifier: Apache-2.0
/* The portable NOR framing of the SPI tool; the contract is in private/app_spi_flash.h
 * and the pinned rows are in tests/host/test_spi_flash.c. */
#include "app_spi_flash.h"

#include <string.h>

size_t app_spi_jedec_frame(uint8_t out[4])
{
    if (out == NULL) {
        return 0;
    }
    out[0] = APP_SPI_CMD_JEDEC;
    out[1] = 0x00;
    out[2] = 0x00;
    out[3] = 0x00;
    return 4;
}

size_t app_spi_program_split(uint32_t addr, const uint8_t *data, size_t len,
                             app_spi_xfer_t *out, size_t cap)
{
    if (out == NULL || (len != 0 && data == NULL)) {
        return (size_t)ESP_ERR_INVALID_ARG;
    }
    /* Count the page-crossing pieces first, so a small cap is refused without
     * writing anything into it. */
    size_t count = 0;
    size_t remaining = len;
    uint32_t cursor = addr;
    while (remaining > 0) {
        const size_t to_page_end = APP_SPI_PAGE_SIZE - (cursor % APP_SPI_PAGE_SIZE);
        const size_t take = remaining < to_page_end ? remaining : to_page_end;
        cursor += (uint32_t)take;
        remaining -= take;
        count++;
    }
    if (count > cap) {
        return (size_t)ESP_ERR_INVALID_SIZE;
    }
    remaining = len;
    cursor = addr;
    for (size_t i = 0; i < count; i++) {
        const size_t to_page_end = APP_SPI_PAGE_SIZE - (cursor % APP_SPI_PAGE_SIZE);
        const size_t take = remaining < to_page_end ? remaining : to_page_end;
        out[i].addr = cursor;
        out[i].len = take;
        out[i].data = data + (len - remaining);
        cursor += (uint32_t)take;
        remaining -= take;
    }
    return count;
}

void app_spi_sector_erase_frame(uint32_t addr, uint8_t out[4])
{
    if (out == NULL) {
        return;
    }
    const uint32_t base = (addr & ~0xFFFu) & APP_SPI_ADDR_MAX; /* The sector base. */
    out[0] = APP_SPI_CMD_ERASE_SECTOR;
    out[1] = (uint8_t)(base >> 16);
    out[2] = (uint8_t)(base >> 8);
    out[3] = (uint8_t)base;
}

void app_spi_chip_erase_frame(uint8_t out[4])
{
    if (out == NULL) {
        return;
    }
    out[0] = APP_SPI_CMD_ERASE_CHIP;
    out[1] = 0x00;
    out[2] = 0x00;
    out[3] = 0x00;
}
