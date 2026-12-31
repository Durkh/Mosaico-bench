// SPDX-License-Identifier: Apache-2.0
/* The I2C tool's recording path on the host: app_i2c.c runs against a fake I2C
 * master driver, the real app_record ring and the real pin grants. Every legal
 * transfer must append one complete record chunk (B1 regression: a full 255-byte
 * write_reg payload at either register width used to transfer but record nothing),
 * and an over-limit payload must be refused with an error, never silently dropped. */
#include <string.h>

#include "app_i2c.h"
#include "app_pins.h"
#include "app_record.h"
#include "app_record_tools.h"
#include "bsp/esp_mosaico.h"
#include "idf_shim.h"
#include "test_util.h"

/* --- The fake driver --- */

struct idf_i2c_bus {
    int magic;
};
struct idf_i2c_dev {
    uint16_t addr;
    uint32_t speed_hz;
};

static struct idf_i2c_bus s_bus;
static struct idf_i2c_dev s_dev;

static struct {
    bool installed;
    uint16_t addr;
    uint32_t speed_hz;
    uint8_t tx[2 + APP_I2C_MAX_LEN]; /* The biggest legal wire frame. */
    size_t tx_len;
} fake;

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *config,
                             i2c_master_bus_handle_t *out)
{
    CHECK(config != NULL && out != NULL);
    CHECK(config->i2c_port == BSP_SUBBOARD_I2C_PORT_V1_2);
    CHECK(config->sda_io_num == BSP_SUBBOARD_I2C_SDA);
    CHECK(config->scl_io_num == BSP_SUBBOARD_I2C_SCL);
    CHECK(config->clk_source == I2C_CLK_SRC_DEFAULT);
    CHECK(config->glitch_ignore_cnt == 7);
    CHECK(config->flags.enable_internal_pullup);
    *out = &s_bus;
    return ESP_OK;
}

esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus)
{
    CHECK(bus == &s_bus);
    return ESP_OK;
}

esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t address, int timeout_ms)
{
    (void)bus;
    (void)address;
    (void)timeout_ms;
    return ESP_OK; /* Every probe ACKs; the scan path is not under test here. */
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *out)
{
    CHECK(bus == &s_bus && config != NULL && out != NULL);
    CHECK(config->dev_addr_length == I2C_ADDR_BIT_LEN_7);
    fake.installed = true;
    fake.addr = config->device_address;
    fake.speed_hz = config->scl_speed_hz;
    *out = &s_dev;
    return ESP_OK;
}

esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev)
{
    CHECK(dev == &s_dev);
    fake.installed = false;
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buffer,
                              size_t size, int timeout_ms)
{
    (void)dev;
    (void)timeout_ms;
    CHECK(fake.installed && size <= sizeof(fake.tx));
    memcpy(fake.tx, buffer, size);
    fake.tx_len = size;
    return ESP_OK;
}

esp_err_t i2c_master_receive(i2c_master_dev_handle_t dev, uint8_t *buffer,
                             size_t size, int timeout_ms)
{
    (void)dev;
    (void)timeout_ms;
    memset(buffer, 0xA5, size);
    return ESP_OK;
}

esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev,
                                      const uint8_t *write_buffer, size_t write_size,
                                      uint8_t *read_buffer, size_t read_size,
                                      int timeout_ms)
{
    (void)dev;
    (void)timeout_ms;
    CHECK(fake.installed);
    memcpy(fake.tx, write_buffer, write_size);
    fake.tx_len = write_size;
    memset(read_buffer, 0xA5, read_size);
    return ESP_OK;
}

/* --- The record ring and the tests --- */

static uint8_t s_ring[4096];
static app_record_handle_t s_record;
static uint64_t s_cursor; /* The next unread entry; the tests append in order. */

/* Reads the entry the last transfer appended and checks it is the only one left. */
static void check_recorded(uint8_t op_code, uint16_t addr, uint16_t payload_len,
                           const uint8_t *payload)
{
    static uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    app_record_entry_t entry;
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_OK);
    CHECK(entry.source == APP_RECORD_SRC_I2C);
    CHECK(entry.kind == APP_RECORD_KIND_IN);
    CHECK(entry.len == (uint16_t)(8 + payload_len));
    app_tool_op_t op;
    CHECK(app_tool_op_decode(buf, &op));
    CHECK(op.op == op_code);
    CHECK(op.addr == addr);
    CHECK(op.len == payload_len); /* The header's len is u16: 256/257 fit. */
    CHECK(op.result == 0);
    CHECK(payload_len == 0 || memcmp(buf + 8, payload, payload_len) == 0);
    s_cursor = entry.next;
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_ERR_NOT_FOUND);
}

static void fill_pattern(uint8_t *data, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++) {
        data[i] = (uint8_t)(seed + i);
    }
}

/* B1: a full 255-byte payload at 16-bit register width transfers 257 bytes and
 * must record them all — header, register bytes and payload. */
static void test_write_reg_16bit_full_payload_is_recorded(void)
{
    uint8_t data[APP_I2C_MAX_LEN];
    uint8_t payload[2 + APP_I2C_MAX_LEN];
    fill_pattern(data, sizeof(data), 0x10);
    payload[0] = 0x34; /* The register goes on the wire little-endian. */
    payload[1] = 0x00;
    memcpy(payload + 2, data, sizeof(data));

    CHECK(app_i2c_write_reg(0x50, 0x34, 16, data, sizeof(data)) == ESP_OK);
    CHECK(fake.addr == 0x50);
    CHECK(fake.tx_len == 2 + sizeof(data));
    CHECK(memcmp(fake.tx, payload, sizeof(payload)) == 0);
    check_recorded(APP_I2C_OP_WRITE_REG, 0x0050, 2 + sizeof(data), payload);
}

/* The same at 8-bit register width: 256 bytes, also over the old 255 guard. */
static void test_write_reg_8bit_full_payload_is_recorded(void)
{
    uint8_t data[APP_I2C_MAX_LEN];
    uint8_t payload[1 + APP_I2C_MAX_LEN];
    fill_pattern(data, sizeof(data), 0x60);
    payload[0] = 0x7F;
    memcpy(payload + 1, data, sizeof(data));

    CHECK(app_i2c_write_reg(0x50, 0x7F, 8, data, sizeof(data)) == ESP_OK);
    CHECK(fake.tx_len == 1 + sizeof(data));
    CHECK(memcmp(fake.tx, payload, sizeof(payload)) == 0);
    check_recorded(APP_I2C_OP_WRITE_REG, 0x0050, 1 + sizeof(data), payload);
}

/* A 16-bit register above 0xFF puts both bytes on the wire, little-endian. */
static void test_write_reg_16bit_carries_the_high_byte(void)
{
    const uint8_t data[2] = { 0xCE, 0xFA };
    const uint8_t payload[4] = { 0x34, 0x12, 0xCE, 0xFA };

    CHECK(app_i2c_write_reg(0x50, 0x1234, 16, data, sizeof(data)) == ESP_OK);
    CHECK(fake.tx_len == sizeof(payload));
    CHECK(memcmp(fake.tx, payload, sizeof(payload)) == 0);
    check_recorded(APP_I2C_OP_WRITE_REG, 0x0050, sizeof(payload), payload);
}

/* An 8-bit width cannot name a register above 0xFF: refused with an error,
 * not truncated, and nothing is recorded for the refusal. */
static void test_reg_above_0xff_is_refused_at_8bit_width(void)
{
    uint8_t data[2] = { 0xA5, 0xA5 };
    uint8_t out[2];
    CHECK(app_i2c_write_reg(0x50, 0x100, 8, data, sizeof(data)) == ESP_ERR_INVALID_ARG);
    CHECK(app_i2c_write_reg(0x50, 0xFFFF, 8, data, sizeof(data)) == ESP_ERR_INVALID_ARG);
    CHECK(app_i2c_read_reg(0x50, 0x1234, 8, out, sizeof(out)) == ESP_ERR_INVALID_ARG);
    app_record_entry_t entry;
    uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_ERR_NOT_FOUND);
}

/* Over-limit lengths are refused with an error before the bus is touched, and
 * nothing is recorded for them — not silently dropped after the fact. */
static void test_over_limit_payload_is_refused_not_recorded(void)
{
    uint8_t data[APP_I2C_MAX_LEN + 1];
    fill_pattern(data, sizeof(data), 0x90);
    CHECK(app_i2c_write_reg(0x50, 0x34, 16, data, sizeof(data)) == ESP_ERR_INVALID_ARG);
    CHECK(app_i2c_write_reg(0x50, 0x34, 8, data, sizeof(data)) == ESP_ERR_INVALID_ARG);
    CHECK(app_i2c_write(0x50, data, sizeof(data)) == ESP_ERR_INVALID_ARG);
    app_record_entry_t entry;
    uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_ERR_NOT_FOUND);
}

int main(void)
{
    const app_record_config_t config = { .buffer = s_ring, .capacity = sizeof(s_ring) };
    CHECK(app_record_create(&config, &s_record) == ESP_OK);
    CHECK(app_i2c_setup(s_record) == ESP_OK);
    CHECK(app_i2c_start() == ESP_OK); /* Takes the {0,1} grant and brings the fake bus up. */
    RUN_TEST(test_write_reg_16bit_full_payload_is_recorded);
    RUN_TEST(test_write_reg_8bit_full_payload_is_recorded);
    RUN_TEST(test_write_reg_16bit_carries_the_high_byte);
    RUN_TEST(test_reg_above_0xff_is_refused_at_8bit_width);
    RUN_TEST(test_over_limit_payload_is_refused_not_recorded);
    CHECK(app_i2c_stop() == ESP_OK);
    return 0;
}
