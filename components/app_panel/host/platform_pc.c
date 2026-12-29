// SPDX-License-Identifier: Apache-2.0
/* A pretend device for the simulator: a board that boots, a serial port and a
 * network that changes state. The component README lists the BENCH_SIM_* options. */
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_adc.h"
#include "app_panel.h"
#include "app_pins.h"
#include "app_record_tools.h"
#include "app_signal.h"
#include "gsp_sim_bridge.h"
#include "qrcodegen.h"

#define PRODUCER_MS        10
#define UART_CHUNK         64 /* What the device's driver delivers at a time. */
#define FLOOD_BYTES_PER_MS 90
#define RECORD_KB          1024
#define QR_MAX_VERSION     10
#define BUTTON_SCRIPT_MS   1000 /* BENCH_SIM_BUTTON: one scripted press per second. */
#define SPI_MEM_SIZE       0x10000 /* The fake flash: 64 KiB, four 4 KiB sectors. */
#define SIM_ADC_CAPTURE_RATE_HZ 10000 /* The scripted capture's combined rate. */
#define SIM_ADC_CAPTURE_FRAMES  4096  /* The scripted capture's window, in frames. */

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
    esp_gsp_handle_t ui;
    app_panel_handle_t panel;
    app_record_handle_t record;
    uint8_t *ring;
    void *timer;
    uint64_t started_ms, net_since_ms;
    size_t boot_line;
    uint64_t rx_bytes, flood_bytes;
    uint32_t overruns;
    app_chrome_event_t sim_button; /* BENCH_SIM_BUTTON: APP_CHROME_NONE when unset. */
    uint64_t next_button_ms;
    bool flood, busy, net_pinned, net_known, net_chosen;
    app_net_state_t net;
    app_uart_settings_t uart;
    /* The scripted I2C device: a scan finds 0x50 and 0x68, and a read answers
     * with what the last write left behind, so the comm panel round-trips. */
    struct {
        bool running, scan_pending, scan_done;
        uint64_t scan_done_ms;
        uint32_t rate_hz;
        uint8_t echo[16];
        size_t echo_len;
    } i2c;
    /* The scripted SPI flash: the JEDEC ID EF 40 18 and a memory that
     * programs, reads and erases round-trip through, so the tool panel works
     * end to end in the simulator. */
    struct {
        bool running;
        uint32_t clock_hz;
        bool have_jedec;
        uint8_t jedec[3];
        uint8_t mem[SPI_MEM_SIZE];
    } spi;
    /* The scripted ADC voltmeter: the ports fake the SAR with deterministic
     * signals (see scripted_mv), track min/max/mean per channel, freeze held
     * channels and progress a capture on its own, so the live rows and the
     * capture lines work in the simulator. The pin grant itself belongs to the
     * arbiter, scripted through BENCH_SIM_TOOLS as for every tool. */
    struct {
        bool running;
        uint32_t rate_hz;
        uint8_t averaging;
        bool chan_enabled[APP_ADC_CHANNEL_COUNT];
        bool chan_hold[APP_ADC_CHANNEL_COUNT];
        bool frozen[APP_ADC_CHANNEL_COUNT]; /* A held channel keeps its last value. */
        bool seen[APP_ADC_CHANNEL_COUNT];   /* A channel has shown a value once. */
        int16_t frozen_mv[APP_ADC_CHANNEL_COUNT]; /* The documented model is signed. */
        int16_t min_mv[APP_ADC_CHANNEL_COUNT];
        int16_t max_mv[APP_ADC_CHANNEL_COUNT];
        int16_t mean_mv[APP_ADC_CHANNEL_COUNT];
        app_adc_capture_state_t capture_state;
        uint64_t capture_start_ms; /* When the capture armed (or triggered), sim time. */
        uint64_t captured;
        uint64_t dropped;
        bool partial;
        size_t trigger_index;
        uint8_t capture_channels;
    } adc;
    /* The scripted signal tool: the sim has no LEDC/RMT/GPTIMER to drive, so the
     * ports fake the tool state and the frequency readout (see signal_fill); a
     * stop clears the readout and keeps the settings, as on the device. The pin
     * grant itself belongs to the arbiter, scripted through BENCH_SIM_TOOLS as
     * for every tool. */
    struct {
        bool running;
        app_sig_mode_t mode;
        uint32_t freq_hz;
        uint32_t duty_millipct;
        uint32_t pattern_runs;
        uint32_t pattern_total_us;
        uint32_t pattern_repeat_hz;
        app_signal_freq_t freq; /* The scripted counter readout; stops clear it. */
    } sig;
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

/* One I2C chunk in the pinned record format: the 8-byte op header, then the
 * payload, as the device's driver records it. */
static void sim_record_op(uint8_t op, uint16_t addr, uint16_t result,
                          const uint8_t *payload, size_t payload_len)
{
    uint8_t chunk[8 + 17];
    if (payload_len > sizeof(chunk) - 8) {
        payload_len = sizeof(chunk) - 8;
    }
    const app_tool_op_t header = {
        .op = op, .addr = addr, .len = (uint16_t)payload_len, .result = result
    };
    app_tool_op_encode(&header, chunk);
    if (payload_len != 0) {
        memcpy(chunk + 8, payload, payload_len);
    }
    app_record_append(device.record, APP_RECORD_SRC_I2C, APP_RECORD_KIND_IN,
                      (int64_t)gsp_sim_bridge_time_ms() * 1000, chunk, 8 + payload_len);
}

/* One SPI op in the pinned record format, mirroring the driver's chunk: the
 * 8-byte op header, then the full 24-bit address little-endian ahead of the
 * moved data; the JEDEC op carries just the ID bytes. */
static void sim_record_spi_op(uint8_t op, uint32_t addr, uint16_t result,
                              const uint8_t *data, size_t data_len, bool with_addr)
{
    static uint8_t chunk[8 + 3 + APP_SPI_MAX_LEN]; /* The sim has one producer. */
    if (data_len > APP_SPI_MAX_LEN) {
        data_len = APP_SPI_MAX_LEN;
    }
    const size_t prefix = with_addr ? 3 : 0;
    const size_t payload_len = prefix + data_len;
    const app_tool_op_t header = {
        .op = op,
        .addr = (uint16_t)(addr & 0xFFFF),
        .len = (uint16_t)payload_len,
        .result = result,
    };
    app_tool_op_encode(&header, chunk);
    if (with_addr) {
        chunk[8] = (uint8_t)addr;
        chunk[9] = (uint8_t)(addr >> 8);
        chunk[10] = (uint8_t)(addr >> 16);
    }
    if (data_len != 0) {
        memcpy(chunk + 8 + prefix, data, data_len);
    }
    app_record_append(device.record, APP_RECORD_SRC_SPI, APP_RECORD_KIND_IN,
                      (int64_t)gsp_sim_bridge_time_ms() * 1000, chunk, 8 + payload_len);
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

/* One scripted live sample, deterministic in time so a screenshot reproduces:
 * ch0 a triangle around mid-scale, ch1 a square wave, ch2 a slow ramp, ch3 a
 * slower triangle. The sim fakes millivolts directly (there is no SAR here, so
 * no raw conversion runs); the values stay inside the int16 range the signed
 * rows use. */
static uint16_t scripted_mv(uint8_t ch, uint64_t ms)
{
    switch (ch) {
    case 0: { /* Triangle 750..2550 mV over 4 s. */
        const uint64_t t = ms % 4000;
        return (uint16_t)(t < 2000 ? 750 + t * 9 / 10 : 2550 - (t - 2000) * 9 / 10);
    }
    case 1: /* Square 600/2400 mV, one second each way. */
        return (ms / 1000) % 2 == 0 ? 600 : 2400;
    case 2: /* Ramp 300..2900 mV over 8 s. */
        return (uint16_t)(300 + (ms % 8000) * 13 / 40);
    default: { /* Triangle 1200..2100 mV over 6 s. */
        const uint64_t t = ms % 6000;
        return (uint16_t)(t < 3000 ? 1200 + t * 3 / 10 : 2100 - (t - 3000) * 3 / 10);
    }
    }
}

/* Fills granted[] with the channels the arbiter's ADC grant holds; a channel
 * without its pin is a "no pin" row, as on a degraded start. */
static void adc_granted(bool granted[APP_ADC_CHANNEL_COUNT])
{
    granted[0] = granted[1] = granted[2] = granted[3] = false;
    app_pins_grant_t grants[APP_PIN_TOOL_COUNT];
    if (app_pins_snapshot(grants, APP_PIN_TOOL_COUNT) != (size_t)APP_PIN_TOOL_COUNT) {
        return;
    }
    const app_pins_grant_t *adc = &grants[APP_PIN_TOOL_ADC];
    if (!adc->running) {
        return;
    }
    for (uint8_t i = 0; i < adc->npins; i++) {
        switch (adc->pins[i]) {
        case 46: granted[0] = true; break;
        case 47: granted[1] = true; break;
        case 48: granted[2] = true; break;
        case 53: granted[3] = true; break;
        default: break;
        }
    }
}

/* Fills the ADC snapshot from the scripted signals: live rows with min/max/mean
 * tracked since start, per-channel hold freezing the displayed value, and the
 * capture state the scripted capture has reached. active follows the arbiter's
 * grant, so a degraded start shows the optional channels without their pins. */
static void adc_fill(app_adc_state_t *out, uint64_t now_ms)
{
    memset(out, 0, sizeof(*out));
    out->running = device.adc.running;
    out->rate_hz = device.adc.rate_hz;
    out->averaging = device.adc.averaging;
    bool granted[APP_ADC_CHANNEL_COUNT];
    adc_granted(granted);
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        app_adc_channel_t *c = &out->ch[ch];
        c->enabled = device.adc.chan_enabled[ch];
        c->hold = device.adc.chan_hold[ch];
        c->active = device.adc.running && granted[ch];
        if (!c->active) {
            continue;
        }
        int16_t mv = (int16_t)scripted_mv(ch, now_ms);
        if (c->hold) {
            if (!device.adc.frozen[ch]) {
                device.adc.frozen[ch] = true;
                device.adc.frozen_mv[ch] = mv;
            }
            mv = device.adc.frozen_mv[ch];
        } else {
            device.adc.frozen[ch] = false;
            if (mv < device.adc.min_mv[ch]) {
                device.adc.min_mv[ch] = mv;
            }
            if (mv > device.adc.max_mv[ch]) {
                device.adc.max_mv[ch] = mv;
            }
            if (!device.adc.seen[ch]) {
                device.adc.seen[ch] = true;
                device.adc.mean_mv[ch] = mv;
            } else {
                device.adc.mean_mv[ch] = (int16_t)((device.adc.mean_mv[ch] * 3 + mv) / 4);
            }
        }
        c->mv = mv;
        c->min_mv = device.adc.min_mv[ch];
        c->max_mv = device.adc.max_mv[ch];
        c->mean_mv = device.adc.mean_mv[ch];
    }
    out->capture_state = device.adc.capture_state;
    out->capture_rate_hz = SIM_ADC_CAPTURE_RATE_HZ;
    out->capture_channels = device.adc.capture_channels;
    out->capture_fed = device.adc.captured + device.adc.dropped;
    out->capture_captured = device.adc.captured;
    out->capture_dropped = device.adc.dropped;
    out->capture_partial = device.adc.partial;
    out->capture_trigger_index = device.adc.trigger_index;
    for (uint8_t i = 0; i < device.adc.capture_channels; i++) {
        out->capture_map[i] = i;
    }
}

/* Fills the signal snapshot from the scripted tool state. While FREQ mode runs
 * the counter readout follows the set pair and reports stable, as if the output
 * were looped back to GPIO38; a stop clears the readout (see port_signal_stop)
 * and keeps the settings, as on the device. */
static void signal_fill(app_signal_state_t *out)
{
    memset(out, 0, sizeof(*out));
    out->running = device.sig.running;
    out->mode = device.sig.mode;
    out->freq_hz = device.sig.freq_hz;
    out->duty_millipct = device.sig.duty_millipct;
    out->pattern_runs = device.sig.pattern_runs;
    out->pattern_total_us = device.sig.pattern_total_us;
    out->pattern_repeat_hz = device.sig.pattern_repeat_hz;
    if (device.sig.running && device.sig.mode == APP_SIG_MODE_FREQ) {
        out->freq.hz = device.sig.freq_hz;
        out->freq.duty_millipct = device.sig.duty_millipct;
        out->freq.stable = true;
    } else {
        out->freq = device.sig.freq;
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
    /* The queued scan lands after a moment, so the panel's lamp and line are
     * seen working; the hits are the scripted 0x50 and 0x68. */
    if (device.i2c.scan_pending && elapsed_ms >= device.i2c.scan_done_ms) {
        device.i2c.scan_pending = false;
        device.i2c.scan_done = true;
        const uint8_t payload[3] = { 2, 0x50, 0x68 }; /* A count byte, then addresses. */
        sim_record_op(APP_I2C_OP_SCAN, 0, 0, payload, sizeof(payload));
        fprintf(stderr, "panel_backend: i2c scan found 0x50, 0x68\n");
    }
    /* The scripted capture: after a moment it triggers, fills its window at the
     * scripted rate and ends clean, so the capture lines work in the sim. */
    if (device.adc.running) {
        const uint64_t spent_ms = elapsed_ms - device.adc.capture_start_ms;
        if (device.adc.capture_state == APP_ADC_CAPTURE_ARMED && spent_ms >= 1000) {
            device.adc.capture_state = APP_ADC_CAPTURE_CAPTURING;
            device.adc.capture_start_ms = elapsed_ms;
            fprintf(stderr, "panel_backend: adc capture triggered\n");
        } else if (device.adc.capture_state == APP_ADC_CAPTURE_CAPTURING) {
            device.adc.captured = spent_ms * SIM_ADC_CAPTURE_RATE_HZ / 1000;
            if (device.adc.captured >= SIM_ADC_CAPTURE_FRAMES) {
                device.adc.captured = SIM_ADC_CAPTURE_FRAMES;
                device.adc.capture_state = APP_ADC_CAPTURE_DONE;
                device.adc.trigger_index = 512;
                fprintf(stderr, "panel_backend: adc capture done: %" PRIu64 " samples\n",
                        device.adc.captured);
            }
        }
    }
    if (device.sim_button != APP_CHROME_NONE && elapsed_ms >= device.next_button_ms) {
        device.next_button_ms = elapsed_ms + BUTTON_SCRIPT_MS;
        /* The same post path the device's button task uses; the panel applies it on
         * its next tick. The log line lets a headless run show what was pressed. */
        (void)app_panel_post_button(device.panel, device.sim_button);
        fprintf(stderr, "panel_backend: BENCH_SIM_BUTTON %s\n",
                device.sim_button == APP_CHROME_TOGGLE ? "short -> toggle chrome"
                                                       : "long -> uart home");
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
    out->i2c.running = device.i2c.running;
    out->i2c.rate_hz = device.i2c.rate_hz;
    out->i2c.scanning = device.i2c.scan_pending;
    out->i2c.nhits = device.i2c.scan_done ? 2 : 0;
    out->i2c.hits[0].addr = 0x50;
    out->i2c.hits[1].addr = 0x68;
    out->spi.running = device.spi.running;
    out->spi.clock_hz = device.spi.clock_hz;
    out->spi.wiring_warning = device.spi.clock_hz > APP_SPI_CLOCK_WARN_HZ;
    out->spi.have_jedec = device.spi.have_jedec;
    memcpy(out->spi.jedec, device.spi.jedec, sizeof(out->spi.jedec));
    adc_fill(&out->adc, gsp_sim_bridge_time_ms() - device.started_ms);
    signal_fill(&out->sig);
    out->rx_bytes = device.rx_bytes;
    out->overruns = device.overruns;
    out->pin = "000042";
    out->ntools = app_pins_snapshot(out->tools, APP_PIN_TOOL_COUNT);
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

/* The fake device has no TX line to hold; the break is only observed in the
 * log, as on the real device the 250 ms break runs in its own task. */
static esp_err_t port_send_break(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: break\n");
    return ESP_OK;
}

static esp_err_t port_scene_goto(void *ctx, int scene)
{
    (void)ctx;
    if (scene < 0 || scene >= APP_PANEL_SCENE_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    fprintf(stderr, "panel_backend: goto scene %d\n", scene);
    /* The owner picks the transition; the bundle swipes horizontally. */
    return esp_gsp_goto_scene(device.ui, (uint16_t)scene, ESP_GSP_SLIDE_LEFT) == ESP_GSP_OK
               ? ESP_OK
               : ESP_FAIL;
}

static void port_scene_changed(void *ctx, int scene)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: scene %d\n", scene);
}

static esp_err_t port_stop_tool(void *ctx, int tool)
{
    (void)ctx;
    if (tool < 0 || tool >= APP_PIN_TOOL_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    fprintf(stderr, "panel_backend: stop tool %s\n", app_pins_tool_name((app_pin_tool_t)tool));
    if (tool == APP_PIN_TOOL_I2C) {
        /* As on the device, the fake bus and its grant go down together. */
        device.i2c.running = false;
        device.i2c.scan_pending = false;
    }
    if (tool == APP_PIN_TOOL_SPI) {
        /* The same ownership: the fake flash goes down with its grant. */
        device.spi.running = false;
    }
    if (tool == APP_PIN_TOOL_ADC) {
        /* The same ownership: the fake voltmeter goes down with its grant. */
        device.adc.running = false;
    }
    if (tool == APP_PIN_TOOL_PWM) {
        /* And again: stopping the tool stops the output and clears the readout,
         * while the settings and the mode stay (as on the device). */
        device.sig.running = false;
        device.sig.freq.hz = 0;
        device.sig.freq.duty_millipct = 0;
        device.sig.freq.stable = false;
    }
    return app_pins_stop((app_pin_tool_t)tool);
}

/* The scripted I2C device. The sim has no bus to drive, so the ports fake one:
 * a scan finds 0x50 and 0x68, and a read answers with what the last write left
 * behind, so the comm panel round-trips in the simulator. The pin grant itself
 * belongs to the arbiter, scripted through BENCH_SIM_TOOLS as for every tool. */
static esp_err_t port_i2c_start(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: i2c start\n");
    device.i2c.running = true;
    return ESP_OK;
}

static esp_err_t port_i2c_stop(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: i2c stop\n");
    device.i2c.running = false;
    device.i2c.scan_pending = false;
    return ESP_OK;
}

static esp_err_t port_i2c_scan_request(void *ctx)
{
    (void)ctx;
    if (!device.i2c.running || device.i2c.scan_pending) {
        return ESP_ERR_INVALID_STATE;
    }
    fprintf(stderr, "panel_backend: i2c scan queued\n");
    device.i2c.scan_pending = true;
    device.i2c.scan_done_ms = gsp_sim_bridge_time_ms() + 1500;
    return ESP_OK;
}

static esp_err_t port_i2c_set_rate(void *ctx, uint32_t hz)
{
    (void)ctx;
    device.i2c.rate_hz = hz;
    fprintf(stderr, "panel_backend: i2c rate %" PRIu32 " Hz\n", hz);
    return ESP_OK;
}

static esp_err_t port_i2c_transfer(void *ctx, app_i2c_transfer_t *request)
{
    (void)ctx;
    if (!device.i2c.running) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool writes = request->op == APP_I2C_OP_WRITE || request->op == APP_I2C_OP_WRITE_REG;
    char line[96];
    size_t used = (size_t)snprintf(line, sizeof(line), "panel_backend: i2c %s 0x%02X len %u:",
                                   writes
                                       ? (request->op == APP_I2C_OP_WRITE ? "write" : "write-reg")
                                       : (request->op == APP_I2C_OP_READ ? "read" : "read-reg"),
                                   request->addr, request->len);
    uint8_t payload[17]; /* A register byte, then the data the wire saw. */
    size_t payload_len = 0;
    if (writes) {
        const size_t n = request->len < sizeof(device.i2c.echo)
                             ? request->len
                             : sizeof(device.i2c.echo);
        memcpy(device.i2c.echo, request->data, n);
        device.i2c.echo_len = n;
        if (request->op == APP_I2C_OP_WRITE_REG) {
            payload[payload_len++] = request->reg;
        }
        for (size_t i = 0; i < n; i++) {
            payload[payload_len++] = device.i2c.echo[i];
            used += (size_t)snprintf(line + used, sizeof(line) - used, " %02X", device.i2c.echo[i]);
        }
    } else {
        const size_t n = request->len < request->out_cap ? request->len : request->out_cap;
        memset(request->out, 0, n);
        memcpy(request->out, device.i2c.echo, n < device.i2c.echo_len ? n : device.i2c.echo_len);
        request->out_len = n;
        for (size_t i = 0; i < n; i++) {
            payload[payload_len++] = request->out[i];
            used += (size_t)snprintf(line + used, sizeof(line) - used, " %02X", request->out[i]);
        }
    }
    fprintf(stderr, "%s\n", line);
    sim_record_op(request->op, request->addr, 0, payload, payload_len);
    return ESP_OK;
}

/* The scripted SPI flash. The sim has no bus to drive, so the ports fake one:
 * a JEDEC ID of EF 40 18 and a memory that programs, reads and erases
 * round-trip through, so the tool panel works end to end in the simulator.
 * Programming clears bits only, as on a real NOR part: writing over set bits
 * needs an erase first. The pin grant itself belongs to the arbiter, scripted
 * through BENCH_SIM_TOOLS as for every tool. */
static esp_err_t port_spi_start(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: spi start\n");
    device.spi.running = true;
    return ESP_OK;
}

static esp_err_t port_spi_stop(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: spi stop\n");
    device.spi.running = false;
    return ESP_OK;
}

static esp_err_t port_spi_jedec(void *ctx, uint8_t id[3])
{
    if (!device.spi.running) {
        return ESP_ERR_INVALID_STATE;
    }
    id[0] = 0xEF;
    id[1] = 0x40;
    id[2] = 0x18;
    device.spi.jedec[0] = 0xEF;
    device.spi.jedec[1] = 0x40;
    device.spi.jedec[2] = 0x18;
    device.spi.have_jedec = true;
    fprintf(stderr, "panel_backend: spi jedec EF 40 18\n");
    sim_record_spi_op(APP_SPI_OP_JEDEC, 0, 0, id, 3, false);
    return ESP_OK;
}

static esp_err_t port_spi_set_clock(void *ctx, uint32_t hz)
{
    if (hz < APP_SPI_CLOCK_MIN_HZ || hz > APP_SPI_CLOCK_MAX_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    device.spi.clock_hz = hz;
    fprintf(stderr, "panel_backend: spi clock %" PRIu32 " Hz\n", hz);
    return ESP_OK;
}

static esp_err_t port_spi_read(void *ctx, uint32_t addr, uint8_t *out, size_t cap, size_t *len)
{
    if (!device.spi.running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (out == NULL || len == NULL || cap == 0 || cap > APP_SPI_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t at = addr & (SPI_MEM_SIZE - 1);
    for (size_t i = 0; i < cap; i++) {
        out[i] = device.spi.mem[(at + i) & (SPI_MEM_SIZE - 1)];
    }
    *len = cap;
    fprintf(stderr, "panel_backend: spi read 0x%06X len %u\n", addr, (unsigned)cap);
    sim_record_spi_op(APP_SPI_OP_READ, addr, 0, out, cap, true);
    return ESP_OK;
}

static esp_err_t port_spi_program(void *ctx, uint32_t addr, const uint8_t *data, size_t len)
{
    if (!device.spi.running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (data == NULL || len == 0 || len > APP_SPI_MAX_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t at = addr & (SPI_MEM_SIZE - 1);
    for (size_t i = 0; i < len; i++) {
        device.spi.mem[at++ & (SPI_MEM_SIZE - 1)] &= data[i]; /* NOR: clear bits only. */
    }
    fprintf(stderr, "panel_backend: spi program 0x%06X len %u\n", addr, (unsigned)len);
    sim_record_spi_op(APP_SPI_OP_PROGRAM, addr, 0, data, len, true);
    return ESP_OK;
}

static esp_err_t port_spi_erase_sector(void *ctx, uint32_t addr)
{
    if (!device.spi.running) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t sector = (addr & (SPI_MEM_SIZE - 1)) & ~0xFFFu;
    memset(&device.spi.mem[sector], 0xFF, 0x1000);
    fprintf(stderr, "panel_backend: spi erase sector 0x%06X\n", sector);
    sim_record_spi_op(APP_SPI_OP_ERASE_SECTOR, addr, 0, NULL, 0, true);
    return ESP_OK;
}

static esp_err_t port_spi_erase_chip(void *ctx, bool confirmed)
{
    if (!device.spi.running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!confirmed) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(device.spi.mem, 0xFF, sizeof(device.spi.mem));
    fprintf(stderr, "panel_backend: spi erase chip\n");
    sim_record_spi_op(APP_SPI_OP_ERASE_CHIP, 0, 0, NULL, 0, false);
    return ESP_OK;
}

/* The scripted ADC voltmeter. The sim has no SAR to drive, so the ports fake
 * one: the live rows come from the scripted signals (see adc_fill) and a
 * capture arms, triggers and completes on its own (see produce). The pin grant
 * itself belongs to the arbiter, scripted through BENCH_SIM_TOOLS as for every
 * tool; a start against a running SPI succeeds degraded there. */
static esp_err_t port_adc_start(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: adc start\n");
    device.adc.running = true;
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        device.adc.min_mv[ch] = INT16_MAX; /* Signed rows: the first sample always wins. */
        device.adc.max_mv[ch] = INT16_MIN;
        device.adc.seen[ch] = false;
        device.adc.frozen[ch] = false;
    }
    return ESP_OK;
}

static esp_err_t port_adc_stop(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: adc stop\n");
    device.adc.running = false;
    return ESP_OK;
}

static esp_err_t port_adc_set_rate(void *ctx, uint32_t hz)
{
    if (hz < APP_ADC_RATE_MIN_HZ || hz > APP_ADC_RATE_MAX_HZ) {
        return ESP_ERR_INVALID_ARG;
    }
    device.adc.rate_hz = hz;
    fprintf(stderr, "panel_backend: adc rate %" PRIu32 " S/s\n", hz);
    return ESP_OK;
}

static esp_err_t port_adc_set_averaging(void *ctx, uint8_t n)
{
    if (n != 1 && n != 4 && n != 16 && n != 64) {
        return ESP_ERR_INVALID_ARG;
    }
    device.adc.averaging = n;
    fprintf(stderr, "panel_backend: adc averaging x%u\n", (unsigned)n);
    return ESP_OK;
}

static esp_err_t port_adc_set_channel_enabled(void *ctx, uint8_t ch, bool on)
{
    if (ch >= APP_ADC_CHANNEL_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    device.adc.chan_enabled[ch] = on;
    fprintf(stderr, "panel_backend: adc ch%u %s\n", (unsigned)ch, on ? "enabled" : "disabled");
    return ESP_OK;
}

static esp_err_t port_adc_set_hold(void *ctx, uint8_t ch, bool on)
{
    if (ch >= APP_ADC_CHANNEL_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }
    device.adc.chan_hold[ch] = on;
    return ESP_OK;
}

static esp_err_t port_adc_capture_arm(void *ctx)
{
    if (!device.adc.running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (device.adc.capture_state == APP_ADC_CAPTURE_ARMED ||
        device.adc.capture_state == APP_ADC_CAPTURE_CAPTURING) {
        return ESP_ERR_INVALID_STATE;
    }
    bool granted[APP_ADC_CHANNEL_COUNT];
    adc_granted(granted);
    uint8_t planes = 0;
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        if (device.adc.chan_enabled[ch] && granted[ch]) {
            planes++;
        }
    }
    fprintf(stderr, "panel_backend: adc capture armed on %u plane%s\n", (unsigned)planes,
            planes == 1 ? "" : "s");
    device.adc.capture_state = APP_ADC_CAPTURE_ARMED;
    device.adc.capture_start_ms = gsp_sim_bridge_time_ms() - device.started_ms;
    device.adc.captured = 0;
    device.adc.dropped = 0;
    device.adc.partial = false;
    device.adc.trigger_index = 0;
    device.adc.capture_channels = planes;
    return ESP_OK;
}

static esp_err_t port_adc_capture_stop(void *ctx)
{
    if (device.adc.capture_state != APP_ADC_CAPTURE_ARMED &&
        device.adc.capture_state != APP_ADC_CAPTURE_CAPTURING) {
        return ESP_ERR_INVALID_STATE;
    }
    const bool was_capturing = device.adc.capture_state == APP_ADC_CAPTURE_CAPTURING;
    fprintf(stderr, "panel_backend: adc capture stopped early\n");
    device.adc.capture_state = APP_ADC_CAPTURE_DONE;
    if (was_capturing) {
        /* The unfilled frames count as dropped, never silent, as on the device. */
        device.adc.dropped += SIM_ADC_CAPTURE_FRAMES - device.adc.captured;
        device.adc.partial = true;
    }
    return ESP_OK;
}

/* The scripted signal tool. The ports fake the service's state machine: RMT
 * needs a pattern before it can run, a mode change while running stops the
 * previous mode's output first, and the bounds match the service's. The scene
 * cannot edit patterns (the web tool does), so there is no pattern port. */
static esp_err_t port_signal_start(void *ctx)
{
    (void)ctx;
    if (device.sig.mode == APP_SIG_MODE_RMT && device.sig.pattern_runs == 0) {
        fprintf(stderr, "panel_backend: signal start refused: RMT needs a pattern\n");
        return ESP_ERR_INVALID_STATE;
    }
    fprintf(stderr, "panel_backend: signal start (mode %u)\n", (unsigned)device.sig.mode);
    device.sig.running = true;
    return ESP_OK;
}

static esp_err_t port_signal_stop(void *ctx)
{
    (void)ctx;
    fprintf(stderr, "panel_backend: signal stop\n");
    device.sig.running = false;
    device.sig.freq.hz = 0; /* The readout does not outlive the tool. */
    device.sig.freq.duty_millipct = 0;
    device.sig.freq.stable = false;
    return ESP_OK;
}

static esp_err_t port_signal_set_mode(void *ctx, app_sig_mode_t mode)
{
    if (mode != APP_SIG_MODE_PWM && mode != APP_SIG_MODE_FREQ && mode != APP_SIG_MODE_RMT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (mode == device.sig.mode) {
        return ESP_OK; /* Same mode: nothing to stop or restart. */
    }
    if (device.sig.running) {
        if (mode == APP_SIG_MODE_RMT && device.sig.pattern_runs == 0) {
            return ESP_ERR_INVALID_STATE; /* RMT needs a pattern first. */
        }
        /* The pinned rule: the previous mode's output stops first, and the
         * readout does not outlive the counter. */
        device.sig.freq.hz = 0;
        device.sig.freq.duty_millipct = 0;
        device.sig.freq.stable = false;
    }
    fprintf(stderr, "panel_backend: signal mode -> %u\n", (unsigned)mode);
    device.sig.mode = mode;
    return ESP_OK;
}

static esp_err_t port_signal_pwm_set(void *ctx, uint32_t freq_hz, uint32_t duty_millipct)
{
    if (freq_hz < APP_SIG_FREQ_MIN_HZ || freq_hz > APP_SIG_FREQ_MAX_HZ ||
        duty_millipct > APP_SIG_DUTY_MAX_MILLIPCT) {
        return ESP_ERR_INVALID_ARG;
    }
    fprintf(stderr, "panel_backend: signal pwm %" PRIu32 " Hz, %" PRIu32 "/1000 %%\n",
            freq_hz, duty_millipct);
    device.sig.freq_hz = freq_hz;
    device.sig.duty_millipct = duty_millipct;
    return ESP_OK;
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

/* True when tool's current grant is degraded (an optional pin is held). */
static bool degraded_tool(app_pin_tool_t tool)
{
    app_pins_grant_t grants[APP_PIN_TOOL_COUNT];
    return app_pins_snapshot(grants, APP_PIN_TOOL_COUNT) == APP_PIN_TOOL_COUNT &&
           grants[tool].running && grants[tool].degraded;
}

/* Starts a tool through the arbiter. The script is authoritative, so a
 * conflicting start is confirmed instead of waiting for a client. */
static void start_tool(app_pin_tool_t tool)
{
    app_pins_conflict_t conflicts[APP_PIN_TOOL_COUNT];
    size_t nconflicts = 0;
    const app_pins_start_t result =
        app_pins_start(tool, conflicts, APP_PIN_TOOL_COUNT, &nconflicts);
    if (result == APP_PINS_START_NEED_CONFIRM) {
        if (app_pins_confirm(tool) != ESP_OK) {
            fprintf(stderr, "panel_backend: BENCH_SIM_TOOLS: %s not confirmed\n",
                    app_pins_tool_name(tool));
            return;
        }
    } else if (result != APP_PINS_START_OK) {
        fprintf(stderr, "panel_backend: BENCH_SIM_TOOLS: %s refused\n",
                app_pins_tool_name(tool));
        return;
    }
    fprintf(stderr, "panel_backend: tool %s running%s\n", app_pins_tool_name(tool),
            degraded_tool(tool) ? " (degraded)" : "");
}

/* One "name:mode" entry of BENCH_SIM_TOOLS. "run" starts the tool; "degraded"
 * starts it and forces a degraded grant: only the ADC has optional pins, and
 * only SPI holds them (GPIO48/53), so the sim starts SPI first. The UART is
 * ignored; it always runs and can never be scripted. */
static void script_tool(const char *entry)
{
    char name[16];
    size_t used = 0;
    while (entry[used] != '\0' && entry[used] != ':') {
        if (used < sizeof(name) - 1) {
            name[used] = entry[used];
        }
        used++;
    }
    name[used] = '\0';
    const char *mode = entry[used] == ':' ? entry + used + 1 : "run";
    app_pin_tool_t tool = APP_PIN_TOOL_COUNT;
    for (int t = 0; t < APP_PIN_TOOL_COUNT; t++) {
        if (strcmp(name, app_pins_tool_name((app_pin_tool_t)t)) == 0) {
            tool = (app_pin_tool_t)t;
            break;
        }
    }
    if (tool == APP_PIN_TOOL_UART) {
        fprintf(stderr, "panel_backend: BENCH_SIM_TOOLS: uart always runs\n");
        return;
    }
    if (tool == APP_PIN_TOOL_COUNT) {
        fprintf(stderr, "panel_backend: BENCH_SIM_TOOLS: unknown tool '%s'\n", name);
        return;
    }
    if (strcmp(mode, "degraded") == 0 && tool == APP_PIN_TOOL_ADC &&
        !app_pins_is_running(APP_PIN_TOOL_SPI)) {
        start_tool(APP_PIN_TOOL_SPI); /* the only holder of the ADC's optional pins */
    } else if (strcmp(mode, "run") != 0 && strcmp(mode, "degraded") != 0) {
        fprintf(stderr, "panel_backend: BENCH_SIM_TOOLS: bad mode '%s' for %s\n", mode, name);
        return;
    }
    start_tool(tool);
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
    /* A scripted AI button, e.g. BENCH_SIM_BUTTON=short: the mapped event is posted
     * once per second, so a headless run can show the chrome toggle. */
    const char *button = getenv("BENCH_SIM_BUTTON");
    if (button != NULL && button[0] != '\0') {
        if (strcmp(button, "short") == 0) {
            device.sim_button = APP_CHROME_TOGGLE;
        } else if (strcmp(button, "long") == 0) {
            device.sim_button = APP_CHROME_UART_HOME;
        } else {
            fprintf(stderr, "panel_backend: BENCH_SIM_BUTTON: unknown value '%s'\n", button);
        }
    }
    /* Scripted tool grants, e.g. BENCH_SIM_TOOLS=i2c:run,adc:degraded. */
    const char *tools = getenv("BENCH_SIM_TOOLS");
    while (tools != NULL && *tools != '\0') {
        const char *comma = strchr(tools, ',');
        size_t len = comma != NULL ? (size_t)(comma - tools) : strlen(tools);
        char entry[32];
        if (len >= sizeof(entry)) {
            len = sizeof(entry) - 1;
        }
        memcpy(entry, tools, len);
        entry[len] = '\0';
        script_tool(entry);
        tools = comma != NULL ? comma + 1 : comma;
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
    device.ui = ui;
    app_pins_create(NULL, NULL); /* The arbiter state is valid from static init. */
    read_options();
    device.uart = APP_UART_SETTINGS_DEFAULT;
    device.i2c.rate_hz = APP_I2C_RATE_DEFAULT_HZ; /* The driver's rate at start. */
    device.spi.clock_hz = APP_SPI_CLOCK_DEFAULT_HZ; /* The driver's clock at start. */
    device.adc.rate_hz = APP_ADC_RATE_DEFAULT_HZ; /* The driver's rate at start. */
    device.adc.averaging = 1; /* The driver's averaging at start. */
    device.adc.chan_enabled[0] = true; /* GPIO46/47 are the required pins; 48/53 opt-in. */
    device.adc.chan_enabled[1] = true;
    device.sig.mode = APP_SIG_MODE_PWM; /* The service's defaults at setup. */
    device.sig.freq_hz = 1000;
    device.sig.duty_millipct = 50000;
    device.sig.pattern_repeat_hz = 100;
    memset(device.spi.mem, 0xFF, sizeof(device.spi.mem)); /* A fresh, erased part. */
    device.started_ms = device.net_since_ms = gsp_sim_bridge_time_ms();
    device.next_button_ms = BUTTON_SCRIPT_MS; /* The first scripted press waits 1 s. */
    const esp_err_t err = create_record();
    if (err != ESP_OK) {
        return err;
    }
    const app_panel_ports_t ports = {
        .record = device.record,
        .status = port_status,
        .send = port_send,
        .apply = port_apply,
        .send_break = port_send_break,
        .retry_wifi = port_retry_wifi,
        .use_own_network = port_use_own_network,
        .qr = port_qr,
        .scene_goto = port_scene_goto,
        .scene_changed = port_scene_changed,
        .stop_tool = port_stop_tool,
        .i2c_start = port_i2c_start,
        .i2c_stop = port_i2c_stop,
        .i2c_scan_request = port_i2c_scan_request,
        .i2c_set_rate = port_i2c_set_rate,
        .i2c_transfer = port_i2c_transfer,
        .spi_start = port_spi_start,
        .spi_stop = port_spi_stop,
        .spi_jedec = port_spi_jedec,
        .spi_set_clock = port_spi_set_clock,
        .spi_read = port_spi_read,
        .spi_program = port_spi_program,
        .spi_erase_sector = port_spi_erase_sector,
        .spi_erase_chip = port_spi_erase_chip,
        .adc_start = port_adc_start,
        .adc_stop = port_adc_stop,
        .adc_set_rate = port_adc_set_rate,
        .adc_set_averaging = port_adc_set_averaging,
        .adc_set_channel_enabled = port_adc_set_channel_enabled,
        .adc_set_hold = port_adc_set_hold,
        .adc_capture_arm = port_adc_capture_arm,
        .adc_capture_stop = port_adc_capture_stop,
        .signal_start = port_signal_start,
        .signal_stop = port_signal_stop,
        .signal_set_mode = port_signal_set_mode,
        .signal_pwm_set = port_signal_pwm_set,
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
