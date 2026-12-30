// SPDX-License-Identifier: Apache-2.0
/* Portable NOR-flash framing of the SPI tool: the wire commands, the record-size
 * cap they imply, and the frame builders. No drivers, no tasks, no heap: the same
 * file runs on the host (tests/host/test_spi_flash.c) and in the firmware. The
 * record op codes, the clock bounds and the transfer struct live in the public
 * app_spi.h. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_spi.h" /* app_spi_xfer_t, the transfer struct the splitter fills. */

#ifdef __cplusplus
extern "C" {
#endif

/* The NOR commands on the wire. */
#define APP_SPI_CMD_JEDEC        0x9Fu /* Read the manufacturer/memory ID. */
#define APP_SPI_CMD_PAGE_PROGRAM 0x02u /* Program up to one 256-byte page. */
#define APP_SPI_CMD_READ         0x03u /* Read from a 24-bit address. */
#define APP_SPI_CMD_ERASE_SECTOR 0x20u /* Erase one 4 KiB sector. */
#define APP_SPI_CMD_READ_STATUS  0x05u /* Read the status register (busy polling). */
#define APP_SPI_CMD_ERASE_CHIP   0x60u /* Erase the whole chip. */

#define APP_SPI_STATUS_WIP    0x01u /* The write-in-progress bit of the status register. */
#define APP_SPI_PAGE_SIZE     256u  /* A NOR flash programs one page per transaction. */
#define APP_SPI_SECTOR_SIZE   4096u /* The smallest erase unit. */
#define APP_SPI_ADDR_MAX      0xFFFFFFu /* The flash address space is 24 bits. */

/* Builds the JEDEC ID frame: 9F 00 00 00. The flash answers on the same transaction
 * with one silent byte and then the three ID bytes. Returns the frame length. */
size_t app_spi_jedec_frame(uint8_t out[4]);

/* Splits a program at 256-byte page boundaries: fills out with up to cap transfers
 * and returns their count; a cap too small is (size_t)ESP_ERR_INVALID_SIZE. The
 * transfers point into `data`; nothing is copied. */
size_t app_spi_program_split(uint32_t addr, const uint8_t *data, size_t len,
                             app_spi_xfer_t *out, size_t cap);

/* Builds the sector-erase frame: 20 + the sector base address (addr rounded down to
 * a 4 KiB boundary), big-endian. */
void app_spi_sector_erase_frame(uint32_t addr, uint8_t out[4]);

/* Builds the chip-erase frame: 60 00 00 00. */
void app_spi_chip_erase_frame(uint8_t out[4]);

#ifdef __cplusplus
}
#endif
