// SPDX-License-Identifier: Apache-2.0
/* The SPI flash tool on the host: the portable framing rows pinned by the task-8
 * brief, then app_spi.c against a fake spi_master driver with a fake NOR-flash
 * memory model, the real app_record ring and the real pin grants. Every legal
 * operation must append one complete record chunk (the B1 lesson: a transfer
 * that records nothing is a regression), an over-limit operation must be
 * refused with an error and record nothing, and the erase path must wait for
 * the flash to leave the busy state before it reports done. */
#include <string.h>

#include "app_pins.h"
#include "app_record.h"
#include "app_record_tools.h"
#include "app_spi.h"
#include "app_spi_flash.h"
#include "idf_shim.h"
#include "test_util.h"

/* --- The fake driver --- */

struct idf_spi_dev {
    int magic;
};
static struct idf_spi_dev s_dev;

#define FAKE_MEM_SIZE 0x4000 /* 16 KiB: room for the 0x2000-window the tests use. */

static struct {
    bool bus_up;
    bool device_added;
    bool cs_configured;
    uint32_t clock_hz;    /* The device config's clock, as last added. */
    uint8_t cs_level;     /* The manual CS line, as driven. */
    uint8_t mem[FAKE_MEM_SIZE];
    uint32_t read_addr;   /* Where a read-only transaction samples from. */
    uint8_t busy_polls;   /* RDSR reads left before the flash reports ready. */
    size_t program_txns;  /* Page-program transactions seen. */
    size_t status_polls;  /* RDSR transactions seen. */
    uint8_t last_tx[4 + APP_SPI_MAX_LEN]; /* The bytes of the last tx-phase transaction. */
    size_t last_tx_len;
} fake;

esp_err_t spi_bus_initialize(spi_host_device_t host, const spi_bus_config_t *config,
                             spi_dma_chan_t dma_chan)
{
    CHECK(host == SPI2_HOST); /* The bench SPI header lives on SPI2; see the README. */
    CHECK(config->sclk_io_num == 55 && config->mosi_io_num == 53 && config->miso_io_num == 19);
    /* The widest frame is a command/address prefix plus one maximum data payload. */
    CHECK(config->max_transfer_sz == 4 + APP_SPI_MAX_LEN);
    CHECK(dma_chan == SPI_DMA_CH_AUTO);
    CHECK(!fake.bus_up); /* A double init would be ESP_ERR_INVALID_STATE on the driver. */
    fake.bus_up = true;
    return ESP_OK;
}

esp_err_t spi_bus_free(spi_host_device_t host)
{
    CHECK(host == SPI2_HOST && fake.bus_up);
    fake.bus_up = false;
    fake.device_added = false;
    return ESP_OK;
}

esp_err_t spi_bus_add_device(spi_host_device_t host, const spi_device_interface_config_t *config,
                             spi_device_handle_t *out)
{
    CHECK(host == SPI2_HOST && fake.bus_up && config != NULL && out != NULL);
    CHECK(config->mode == 0);        /* SPI mode 0, the flash's default. */
    CHECK(config->spics_io_num == -1); /* CS is the manual GPIO48, not the driver's. */
    CHECK(config->duty_cycle_pos == 128);
    CHECK(!fake.device_added);
    fake.device_added = true;
    fake.clock_hz = (uint32_t)config->clock_speed_hz;
    *out = &s_dev;
    return ESP_OK;
}

esp_err_t spi_bus_remove_device(spi_device_handle_t dev)
{
    CHECK(dev == &s_dev && fake.device_added);
    fake.device_added = false;
    return ESP_OK;
}

esp_err_t spi_device_transmit(spi_device_handle_t dev, spi_transaction_t *trans)
{
    CHECK(dev == &s_dev && fake.device_added);
    CHECK(fake.cs_level == 0); /* The service holds CS low across every transaction. */
    const uint8_t *tx = trans->tx_buffer;
    uint8_t *rx = trans->rx_buffer;
    const size_t bytes = trans->length / 8;
    if (tx != NULL && bytes > 0) {
        CHECK(bytes <= sizeof(fake.last_tx));
        memcpy(fake.last_tx, tx, bytes);
        fake.last_tx_len = bytes;
        switch (tx[0]) {
        case APP_SPI_CMD_JEDEC:
            /* The flash is silent for the command byte, then drives the ID. A raw
             * 9F frame without an rx buffer gets no side effect. */
            if (rx != NULL && bytes >= 4) {
                rx[0] = 0x00;
                rx[1] = 0xEF;
                rx[2] = 0x40;
                rx[3] = 0x18;
            }
            break;
        case APP_SPI_CMD_READ:
            CHECK(bytes >= 4);
            fake.read_addr = ((uint32_t)tx[1] << 16) | ((uint32_t)tx[2] << 8) | tx[3];
            break;
        case APP_SPI_CMD_PAGE_PROGRAM: {
            CHECK(bytes >= 4);
            const uint32_t addr = ((uint32_t)tx[1] << 16) | ((uint32_t)tx[2] << 8) | tx[3];
            const size_t n = bytes - 4;
            CHECK(addr + n <= FAKE_MEM_SIZE);
            memcpy(&fake.mem[addr], tx + 4, n);
            fake.program_txns++;
            break;
        }
        case APP_SPI_CMD_ERASE_SECTOR: {
            CHECK(bytes == 4);
            uint32_t base = ((uint32_t)tx[1] << 16) | ((uint32_t)tx[2] << 8) | tx[3];
            base &= ~0xFFFu; /* The frame already carries the sector base; mask anyway. */
            const size_t n = FAKE_MEM_SIZE - base < 4096 ? FAKE_MEM_SIZE - base : 4096;
            memset(&fake.mem[base], 0xFF, n);
            fake.busy_polls = 2;
            break;
        }
        case APP_SPI_CMD_ERASE_CHIP:
            CHECK(bytes == 4);
            memset(fake.mem, 0xFF, sizeof(fake.mem));
            fake.busy_polls = 2;
            break;
        case APP_SPI_CMD_READ_STATUS:
            /* One 16-bit transaction: the command byte, then the status byte the
             * flash drives on the second byte time (as a real NOR does). */
            CHECK(bytes == 2 && rx != NULL);
            fake.status_polls++;
            rx[0] = 0x00;
            rx[1] = fake.busy_polls > 0 ? APP_SPI_STATUS_WIP : 0x00;
            if (fake.busy_polls > 0) {
                fake.busy_polls--;
            }
            break;
        default:
            break; /* Raw frames: recorded above, no flash side effect. */
        }
    } else if (rx != NULL) {
        /* A read-only transaction: sample from the flash at the read address. */
        CHECK(tx == NULL);
        CHECK(fake.read_addr + bytes <= FAKE_MEM_SIZE);
        memcpy(rx, &fake.mem[fake.read_addr], bytes);
        fake.read_addr += (uint32_t)bytes;
    }
    return ESP_OK;
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    CHECK(config->pin_bit_mask == (1ULL << 48)); /* CS is GPIO48, as the arbiter maps it. */
    CHECK(config->mode == GPIO_MODE_OUTPUT);
    fake.cs_configured = true;
    return ESP_OK;
}

esp_err_t gpio_set_level(int gpio_num, uint32_t level)
{
    CHECK(gpio_num == 48);
    fake.cs_level = (uint8_t)level;
    return ESP_OK;
}

/* --- The record ring and the helpers --- */

static uint8_t s_ring[4096];
static app_record_handle_t s_record;
static uint64_t s_cursor; /* The next unread entry; the tests append in order. */

/* Reads and checks the entry the last operation appended, then moves the cursor
 * past it. `payload` is the whole expected payload: the 3-byte little-endian full
 * address (the header's addr is only 16 bits) then the moved data. Ops that record
 * more than one entry check them in order and end with check_nothing_recorded(). */
static void check_recorded(uint8_t op_code, uint32_t addr, uint16_t result,
                           const uint8_t *payload, size_t payload_len)
{
    static uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    app_record_entry_t entry;
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_OK);
    CHECK(entry.source == APP_RECORD_SRC_SPI);
    CHECK(entry.kind == APP_RECORD_KIND_IN);
    CHECK(entry.len == (uint16_t)(8 + payload_len));
    app_tool_op_t op;
    CHECK(app_tool_op_decode(buf, &op));
    CHECK(op.op == op_code);
    CHECK(op.addr == (uint16_t)(addr & 0xFFFF));
    CHECK(op.len == payload_len);
    CHECK(op.result == result);
    CHECK(payload_len == 0 || memcmp(buf + 8, payload, payload_len) == 0);
    s_cursor = entry.next;
}

/* The payload's address prefix: the full 24-bit address, little-endian. */
static void put_addr3(uint8_t *out, uint32_t addr)
{
    out[0] = (uint8_t)addr;
    out[1] = (uint8_t)(addr >> 8);
    out[2] = (uint8_t)(addr >> 16);
}

static void fill_pattern(uint8_t *data, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++) {
        data[i] = (uint8_t)(seed + i);
    }
}

/* Nothing may be recorded after a refused call: the ring must still be empty
 * at the cursor. */
static void check_nothing_recorded(void)
{
    app_record_entry_t entry;
    uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_ERR_NOT_FOUND);
}

/* --- The pinned framing rows --- */

static void test_jedec_frame(void)
{
    uint8_t frame[4] = {0};
    CHECK(app_spi_jedec_frame(frame) == 4);
    CHECK(frame[0] == 0x9F && frame[1] == 0 && frame[2] == 0 && frame[3] == 0);
}

static void test_program_split(void)
{
    uint8_t data[300];
    fill_pattern(data, sizeof(data), 0x30);
    app_spi_xfer_t parts[4];

    /* 300 bytes at 0x100: the first page fills to 0x1FF, the rest starts 0x200. */
    CHECK(app_spi_program_split(0x100, data, 300, parts, 4) == 2);
    CHECK(parts[0].addr == 0x100 && parts[0].len == 256 && parts[0].data == data);
    CHECK(parts[1].addr == 0x200 && parts[1].len == 44 && parts[1].data == data + 256);
    CHECK(memcmp(parts[0].data, data, 256) == 0);
    CHECK(memcmp(parts[1].data, data + 256, 44) == 0);

    /* A full page is one transaction; one byte over is two. */
    CHECK(app_spi_program_split(0x000, data, 256, parts, 4) == 1);
    CHECK(parts[0].addr == 0x000 && parts[0].len == 256);
    CHECK(app_spi_program_split(0x000, data, 257, parts, 4) == 2);
    CHECK(parts[0].len == 256 && parts[1].addr == 0x100 && parts[1].len == 1);

    /* A program straddling a page boundary splits at the boundary. */
    CHECK(app_spi_program_split(0x0FF, data, 2, parts, 4) == 2);
    CHECK(parts[0].addr == 0x0FF && parts[0].len == 1);
    CHECK(parts[1].addr == 0x100 && parts[1].len == 1);

    /* A cap too small is ESP_ERR_INVALID_SIZE, returned as the op count. */
    CHECK(app_spi_program_split(0x100, data, 300, parts, 1) == (size_t)ESP_ERR_INVALID_SIZE);
}

static void test_sector_erase_frame(void)
{
    uint8_t frame[4] = {0};
    app_spi_sector_erase_frame(0x12345, frame); /* 0x12345 >> 12 << 12 = 0x12000. */
    CHECK(frame[0] == 0x20 && frame[1] == 0x01 && frame[2] == 0x20 && frame[3] == 0x00);
}

static void test_chip_erase_frame(void)
{
    uint8_t frame[4] = {0};
    app_spi_chip_erase_frame(frame);
    CHECK(frame[0] == 0x60 && frame[1] == 0 && frame[2] == 0 && frame[3] == 0);
}

/* --- The pinned service rows --- */

static void test_erase_chip_needs_confirmation(void)
{
    app_spi_state_t state;
    app_spi_snapshot(&state);
    CHECK(state.erase_result == APP_SPI_ERASE_RESULT_NONE); /* No chip erase has finished yet. */
    CHECK(app_spi_erase_chip(false) == ESP_ERR_INVALID_ARG);
    check_nothing_recorded(); /* A refusal records nothing. */
    app_spi_snapshot(&state);
    CHECK(state.erase_result == APP_SPI_ERASE_RESULT_NONE); /* A refusal is not an erase. */
    const size_t polls_before = fake.status_polls;
    CHECK(app_spi_erase_chip(true) == ESP_OK); /* The bus is up; the chip is gone. */
    CHECK(fake.status_polls > polls_before); /* The busy wait really polled. */
    app_spi_snapshot(&state);
    CHECK(!state.erasing);               /* The busy flag clears when the erase ends. */
    CHECK(state.erase_result == ESP_OK); /* The result rides the snapshot for a queued caller. */
    uint8_t payload[3];
    put_addr3(payload, 0);
    check_recorded(APP_SPI_OP_ERASE_CHIP, 0, 0, payload, sizeof(payload));
    check_nothing_recorded();
}

static void test_clock_bounds(void)
{
    app_spi_state_t state;
    CHECK(app_spi_set_clock(10000000) == ESP_OK); /* 10 MHz: the default, no warning. */
    app_spi_snapshot(&state);
    CHECK(state.clock_hz == 10000000 && !state.wiring_warning);
    CHECK(app_spi_set_clock(40000000) == ESP_OK); /* 40 MHz: allowed, warns. */
    app_spi_snapshot(&state);
    CHECK(state.clock_hz == 40000000 && state.wiring_warning);
    CHECK(app_spi_set_clock(40100000) == ESP_ERR_INVALID_ARG); /* Over 40 MHz. */
    CHECK(app_spi_set_clock(99000) == ESP_ERR_INVALID_ARG);    /* Under 100 kHz. */
    app_spi_snapshot(&state);
    CHECK(state.wiring_warning); /* A refused change leaves the state in force. */
    CHECK(app_spi_set_clock(10000000) == ESP_OK);
    app_spi_snapshot(&state);
    CHECK(!state.wiring_warning); /* Back under the limit clears the warning. */
}

/* --- The operations against the fake flash --- */

static void test_jedec_reads_and_records(void)
{
    uint8_t id[3] = {0};
    CHECK(app_spi_jedec(id) == ESP_OK);
    CHECK(id[0] == 0xEF && id[1] == 0x40 && id[2] == 0x18);
    CHECK(fake.program_txns == 0);
    app_spi_state_t state;
    app_spi_snapshot(&state);
    CHECK(state.have_jedec && state.jedec[0] == 0xEF);
    const uint8_t payload[3] = {0xEF, 0x40, 0x18};
    check_recorded(APP_SPI_OP_JEDEC, 0, 0, payload, 3);
    check_nothing_recorded();
}

static void test_read_program_roundtrip_is_recorded(void)
{
    uint8_t data[16];
    fill_pattern(data, sizeof(data), 0xA0);
    uint8_t out[16] = {0};
    CHECK(app_spi_program(0x1234, data, sizeof(data)) == ESP_OK);
    CHECK(app_spi_read(0x1234, out, sizeof(out)) == ESP_OK);
    CHECK(memcmp(out, data, sizeof(data)) == 0);

    uint8_t payload[3 + 16];
    put_addr3(payload, 0x1234);
    memcpy(payload + 3, data, sizeof(data));
    check_recorded(APP_SPI_OP_PROGRAM, 0x1234, 0, payload, sizeof(payload));
    memcpy(payload + 3, out, sizeof(out));
    check_recorded(APP_SPI_OP_READ, 0x1234, 0, payload, sizeof(payload));
    check_nothing_recorded();
}

static void test_program_splits_pages_on_the_wire(void)
{
    uint8_t data[300];
    fill_pattern(data, sizeof(data), 0x50);
    const size_t before = fake.program_txns;
    CHECK(app_spi_program(0x100, data, sizeof(data)) == ESP_OK);
    CHECK(fake.program_txns == before + 2); /* 256 bytes to 0x1FF, 44 to 0x22B. */
    uint8_t payload[3 + 300];
    put_addr3(payload, 0x100);
    memcpy(payload + 3, data, sizeof(data));
    check_recorded(APP_SPI_OP_PROGRAM, 0x100, 0, payload, sizeof(payload));
    check_nothing_recorded();
}

static void test_erase_sector_waits_and_records(void)
{
    const size_t polls_before = fake.status_polls;
    CHECK(app_spi_erase_sector(0x1000) == ESP_OK);
    CHECK(fake.status_polls > polls_before); /* The busy wait really polled. */
    for (size_t i = 0x1000; i < 0x1000 + 4096; i++) {
        CHECK(fake.mem[i] == 0xFF);
    }
    uint8_t payload[3];
    put_addr3(payload, 0x1000);
    check_recorded(APP_SPI_OP_ERASE_SECTOR, 0x1000, 0, payload, 3);
    check_nothing_recorded();
}

static void test_verify_match_and_mismatch(void)
{
    uint8_t data[8];
    fill_pattern(data, sizeof(data), 0x70);
    CHECK(app_spi_program(0x2000, data, sizeof(data)) == ESP_OK);
    /* The setup program is an op like any other: it records too. */
    uint8_t payload[3 + 8];
    put_addr3(payload, 0x2000);
    memcpy(payload + 3, data, sizeof(data));
    check_recorded(APP_SPI_OP_PROGRAM, 0x2000, 0, payload, sizeof(payload));

    uint32_t first_bad = 0xFFFFFFFF;
    CHECK(app_spi_verify(0x2000, data, sizeof(data), &first_bad) == ESP_OK);
    CHECK(first_bad == sizeof(data)); /* All matched: the end. */
    check_recorded(APP_SPI_OP_VERIFY, 0x2000, 0, payload, sizeof(payload));

    /* Corrupt one byte behind the tool's back, then verify against the old data. */
    fake.mem[0x2003] = 0x00;
    first_bad = 0xFFFFFFFF;
    CHECK(app_spi_verify(0x2000, data, sizeof(data), &first_bad) == ESP_ERR_INVALID_RESPONSE);
    CHECK(first_bad == 3);
    payload[3 + 3] = 0x00; /* The record carries the bytes read, mismatch included. */
    check_recorded(APP_SPI_OP_VERIFY, 0x2000, (uint16_t)ESP_ERR_INVALID_RESPONSE,
                   payload, sizeof(payload));
    check_nothing_recorded();
}

static void test_raw_sends_the_frame(void)
{
    const uint8_t frame[4] = {APP_SPI_CMD_JEDEC, 0, 0, 0};
    const app_spi_xfer_t xfer = { .addr = 0x400, .len = sizeof(frame), .data = frame };
    CHECK(app_spi_raw(&xfer) == ESP_OK);
    CHECK(fake.last_tx_len == 4 && memcmp(fake.last_tx, frame, 4) == 0);
    uint8_t payload[3 + 4];
    put_addr3(payload, 0x400);
    memcpy(payload + 3, frame, 4);
    check_recorded(APP_SPI_OP_RAW, 0x400, 0, payload, sizeof(payload));
    check_nothing_recorded();
}

static void test_over_limit_is_refused_not_recorded(void)
{
    static uint8_t data[APP_SPI_MAX_LEN + 1];
    fill_pattern(data, sizeof(data), 0x90);
    static uint8_t out[APP_SPI_MAX_LEN + 1];
    CHECK(app_spi_program(0x0000, data, sizeof(data)) == ESP_ERR_INVALID_ARG);
    CHECK(app_spi_read(0x0000, out, sizeof(out)) == ESP_ERR_INVALID_ARG);
    CHECK(app_spi_read(0x0000, out, 0) == ESP_ERR_INVALID_ARG);
    CHECK(app_spi_program(0x1000000, data, 16) == ESP_ERR_INVALID_ARG); /* Over 24 bits. */
    check_nothing_recorded();
}

int main(void)
{
    const app_record_config_t config = { .buffer = s_ring, .capacity = sizeof(s_ring) };
    memset(fake.mem, 0xFF, sizeof(fake.mem)); /* An erased flash reads all ones. */
    CHECK(app_record_create(&config, &s_record) == ESP_OK);
    CHECK(app_spi_setup(s_record) == ESP_OK);
    CHECK(app_spi_start() == ESP_OK); /* Takes the {55,53,19,48} grant, brings the bus up. */
    CHECK(fake.cs_configured && fake.cs_level == 1); /* CS idles deselected. */
    RUN_TEST(test_jedec_frame);
    RUN_TEST(test_program_split);
    RUN_TEST(test_sector_erase_frame);
    RUN_TEST(test_chip_erase_frame);
    RUN_TEST(test_erase_chip_needs_confirmation);
    RUN_TEST(test_clock_bounds);
    RUN_TEST(test_jedec_reads_and_records);
    RUN_TEST(test_read_program_roundtrip_is_recorded);
    RUN_TEST(test_program_splits_pages_on_the_wire);
    RUN_TEST(test_erase_sector_waits_and_records);
    RUN_TEST(test_verify_match_and_mismatch);
    RUN_TEST(test_raw_sends_the_frame);
    RUN_TEST(test_over_limit_is_refused_not_recorded);
    CHECK(app_spi_stop() == ESP_OK);
    return 0;
}
