// SPDX-License-Identifier: Apache-2.0
/* A pretend device for the simulator: a board that boots, a serial port and a
 * network that changes state. The component README lists the BENCH_SIM_* options. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_panel.h"
#include "gsp_sim_bridge.h"
#include "qrcodegen.h"

#define PRODUCER_MS        10
#define UART_CHUNK         64 /* What the device's driver delivers at a time. */
#define FLOOD_BYTES_PER_MS 90
#define RECORD_KB          1024
#define QR_MAX_VERSION     10

typedef struct {
    uint32_t at_ms;
    const char *text;
} script_line_t;

static const script_line_t BOOT_LOG[] = {
    { 300, "U-Boot 2024.07 (Dec 25 2026)\r\n\r\nDRAM:  512 MiB\r\nMMC:   mmc@0: 0\r\n" },
    { 700, "Hit any key to stop autoboot:  3 " },
    { 1000, "\b\b2 " },
    { 1300, "\b\b1 " },
    { 1600, "\b\b0 \r\n## Booting kernel from 80800000 ...\r\n" },
    { 1800, "[    0.000000] Booting Linux on CPU 0x0\r\n" },
    { 1900, "[    1.838214] mmc0: new HS200 MMC card at address 0001\r\n" },
    { 2000, "[    1.861377]  mmcblk0: p1 p2\r\n" },
    { 2100, "[    2.107733] EXT4-fs (mmcblk0p2): mounted filesystem with ordered data mode.\r\n" },
    { 2200, "[    2.121950] VFS: Mounted root (ext4 filesystem) readonly on device 179:2.\r\n" },
    { 2300, "[    2.140266] Run /sbin/init as init process\r\n" },
    { 2600, "Starting syslogd: \x1b[32mOK\x1b[0m\r\nStarting network: \x1b[32mOK\x1b[0m\r\n" },
    { 2900, "\r\nWelcome to Buildroot\r\nbuildroot login: " },
};
#define BOOT_LINES (sizeof(BOOT_LOG) / sizeof(BOOT_LOG[0]))

static const char *const NET_STATES[] = {
    [APP_NET_STARTING] = "starting", [APP_NET_JOINING] = "joining", [APP_NET_JOINED] = "joined",
    [APP_NET_RETRYING] = "retrying", [APP_NET_OWN] = "own", [APP_NET_FAILED] = "failed",
};
#define NET_STATE_COUNT (sizeof(NET_STATES) / sizeof(NET_STATES[0]))

/* The bridge ABI has no caller context, so the pretend device lives here. */
static struct {
    app_panel_handle_t panel;
    app_record_handle_t record;
    uint8_t *ring;
    void *timer;
    uint64_t started_ms, net_since_ms;
    size_t boot_line;
    uint64_t rx_bytes, flood_bytes;
    uint32_t overruns;
    bool flood, busy, net_pinned, net_known, net_chosen;
    app_net_state_t net;
    app_uart_settings_t uart;
    uint8_t chunk[UART_CHUNK + 1];
    uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
    uint8_t qr_work[qrcodegen_BUFFER_LEN_FOR_VERSION(QR_MAX_VERSION)];
} device;

static bool option(const char *name)
{
    const char *value = getenv(name);
    return value && value[0] != '\0' && strcmp(value, "0") != 0;
}

static void receive(const void *data, size_t len)
{
    app_record_append(device.record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN,
                      (int64_t)gsp_sim_bridge_time_ms() * 1000, data, len);
    device.rx_bytes += len;
}

static void report(const char *text)
{
    app_record_append(device.record, APP_RECORD_SRC_SYSTEM, APP_RECORD_KIND_EVENT,
                      (int64_t)gsp_sim_bridge_time_ms() * 1000, text, strlen(text));
}

/* Lines that start with their own position, so that a screenshot shows how far
 * the panel has read. */
static void flood(uint64_t elapsed_ms)
{
    while (device.flood_bytes + UART_CHUNK <= elapsed_ms * FLOOD_BYTES_PER_MS) {
        for (size_t used = 0; used < UART_CHUNK; used += UART_CHUNK / 2) {
            snprintf((char *)device.chunk + used, UART_CHUNK / 2 + 1, "%10" PRIu64 " %-19s\r\n",
                     device.flood_bytes + used, "bytes before this");
        }
        receive(device.chunk, UART_CHUNK);
        device.flood_bytes += UART_CHUNK;
    }
}

static void enter_net(app_net_state_t state)
{
    device.net = state;
    device.net_since_ms = gsp_sim_bridge_time_ms();
}

/* Starts on its own network, as if the saved one were out of reach; Retry Wi-Fi
 * finds it, and later it is lost again. */
static void advance_net(void)
{
    const uint64_t spent_ms = gsp_sim_bridge_time_ms() - device.net_since_ms;
    if (device.net_pinned) {
        return;
    }
    if (device.net == APP_NET_STARTING && spent_ms > 1000) {
        enter_net(APP_NET_JOINING);
    } else if (device.net == APP_NET_JOINING && spent_ms > 3000) {
        enter_net(device.net_known ? APP_NET_JOINED : APP_NET_OWN);
    } else if (device.net == APP_NET_JOINED && spent_ms > 30000) {
        device.net_known = false;
        enter_net(APP_NET_RETRYING);
    } else if (device.net == APP_NET_RETRYING && spent_ms > 5000) {
        enter_net(APP_NET_OWN);
    }
}

static void produce(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    (void)ctx;
    const uint64_t elapsed_ms = gsp_sim_bridge_time_ms() - device.started_ms;
    if (device.flood) {
        flood(elapsed_ms);
    } else {
        while (device.boot_line < BOOT_LINES && elapsed_ms >= BOOT_LOG[device.boot_line].at_ms) {
            const char *text = BOOT_LOG[device.boot_line++].text;
            receive(text, strlen(text));
        }
    }
    advance_net();
}

static void port_status(void *ctx, app_panel_status_t *out)
{
    (void)ctx;
    const bool own = device.net == APP_NET_OWN;
    const bool saved = device.net == APP_NET_JOINING || device.net == APP_NET_JOINED ||
                       device.net == APP_NET_RETRYING;
    out->net.state = device.net;
    out->net.own_chosen = device.net_chosen;
    snprintf(out->net.ssid, sizeof(out->net.ssid), "%s",
             own ? "Mosaico-AB12" : saved ? "Workshop Wi-Fi 2.4 GHz" : "");
    snprintf(out->net.password, sizeof(out->net.password), "%s", own ? "fakepass23" : "");
    snprintf(out->net.ip, sizeof(out->net.ip), "%s",
             own ? "192.168.4.1" : device.net == APP_NET_JOINED ? "192.168.178.123" : "");
    out->uart = device.uart;
    out->rx_bytes = device.rx_bytes;
    out->overruns = device.overruns;
    out->pin = "000042";
}

static esp_err_t port_send(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    if (device.busy) {
        return ESP_ERR_TIMEOUT;
    }
    for (size_t i = 0; i < len; i++) {
        fprintf(stderr, "panel_backend: sent %02x\n", data[i]);
        const char *reply = data[i] == 0x03 ? "^C\r\nbuildroot login: " : "\r\nbuildroot login: ";
        receive(reply, strlen(reply));
    }
    return ESP_OK;
}

static esp_err_t port_apply(void *ctx, const app_uart_settings_t *settings)
{
    (void)ctx;
    if (device.busy || !app_uart_settings_valid(settings)) {
        return ESP_ERR_TIMEOUT;
    }
    device.uart = *settings;
    char text[sizeof("settings: ") + APP_UART_SETTINGS_TEXT_SIZE] = "settings: ";
    app_uart_settings_format(settings, text + strlen(text));
    fprintf(stderr, "panel_backend: %s\n", text);
    report(text);
    return ESP_OK;
}

static void port_retry_wifi(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: retry Wi-Fi\n");
    if (device.net == APP_NET_OWN || device.net == APP_NET_FAILED) {
        device.net_pinned = false;
        device.net_known = true;
        device.net_chosen = false;
        enter_net(APP_NET_JOINING);
    }
}

static void port_use_own_network(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: use own network\n");
    if (device.net == APP_NET_JOINED || device.net == APP_NET_RETRYING) {
        device.net_pinned = false;
        device.net_chosen = true;
        enter_net(APP_NET_OWN);
    }
}

static esp_err_t port_qr(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size)
{
    (void)ctx;
    if (!qrcodegen_encodeText(text, device.qr_work, device.qr, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, QR_MAX_VERSION, qrcodegen_Mask_AUTO, true)) {
        return ESP_ERR_INVALID_SIZE;
    }
    const int side = qrcodegen_getSize(device.qr);
    if ((size_t)side * (size_t)side > cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    for (int y = 0; y < side; y++) {
        for (int x = 0; x < side; x++) {
            *modules++ = qrcodegen_getModule(device.qr, x, y);
        }
    }
    *size = side;
    return ESP_OK;
}

static void read_options(void)
{
    device.flood = option("BENCH_SIM_FLOOD");
    device.busy = option("BENCH_SIM_BUSY");
    const char *losses = getenv("BENCH_SIM_LOSSES");
    device.overruns = losses ? (uint32_t)strtoul(losses, NULL, 10) : 0;
    const char *net = getenv("BENCH_SIM_NET");
    for (size_t i = 0; net && i < NET_STATE_COUNT; i++) {
        if (strcmp(net, NET_STATES[i]) == 0) {
            device.net = (app_net_state_t)i;
            device.net_pinned = true;
        }
    }
}

static esp_err_t create_record(void)
{
    const char *ring_kb = getenv("BENCH_SIM_RING_KB");
    const size_t capacity = (ring_kb ? strtoul(ring_kb, NULL, 10) : RECORD_KB) * 1024;
    device.ring = malloc(capacity);
    if (!device.ring) {
        return ESP_ERR_NO_MEM;
    }
    const app_record_config_t config = { .buffer = device.ring, .capacity = capacity };
    return app_record_create(&config, &device.record);
}

esp_gsp_err_t gsp_bridge_app_init(esp_gsp_handle_t ui)
{
    read_options();
    device.uart = APP_UART_SETTINGS_DEFAULT;
    device.started_ms = device.net_since_ms = gsp_sim_bridge_time_ms();
    const esp_err_t err = create_record();
    if (err != ESP_OK) {
        return err;
    }
    const app_panel_ports_t ports = {
        .record = device.record,
        .status = port_status,
        .send = port_send,
        .apply = port_apply,
        .retry_wifi = port_retry_wifi,
        .use_own_network = port_use_own_network,
        .qr = port_qr,
    };
    const esp_gsp_err_t panel_err = app_panel_create(ui, &ports, &device.panel);
    if (panel_err != ESP_GSP_OK) {
        return panel_err;
    }
    device.timer = esp_gsp_timer_create(ui, PRODUCER_MS, produce, NULL);
    return device.timer ? ESP_GSP_OK : ESP_GSP_ERR_NO_MEM;
}

/* Called after polling has ended and callbacks have settled; init may have failed. */
void gsp_bridge_app_deinit(esp_gsp_handle_t ui)
{
    fprintf(stderr, "panel_backend: %" PRIu64 " bytes received\n", device.rx_bytes);
    if (device.timer) {
        (void)esp_gsp_timer_delete(ui, device.timer);
    }
    const esp_gsp_err_t err = app_panel_destroy(&device.panel);
    if (err != ESP_GSP_OK) {
        /* Without its connection GSP cannot flush. The process ends now anyway. */
        fprintf(stderr, "panel_backend: panel not freed, GSP is gone (%d)\n", err);
        return;
    }
    app_record_destroy(&device.record);
    free(device.ring);
    device.ring = NULL;
}
