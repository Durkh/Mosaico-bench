// SPDX-License-Identifier: Apache-2.0
/* Runs the device screen's controller against a fake GSP that keeps what it is told.
 * The bundle has six scenes: the UART terminal (scene 0), the I2C tool (scene 1),
 * the SPI flash tool (scene 2), the ADC voltmeter (scene 3), the signal tool
 * (scene 4) and the system scene (scene 5). A swipe settles as a SCENE_CHANGED
 * event, the only way the panel changes scenes in these tests; the fake scene_goto
 * port commits it, as the owner does. */
#define _GNU_SOURCE /* memmem(), malloc_usable_size() */
#include <malloc.h>
#include <stdbool.h>
#include <string.h>

#include "app_panel.h"
#include "app_panel_qr.h"
#define GSP_BUNDLE_ENABLE_RAW_IDS 1
#include "bundle_gsp.h"
#include "test_util.h"

#define TICK_MS       50
#define STATUS_TICKS  10 /* Between two status calls. */
#define ALERT_TICKS   40
#define NET_GUARD_TICKS 20 /* A changed network button does not work for so long. */
#define REQUEST_TICKS 100 /* How long a requested setting is the base of the next one. */
#define BIND_LIMIT    192 /* The bundle's largest bind id is 186. */
#define TEXT_LIMIT    64
#define BLOCK         "\xe2\x96\x88" /* The cursor. */

/* Wiring-table colors, as app_panel.c sends them in native RGB565; kept in step with it. */
#define COLOR_ACCENT 0xFBC7u /* A running tool holds the pin. */
#define COLOR_HELD   0xF649u /* Held by another tool: the "owned by" notice. */
#define COLOR_IDLE   0xA513u /* An instrument pin, its tool not running. */
#define COLOR_DIM    0x2103u /* Unused, codec-muxed or a power pin. */

#define TEXT(bind)    gsp.texts[bind]
#define ROW(n)        TEXT(GSP_UART_BIND_ROW_##n)
#define VISIBLE(bind) gsp.visible[bind]
#define PRESS_UART(name)   press_uart(GSP_UART_ACTION_##name, 0)
#define PRESS_I2C(name)    press_i2c(GSP_I2C_ACTION_##name, 0)
#define PRESS_SPI(name)    press_spi(GSP_SPI_ACTION_##name, 0)
#define PRESS_ADC(name)    press_adc(GSP_ADC_ACTION_##name, 0)
#define PRESS_SIGNAL(name) press_signal(GSP_PWM_ACTION_##name, 0)
#define PRESS_SYSTEM(name) press_system(GSP_SYSTEM_ACTION_##name, 0)
#define CHOOSE_UART(name, value) press_uart(GSP_UART_ACTION_##name, value)
#define CHOOSE_I2C(name, value) press_i2c(GSP_I2C_ACTION_##name, value)
#define CHOOSE_SPI(name, value) press_spi(GSP_SPI_ACTION_##name, value)
#define CHOOSE_ADC(name, value) press_adc(GSP_ADC_ACTION_##name, value)
#define CHOOSE_SIGNAL(name, value) press_signal(GSP_PWM_ACTION_##name, value)

#define CHECK_TEXT(actual, expected) check_text(__LINE__, actual, expected)

#define PASSWORD      "pw23456789"
#define PASSWORD_TAIL "w23456789" /* Survives if only the first byte is cleared. */
#define PIN           "271828"
#define PIN_TAIL      "71828" /* Survives if only the first byte is cleared. */
#define QR_SIZE       21
#define QR_BLACK      0xA5 /* Distinct, to find the modules in memory. */
#define I2C_BUF       16   /* The panel's data and read caps; the fixture matches. */
#define SPI_BUF       64   /* The panel's longest read (SPI_LEN_MAX); the fixture matches. */

/* ---- The fake GSP ---- */

static struct {
    char texts[BIND_LIMIT][TEXT_LIMIT];
    bool visible[BIND_LIMIT];
    uint32_t colors[BIND_LIMIT];
    int text_updates, visible_updates, color_updates;
    int refuse; /* So many of the next updates fail. */

    int goto_calls;
    uint16_t last_goto_scene;
    esp_gsp_transition_t last_transition;

    esp_gsp_timer_cb_t tick;
    esp_gsp_event_cb_t event;
    void *tick_ctx, *event_ctx;
    int flushes;
    bool flush_fails;

    int codes, blanks;          /* Accepted images. */
    bool shows_code;            /* The last decoded image is not blank. */
    bool decoding, decoding_code;
    esp_gsp_err_t image_error;
    esp_gsp_image_options_t image;
} gsp;

static int instance;
#define UI ((esp_gsp_handle_t)(void *)&instance)

esp_gsp_err_t esp_gsp_set_text(esp_gsp_handle_t ui, uint16_t bind, const char *text)
{
    CHECK(ui == UI && bind < BIND_LIMIT && strlen(text) < TEXT_LIMIT);
    if (gsp.refuse > 0) {
        gsp.refuse--;
        return ESP_GSP_ERR_TIMEOUT;
    }
    gsp.text_updates++;
    strcpy(gsp.texts[bind], text);
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_set_visible(esp_gsp_handle_t ui, uint16_t bind, bool visible)
{
    CHECK(ui == UI && bind < BIND_LIMIT);
    if (gsp.refuse > 0) {
        gsp.refuse--;
        return ESP_GSP_ERR_TIMEOUT;
    }
    gsp.visible_updates++;
    gsp.visible[bind] = visible;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_set_color(esp_gsp_handle_t ui, uint16_t bind, uint32_t color)
{
    CHECK(ui == UI && bind < BIND_LIMIT);
    if (gsp.refuse > 0) {
        gsp.refuse--;
        return ESP_GSP_ERR_TIMEOUT;
    }
    gsp.color_updates++;
    gsp.colors[bind] = color;
    return ESP_GSP_OK;
}

/* The panel never switches scenes itself: it asks the owner through scene_goto(). This
 * fake exists so a direct call would be visible instead of silently doing nothing. */
esp_gsp_err_t esp_gsp_goto_scene(esp_gsp_handle_t ui, uint16_t scene_id,
                                 esp_gsp_transition_t transition)
{
    CHECK(ui == UI);
    gsp.goto_calls++;
    gsp.last_goto_scene = scene_id;
    gsp.last_transition = transition;
    return ESP_GSP_OK;
}

static bool is_blank(const void *data, size_t size)
{
    uint8_t *blank = malloc(app_panel_qr_bound(0));
    CHECK(blank != NULL);
    const bool same = size == app_panel_qr_encode(NULL, 0, blank) && memcmp(data, blank, size) == 0;
    free(blank);
    return same;
}

esp_gsp_err_t esp_gsp_set_image_ex(esp_gsp_handle_t ui, uint16_t bind, const void *data, size_t size,
                                   const esp_gsp_image_options_t *options)
{
    CHECK(ui == UI && bind == GSP_SYSTEM_BIND_QR);
    CHECK(!gsp.decoding);
    CHECK(options->ownership == ESP_GSP_IMAGE_TAKE && options->on_complete);
    if (gsp.image_error != ESP_GSP_OK) {
        return gsp.image_error;
    }
    gsp.decoding = true;
    gsp.decoding_code = !is_blank(data, size);
    if (gsp.decoding_code) {
        gsp.codes++;
    } else {
        gsp.blanks++;
    }
    gsp.image = *options;
    if (options->on_release) {
        options->on_release(options->release_ctx);
    } else {
        free((void *)data);
    }
    return ESP_GSP_OK;
}

static void finish_image(gsp_err_t result)
{
    CHECK(gsp.decoding);
    gsp.decoding = false;
    if (result == GSP_OK) {
        gsp.shows_code = gsp.decoding_code;
    }
    gsp.image.on_complete(UI, GSP_SYSTEM_BIND_QR, result, gsp.image.complete_ctx);
}

void *esp_gsp_timer_create(esp_gsp_handle_t ui, uint32_t period_ms, esp_gsp_timer_cb_t tick, void *ctx)
{
    CHECK(ui == UI && period_ms == TICK_MS && !gsp.tick);
    gsp.tick = tick;
    gsp.tick_ctx = ctx;
    return &gsp.tick;
}

esp_gsp_err_t esp_gsp_timer_delete(esp_gsp_handle_t ui, void *timer)
{
    CHECK(ui == UI && timer == &gsp.tick && gsp.tick); /* A handle must not be deleted twice. */
    gsp.tick = NULL;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_on_event(esp_gsp_handle_t ui, esp_gsp_event_cb_t event, void *ctx)
{
    CHECK(ui == UI);
    gsp.event = event;
    gsp.event_ctx = ctx;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_flush(esp_gsp_handle_t ui, uint32_t timeout_ms)
{
    CHECK(ui == UI && timeout_ms > 0);
    CHECK(!gsp.tick && !gsp.event); /* Only a flush after detaching is a barrier. */
    gsp.flushes++;
    return gsp.flush_fails ? ESP_GSP_ERR_TIMEOUT : ESP_GSP_OK;
}

/* A swipe settles: GSP tells the panel which scene it is now in. */
static void change_scene(int scene)
{
    const esp_gsp_event_t event = {
        .type = ESP_GSP_EVENT_SCENE_CHANGED, .scene_id = (uint16_t)scene
    };
    gsp.event(UI, &event, gsp.event_ctx);
}

/* ---- The pretend device ---- */

static struct {
    app_panel_status_t status;
    uint8_t sent;
    esp_err_t send_result, apply_result, qr_result;
    app_uart_settings_t asked;
    bool apply_later; /* Accepted settings do not reach the status by themselves. */
    int retries, own_requests, qr_calls;
    int breaks;
    esp_err_t break_result, goto_result, stop_result;
    int goto_calls;
    int last_goto;
    int scene_changes;
    int last_scene;
    int stop_calls;
    int last_stop;
    /* The I2C tool's fake: the ports record what they were asked, and a read
     * transfer answers from the scripted i2c_read_bytes. */
    esp_err_t i2c_start_result, i2c_stop_result, i2c_scan_result, i2c_rate_result,
              i2c_transfer_result;
    int i2c_starts, i2c_stops, i2c_scan_requests, i2c_transfers;
    uint32_t i2c_rate;
    uint8_t i2c_op, i2c_addr, i2c_reg;
    uint16_t i2c_reg_width;
    uint8_t i2c_in[I2C_BUF];
    size_t i2c_in_len;
    uint8_t i2c_read_bytes[I2C_BUF];
    size_t i2c_read_len;
    /* The SPI tool's fake: the ports record what they were asked, a read answers
     * from the scripted spi_read_bytes, and the ID tap answers from spi_jedec_id. */
    esp_err_t spi_start_result, spi_stop_result, spi_jedec_result, spi_clock_result,
              spi_read_result, spi_program_result, spi_erase_sector_result, spi_erase_chip_result;
    int spi_starts, spi_stops, spi_jedecs, spi_clocks, spi_reads, spi_programs,
        spi_erase_sectors, spi_erase_chips;
    uint32_t spi_clock, spi_read_addr, spi_erase_addr, spi_program_addr, spi_program_len;
    size_t spi_read_cap;
    uint8_t spi_jedec_id[3];
    uint8_t spi_in[SPI_BUF];
    size_t spi_in_len;
    uint8_t spi_read_bytes[SPI_BUF];
    size_t spi_read_len;
    bool spi_erase_chip_confirmed;
    /* The ADC tool's fake: the ports record what they were asked and apply the
     * settings to the status at once, as the driver does on the device; the
     * live values and the capture counters are scripted through the status. */
    esp_err_t adc_start_result, adc_stop_result, adc_rate_result, adc_averaging_result,
              adc_channel_result, adc_hold_result, adc_arm_result, adc_capture_stop_result;
    int adc_starts, adc_stops, adc_rates, adc_averagings, adc_channels, adc_holds,
        adc_arms, adc_capture_stops;
    uint32_t adc_last_rate;
    uint8_t adc_last_averaging, adc_last_channel, adc_last_hold_ch;
    bool adc_last_channel_on, adc_last_hold_on;
    /* The signal tool's fake: the ports record what they were asked and apply the
     * result to the status at once, as the service does on the device; the mode,
     * the PWM pair and the pattern live in the status. */
    esp_err_t signal_start_result, signal_stop_result, signal_set_mode_result,
              signal_pwm_set_result;
    int signal_starts, signal_stops, signal_modes, signal_pwm_sets;
    app_sig_mode_t signal_last_mode;
    uint32_t signal_last_freq, signal_last_duty;
} device;

static uint8_t ring[1 << 20];
static app_record_handle_t record;
static app_panel_handle_t panel;

static void port_status(void *ctx, app_panel_status_t *out)
{
    CHECK(ctx == &device);
    *out = device.status; /* The panel clears its own copy; the tools come along. */
}

static esp_err_t port_send(void *ctx, const uint8_t *data, size_t len)
{
    CHECK(ctx == &device && len == 1);
    device.sent = data[0];
    return device.send_result;
}

static esp_err_t port_apply(void *ctx, const app_uart_settings_t *settings)
{
    CHECK(ctx == &device);
    device.asked = *settings;
    if (device.apply_result == ESP_OK && !device.apply_later) {
        device.status.uart = *settings;
    }
    return device.apply_result;
}

static esp_err_t port_send_break(void *ctx)
{
    CHECK(ctx == &device);
    device.breaks++;
    return device.break_result;
}

static void port_retry_wifi(void *ctx)
{
    CHECK(ctx == &device);
    device.retries++;
}

static void port_use_own_network(void *ctx)
{
    CHECK(ctx == &device);
    device.own_requests++;
}

static esp_err_t port_qr(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size)
{
    CHECK(ctx == &device && text[0] != '\0' && cap >= QR_SIZE * QR_SIZE);
    device.qr_calls++;
    memset(modules, QR_BLACK, QR_SIZE * QR_SIZE);
    *size = QR_SIZE;
    return device.qr_result;
}

static esp_err_t port_scene_goto(void *ctx, int scene)
{
    CHECK(ctx == &device && scene >= 0 && scene < APP_PANEL_SCENE_COUNT);
    device.goto_calls++;
    device.last_goto = scene;
    if (device.goto_result == ESP_OK) {
        change_scene(scene); /* The owner picks the transition and commits the change. */
        return ESP_OK;
    }
    return device.goto_result;
}

static void port_scene_changed(void *ctx, int scene)
{
    CHECK(ctx == &device);
    device.scene_changes++;
    device.last_scene = scene;
}

static esp_err_t port_stop_tool(void *ctx, int tool)
{
    CHECK(ctx == &device);
    device.stop_calls++;
    device.last_stop = tool;
    return device.stop_result;
}

static esp_err_t port_i2c_start(void *ctx)
{
    CHECK(ctx == &device);
    device.i2c_starts++;
    return device.i2c_start_result;
}

static esp_err_t port_i2c_stop(void *ctx)
{
    CHECK(ctx == &device);
    device.i2c_stops++;
    return device.i2c_stop_result;
}

static esp_err_t port_i2c_scan_request(void *ctx)
{
    CHECK(ctx == &device);
    device.i2c_scan_requests++;
    return device.i2c_scan_result;
}

static esp_err_t port_i2c_set_rate(void *ctx, uint32_t hz)
{
    CHECK(ctx == &device);
    if (device.i2c_rate_result == ESP_OK) {
        device.i2c_rate = hz;
        device.status.i2c.rate_hz = hz; /* The rate is in force at once, as on the device. */
    }
    return device.i2c_rate_result;
}

static esp_err_t port_i2c_transfer(void *ctx, app_i2c_transfer_t *request)
{
    CHECK(ctx == &device && request != NULL);
    device.i2c_transfers++;
    device.i2c_op = request->op;
    device.i2c_addr = request->addr;
    device.i2c_reg = request->reg;
    device.i2c_reg_width = request->reg_width;
    device.i2c_in_len = 0;
    if (request->data != NULL && request->len > 0) {
        const size_t len = request->len < I2C_BUF ? request->len : I2C_BUF;
        memcpy(device.i2c_in, request->data, len);
        device.i2c_in_len = len;
    }
    if (device.i2c_transfer_result == ESP_OK && request->out != NULL && request->out_cap > 0) {
        const size_t len = request->len < device.i2c_read_len ? request->len : device.i2c_read_len;
        const size_t cap = len < request->out_cap ? len : request->out_cap;
        memcpy(request->out, device.i2c_read_bytes, cap);
        request->out_len = cap;
    }
    return device.i2c_transfer_result;
}

static esp_err_t port_spi_start(void *ctx)
{
    CHECK(ctx == &device);
    device.spi_starts++;
    return device.spi_start_result;
}

static esp_err_t port_spi_stop(void *ctx)
{
    CHECK(ctx == &device);
    device.spi_stops++;
    return device.spi_stop_result;
}

static esp_err_t port_spi_jedec(void *ctx, uint8_t id[3])
{
    CHECK(ctx == &device);
    device.spi_jedecs++;
    if (device.spi_jedec_result != ESP_OK) {
        return device.spi_jedec_result;
    }
    id[0] = device.spi_jedec_id[0];
    id[1] = device.spi_jedec_id[1];
    id[2] = device.spi_jedec_id[2];
    device.status.spi.have_jedec = true; /* The ID is in force at once, as on the device. */
    device.status.spi.jedec[0] = id[0];
    device.status.spi.jedec[1] = id[1];
    device.status.spi.jedec[2] = id[2];
    return ESP_OK;
}

static esp_err_t port_spi_set_clock(void *ctx, uint32_t hz)
{
    CHECK(ctx == &device);
    device.spi_clocks++;
    if (device.spi_clock_result == ESP_OK) {
        device.spi_clock = hz;
        device.status.spi.clock_hz = hz; /* The clock is in force at once, as on the device. */
        device.status.spi.wiring_warning = hz > APP_SPI_CLOCK_WARN_HZ;
    }
    return device.spi_clock_result;
}

static esp_err_t port_spi_read(void *ctx, uint32_t addr, uint8_t *out, size_t cap, size_t *len)
{
    CHECK(ctx == &device && out != NULL && len != NULL);
    device.spi_reads++;
    device.spi_read_addr = addr;
    device.spi_read_cap = cap;
    if (device.spi_read_result != ESP_OK) {
        return device.spi_read_result;
    }
    const size_t n = cap < device.spi_read_len ? cap : device.spi_read_len;
    memcpy(out, device.spi_read_bytes, n);
    *len = n;
    return ESP_OK;
}

static esp_err_t port_spi_program(void *ctx, uint32_t addr, const uint8_t *data, size_t len)
{
    CHECK(ctx == &device && data != NULL);
    device.spi_programs++;
    device.spi_program_addr = addr;
    device.spi_program_len = len;
    device.spi_in_len = len < SPI_BUF ? len : SPI_BUF;
    memcpy(device.spi_in, data, device.spi_in_len);
    return device.spi_program_result;
}

static esp_err_t port_spi_erase_sector(void *ctx, uint32_t addr)
{
    CHECK(ctx == &device);
    device.spi_erase_sectors++;
    device.spi_erase_addr = addr;
    return device.spi_erase_sector_result;
}

static esp_err_t port_spi_erase_chip(void *ctx, bool confirmed)
{
    CHECK(ctx == &device);
    device.spi_erase_chips++;
    device.spi_erase_chip_confirmed = confirmed;
    return device.spi_erase_chip_result;
}

static esp_err_t port_adc_start(void *ctx)
{
    CHECK(ctx == &device);
    device.adc_starts++;
    if (device.adc_start_result == ESP_OK) {
        device.status.adc.running = true; /* The voltmeter is up at once, as on the device. */
    }
    return device.adc_start_result;
}

static esp_err_t port_adc_stop(void *ctx)
{
    CHECK(ctx == &device);
    device.adc_stops++;
    if (device.adc_stop_result == ESP_OK) {
        device.status.adc.running = false;
    }
    return device.adc_stop_result;
}

static esp_err_t port_adc_set_rate(void *ctx, uint32_t hz)
{
    CHECK(ctx == &device);
    device.adc_rates++;
    device.adc_last_rate = hz;
    if (device.adc_rate_result == ESP_OK) {
        device.status.adc.rate_hz = hz; /* The rate is in force at once, as on the device. */
    }
    return device.adc_rate_result;
}

static esp_err_t port_adc_set_averaging(void *ctx, uint8_t n)
{
    CHECK(ctx == &device);
    device.adc_averagings++;
    device.adc_last_averaging = n;
    if (device.adc_averaging_result == ESP_OK) {
        device.status.adc.averaging = n; /* The mode is in force at once. */
    }
    return device.adc_averaging_result;
}

static esp_err_t port_adc_set_channel_enabled(void *ctx, uint8_t ch, bool on)
{
    CHECK(ctx == &device && ch < APP_ADC_CHANNEL_COUNT);
    device.adc_channels++;
    device.adc_last_channel = ch;
    device.adc_last_channel_on = on;
    if (device.adc_channel_result == ESP_OK) {
        device.status.adc.ch[ch].enabled = on; /* The intent is in force at once. */
    }
    return device.adc_channel_result;
}

static esp_err_t port_adc_set_hold(void *ctx, uint8_t ch, bool on)
{
    CHECK(ctx == &device && ch < APP_ADC_CHANNEL_COUNT);
    device.adc_holds++;
    device.adc_last_hold_ch = ch;
    device.adc_last_hold_on = on;
    if (device.adc_hold_result == ESP_OK) {
        device.status.adc.ch[ch].hold = on; /* The freeze is in force at once. */
    }
    return device.adc_hold_result;
}

static esp_err_t port_adc_capture_arm(void *ctx)
{
    CHECK(ctx == &device);
    device.adc_arms++;
    if (device.adc_arm_result == ESP_OK) {
        device.status.adc.capture_state = APP_ADC_CAPTURE_ARMED; /* Armed at once. */
    }
    return device.adc_arm_result;
}

static esp_err_t port_adc_capture_stop(void *ctx)
{
    CHECK(ctx == &device);
    device.adc_capture_stops++;
    if (device.adc_capture_stop_result == ESP_OK) {
        device.status.adc.capture_state = APP_ADC_CAPTURE_DONE;
    }
    return device.adc_capture_stop_result;
}

static esp_err_t port_signal_start(void *ctx)
{
    CHECK(ctx == &device);
    device.signal_starts++;
    if (device.signal_start_result == ESP_OK) {
        device.status.sig.running = true; /* The output is up at once, as on the device. */
    }
    return device.signal_start_result;
}

static esp_err_t port_signal_stop(void *ctx)
{
    CHECK(ctx == &device);
    device.signal_stops++;
    if (device.signal_stop_result == ESP_OK) {
        device.status.sig.running = false;
        /* The readout dies with the stop; the settings survive (the service's rule). */
        device.status.sig.freq.hz = 0;
        device.status.sig.freq.duty_millipct = 0;
        device.status.sig.freq.stable = false;
    }
    return device.signal_stop_result;
}

static esp_err_t port_signal_set_mode(void *ctx, app_sig_mode_t mode)
{
    CHECK(ctx == &device);
    device.signal_modes++;
    device.signal_last_mode = mode;
    if (device.signal_set_mode_result == ESP_OK) {
        device.status.sig.mode = mode; /* The mode is selected at once. */
    }
    return device.signal_set_mode_result;
}

static esp_err_t port_signal_pwm_set(void *ctx, uint32_t freq_hz, uint32_t duty_millipct)
{
    CHECK(ctx == &device);
    device.signal_pwm_sets++;
    device.signal_last_freq = freq_hz;
    device.signal_last_duty = duty_millipct;
    if (device.signal_pwm_set_result == ESP_OK) {
        device.status.sig.freq_hz = freq_hz; /* The settings are in force at once. */
        device.status.sig.duty_millipct = duty_millipct;
    }
    return device.signal_pwm_set_result;
}

/* One tool's grant, as the arbiter's snapshot reports it. */
static void give_tool(app_pins_grant_t *grant, app_pin_tool_t tool, bool running, bool degraded,
                      const uint8_t *pins, uint8_t npins)
{
    memset(grant, 0, sizeof(*grant));
    grant->tool = tool;
    grant->running = running;
    grant->degraded = degraded;
    for (uint8_t i = 0; i < npins; i++) {
        grant->pins[i] = pins[i];
    }
    grant->npins = npins;
}

static app_panel_ports_t make_ports(void)
{
    const app_panel_ports_t ports = {
        .ctx = &device, .record = record, .status = port_status, .send = port_send,
        .apply = port_apply, .send_break = port_send_break, .retry_wifi = port_retry_wifi,
        .use_own_network = port_use_own_network, .qr = port_qr, .scene_goto = port_scene_goto,
        .scene_changed = port_scene_changed, .stop_tool = port_stop_tool,
        .i2c_start = port_i2c_start, .i2c_stop = port_i2c_stop,
        .i2c_scan_request = port_i2c_scan_request, .i2c_set_rate = port_i2c_set_rate,
        .i2c_transfer = port_i2c_transfer,
        .spi_start = port_spi_start, .spi_stop = port_spi_stop,
        .spi_jedec = port_spi_jedec, .spi_set_clock = port_spi_set_clock,
        .spi_read = port_spi_read, .spi_program = port_spi_program,
        .spi_erase_sector = port_spi_erase_sector, .spi_erase_chip = port_spi_erase_chip,
        .adc_start = port_adc_start, .adc_stop = port_adc_stop,
        .adc_set_rate = port_adc_set_rate, .adc_set_averaging = port_adc_set_averaging,
        .adc_set_channel_enabled = port_adc_set_channel_enabled,
        .adc_set_hold = port_adc_set_hold,
        .adc_capture_arm = port_adc_capture_arm, .adc_capture_stop = port_adc_capture_stop,
        .signal_start = port_signal_start, .signal_stop = port_signal_stop,
        .signal_set_mode = port_signal_set_mode, .signal_pwm_set = port_signal_pwm_set,
    };
    return ports;
}

static void start(size_t record_size)
{
    memset(&gsp, 0, sizeof(gsp));
    memset(&device, 0, sizeof(device));
    device.status.uart = (app_uart_settings_t)APP_UART_SETTINGS_DEFAULT;
    device.status.i2c.rate_hz = APP_I2C_RATE_DEFAULT_HZ; /* The driver's rate at start. */
    device.status.spi.clock_hz = APP_SPI_CLOCK_DEFAULT_HZ; /* The driver's clock at start. */
    device.status.adc.rate_hz = APP_ADC_RATE_DEFAULT_HZ; /* The driver's rate at start. */
    device.status.adc.averaging = 1; /* The driver's averaging at start. */
    device.status.adc.ch[0].enabled = true; /* GPIO46/47 are the required pins; 48/53 opt-in. */
    device.status.adc.ch[1].enabled = true;
    device.status.sig.mode = APP_SIG_MODE_PWM;         /* The service's mode after setup. */
    device.status.sig.freq_hz = 1000;                  /* The service's default PWM pair. */
    device.status.sig.duty_millipct = 50000;
    device.status.sig.pattern_repeat_hz = 100;         /* The service's default repeat rate. */
    device.status.pin = PIN;
    const app_record_config_t config = { .buffer = ring, .capacity = record_size };
    CHECK(app_record_create(&config, &record) == ESP_OK);
    const app_panel_ports_t ports = make_ports();
    CHECK(app_panel_create(UI, &ports, &panel) == ESP_GSP_OK);
}

static void stop(void)
{
    if (gsp.decoding) {
        finish_image(GSP_ERR_CANCELLED);
    }
    CHECK(app_panel_destroy(&panel) == ESP_GSP_OK);
    CHECK(panel == NULL && !gsp.tick && !gsp.event);
    app_record_destroy(&record);
}

static void ticks(int count)
{
    while (count-- > 0) {
        gsp.tick(UI, gsp.tick_ctx);
    }
}

static void press(uint16_t scene, uint16_t action, uint32_t value)
{
    const esp_gsp_event_t event = {
        .type = ESP_GSP_EVENT_CALL, .action_id = action, .arg = value, .scene_id = scene
    };
    gsp.event(UI, &event, gsp.event_ctx);
}

static void press_uart(uint16_t action, uint32_t value)
{
    press(APP_PANEL_SCENE_UART, action, value);
}

static void press_i2c(uint16_t action, uint32_t value)
{
    press(APP_PANEL_SCENE_I2C, action, value);
}

static void press_spi(uint16_t action, uint32_t value)
{
    press(APP_PANEL_SCENE_SPI, action, value);
}

static void press_adc(uint16_t action, uint32_t value)
{
    press(APP_PANEL_SCENE_ADC, action, value);
}

static void press_signal(uint16_t action, uint32_t value)
{
    press(APP_PANEL_SCENE_PWM, action, value);
}

static void press_system(uint16_t action, uint32_t value)
{
    press(APP_PANEL_SCENE_SYSTEM, action, value);
}

static void receive(const char *text)
{
    app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, 0, text, strlen(text));
}

static void report(const char *text)
{
    app_record_append(record, APP_RECORD_SRC_SYSTEM, APP_RECORD_KIND_EVENT, 0, text, strlen(text));
}

static void receive_lines(const char *line, int count)
{
    while (count-- > 0) {
        receive(line);
    }
}

static void check_text(int line, const char *actual, const char *expected)
{
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "line %d: expected \"%s\", got \"%s\"\n", line, expected, actual);
        CHECK(!"text");
    }
}

static void set_net(app_net_state_t state, const char *ssid, const char *password, const char *ip)
{
    app_net_info_t *net = &device.status.net;
    memset(net, 0, sizeof(*net));
    net->state = state;
    snprintf(net->ssid, sizeof(net->ssid), "%s", ssid);
    snprintf(net->password, sizeof(net->password), "%s", password);
    snprintf(net->ip, sizeof(net->ip), "%s", ip);
}

/* ---- Output ---- */

static void test_rows(void)
{
    start(sizeof(ring));
    receive("one\r\ntwo");
    ticks(1);
    CHECK_TEXT(ROW(0), "one");
    CHECK_TEXT(ROW(1), "two" BLOCK);
    receive("\b\b\b");
    ticks(1);
    CHECK_TEXT(ROW(1), BLOCK "wo");
    receive("\r\n\t");
    ticks(1);
    CHECK_TEXT(ROW(2), "        " BLOCK);
    report("break received");
    ticks(1);
    CHECK_TEXT(ROW(2), "-- break received --");
    stop();
}

static void test_full_row_hides_cursor(void)
{
    start(sizeof(ring));
    receive("12345678901234567890123456789012345678901");
    ticks(1);
    CHECK_TEXT(ROW(0), "12345678901234567890123456789012345678901");
    stop();
}

static void test_only_changes_are_sent(void)
{
    start(sizeof(ring));
    receive("one\r\ntwo");
    ticks(1);
    const int texts = gsp.text_updates;
    const int marks = gsp.visible_updates;
    ticks(3 * STATUS_TICKS);
    CHECK(gsp.text_updates == texts && gsp.visible_updates == marks);
    receive("X");
    ticks(1);
    CHECK(gsp.text_updates == texts + 1 && gsp.visible_updates == marks);
    stop();
}

static void test_refused_updates_are_repeated(void)
{
    start(sizeof(ring));
    receive("hello");
    gsp.refuse = 1000;
    ticks(1);
    CHECK(gsp.text_updates == 0 && gsp.visible_updates == 0);
    gsp.refuse = 7;
    ticks(2);
    CHECK_TEXT(ROW(0), "hello" BLOCK);
    CHECK_TEXT(TEXT(GSP_UART_BIND_SERIAL_TITLE), "115200 8N1");
    CHECK_TEXT(TEXT(GSP_UART_BIND_STRIP_LABEL), "UART");
    stop();
}

static void test_cleared(void)
{
    start(sizeof(ring));
    receive("old");
    ticks(1);
    app_record_clear(record); /* With nothing after it. */
    ticks(1);
    CHECK_TEXT(ROW(0), BLOCK);
    receive("new");
    ticks(1);
    CHECK_TEXT(ROW(0), "new" BLOCK);
    app_record_clear(record);
    report("record cleared");
    ticks(1);
    CHECK_TEXT(ROW(0), "-- record cleared --");
    CHECK_TEXT(ROW(1), BLOCK);
    stop();
}

static void test_pause(void)
{
    start(sizeof(ring));
    receive("a");
    ticks(1);
    CHECK(!VISIBLE(GSP_UART_BIND_PAUSED));
    PRESS_UART(PAUSE);
    CHECK(VISIBLE(GSP_UART_BIND_PAUSED));
    receive("b");
    ticks(3);
    CHECK_TEXT(ROW(0), "a" BLOCK);
    PRESS_UART(PAUSE);
    ticks(1);
    CHECK(!VISIBLE(GSP_UART_BIND_PAUSED));
    CHECK_TEXT(ROW(0), "ab" BLOCK);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");

    PRESS_UART(PAUSE);
    app_record_clear(record);
    ticks(1);
    CHECK_TEXT(ROW(0), "ab" BLOCK);
    PRESS_UART(PAUSE);
    ticks(1);
    CHECK_TEXT(ROW(0), BLOCK);
    stop();
}

/* The text after a gap must show even if the lost part held a sequence's end. */
static void test_gap_notice(void)
{
    static char newlines[APP_RECORD_MAX_PAYLOAD];
    memset(newlines, '\n', sizeof(newlines));
    start(1060); /* Room for the large entry and one small one. */
    receive("a\x1b]0;cut");
    ticks(1);
    app_record_append(record, APP_RECORD_SRC_UART, APP_RECORD_KIND_IN, 0, newlines, sizeof(newlines));
    receive("2mok");
    ticks(1);
    CHECK_TEXT(ROW(1), "-- earlier output was dropped --");
    CHECK_TEXT(ROW(2), "2mok" BLOCK);
    stop();
}

static void test_gap_after_pause(void)
{
    start(4096);
    receive("a");
    ticks(1);
    PRESS_UART(PAUSE);
    receive_lines("0123456789\r\n", 400);
    receive("end");
    PRESS_UART(PAUSE);
    ticks(4);
    CHECK_TEXT(ROW(13), "end" BLOCK);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Earlier output was dropped");
    CHECK_TEXT(TEXT(GSP_UART_BIND_NOTE), "");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");
    CHECK_TEXT(TEXT(GSP_UART_BIND_NOTE), "0 B received, no data lost");
    stop();
}

/* Pauses while over 256 KiB arrive, then resumes: the last lines must be there. */
static void pause_through_flood(void)
{
    char line[32];
    PRESS_UART(PAUSE);
    for (int i = 0; i < 12000; i++) {
        snprintf(line, sizeof(line), "line %07d\r\n", i);
        receive(line);
        if (i % 200 == 0) {
            ticks(1);
        }
    }
    receive("login: ");
    ticks(1);
    PRESS_UART(PAUSE);
    ticks(1);
}

static void test_skip(void)
{
    start(sizeof(ring));
    receive("old");
    ticks(1);
    pause_through_flood();
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Skipped to recent output");
    ticks(12);
    CHECK_TEXT(ROW(12), "line 0011999");
    CHECK_TEXT(ROW(13), "login: " BLOCK);
    stop();
}

/* 921600 baud for 30 s, in the pieces of 64 bytes in which the UART driver delivers it. */
static void test_keeps_up_with_the_fastest_output(void)
{
    char line[65];
    start(sizeof(ring));
    for (int tick = 0, number = 0; tick < 600; tick++) {
        for (int i = 0; i < 921600 / 10 / 64 / (1000 / TICK_MS); i++) {
            snprintf(line, sizeof(line), "line %07d%50s\r\n", number++, "");
            receive(line);
        }
        ticks(1);
        CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");
    }
    receive("last");
    ticks(1);
    CHECK_TEXT(ROW(13), "last" BLOCK);
    stop();
}

/* No tick saw a position inside the burst, so there is nowhere to skip to. */
static void test_burst_without_marks(void)
{
    start(sizeof(ring));
    ticks(1);
    receive_lines("burst\r\n", 12000);
    receive("done");
    ticks(400);
    CHECK_TEXT(ROW(13), "done" BLOCK);
    stop();
}

/* An alert that came up off the terminal waits there; it is news again when the
 * terminal is shown. A press failure about one scene is not news in the other. */
static void test_alert_waits_off_the_terminal(void)
{
    start(sizeof(ring));
    ticks(1);
    pause_through_flood();
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(3 * ALERT_TICKS); /* The loss alert does not age while the terminal is hidden. */
    change_scene(APP_PANEL_SCENE_UART);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Skipped to recent output");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");
    stop();
}

static void test_failed_send_waits_for_loss_alert(void)
{
    start(sizeof(ring));
    ticks(1);
    pause_through_flood();
    device.send_result = ESP_ERR_TIMEOUT;
    PRESS_UART(ENTER);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Skipped to recent output");
    ticks(ALERT_TICKS);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Busy: not sent");
    change_scene(APP_PANEL_SCENE_SYSTEM); /* The press failure is not news elsewhere. */
    change_scene(APP_PANEL_SCENE_UART);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");
    stop();
}

static void test_send(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS_UART(ENTER);
    CHECK(device.sent == 0x0D);
    PRESS_UART(CTRL_C);
    CHECK(device.sent == 0x03);
    PRESS_UART(BRK);
    CHECK(device.breaks == 1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");
    device.send_result = ESP_ERR_TIMEOUT;
    PRESS_UART(ENTER);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Busy: not sent");
    /* It is about that press only, so it does not wait like a loss. */
    change_scene(APP_PANEL_SCENE_SYSTEM);
    change_scene(APP_PANEL_SCENE_UART);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "");
    stop();
}

/* ---- Status ---- */

static void check_note(uint64_t rx_bytes, uint32_t overruns, const char *expected)
{
    device.status.rx_bytes = rx_bytes;
    device.status.overruns = overruns;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_UART_BIND_NOTE), expected);
}

static void test_note(void)
{
    start(sizeof(ring));
    ticks(1);
    check_note(999, 1, "999 B received, data lost 1 time");
    check_note(1000, 2, "1.0 KB received, data lost 2 times");
    check_note(48249, 0, "48.2 KB received, no data lost");
    check_note(999999, 0, "999.9 KB received, no data lost");
    check_note(1000000, 0, "1.0 MB received, no data lost");
    check_note(UINT64_MAX, UINT32_MAX, "18446744.0 TB received, data lost 4294967295 times");
    stop();
}

static void test_settings_shown_are_those_in_force(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS_UART(GEAR);
    CHECK(VISIBLE(GSP_UART_BIND_SETTINGS_SHEET));
    CHECK(VISIBLE(GSP_UART_BIND_ON_BAUD_115200) && VISIBLE(GSP_UART_BIND_ON_PARITY_NONE));
    device.apply_later = true;
    CHOOSE_UART(BAUD, 9600);
    CHECK(device.asked.baud == 9600);
    CHECK(VISIBLE(GSP_UART_BIND_ON_BAUD_115200) && !VISIBLE(GSP_UART_BIND_ON_BAUD_9600));
    CHECK_TEXT(TEXT(GSP_UART_BIND_SERIAL_TITLE), "115200 8N1");

    /* A second press builds on the first, although that is not in force yet. */
    CHOOSE_UART(PARITY, 'E');
    CHECK(device.asked.baud == 9600 && device.asked.parity == 'E');
    device.status.uart = device.asked;
    ticks(STATUS_TICKS);
    CHECK(VISIBLE(GSP_UART_BIND_ON_BAUD_9600) && VISIBLE(GSP_UART_BIND_ON_PARITY_EVEN) &&
          !VISIBLE(GSP_UART_BIND_ON_BAUD_115200));
    CHECK_TEXT(TEXT(GSP_UART_BIND_SERIAL_TITLE), "9600 8E1");

    /* Once in force, the request no longer hides changes made on the web page. */
    device.status.uart.baud = 250000;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(GSP_UART_BIND_ON_BAUD_9600));
    CHOOSE_UART(STOP_BITS, 2);
    CHECK(device.asked.baud == 250000 && device.asked.stop_bits == 2);
    stop();
}

/* The web page changes settings too, and the screen polls them only now and then. */
static void test_settings_from_the_page_are_kept(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS_UART(GEAR);

    /* The page first, not polled yet. */
    device.status.uart.parity = 'E';
    CHOOSE_UART(BAUD, 9600);
    CHECK(device.asked.baud == 9600 && device.asked.parity == 'E');

    /* The screen first, still being applied; then the page. */
    device.apply_later = true;
    CHOOSE_UART(BAUD, 19200);
    device.status.uart.parity = 'O';
    CHOOSE_UART(STOP_BITS, 2);
    CHECK(device.asked.baud == 19200 && device.asked.parity == 'O' && device.asked.stop_bits == 2);

    /* One change is seen in force; the page then changes it, while another is pending. */
    device.status.uart.baud = 19200;
    ticks(STATUS_TICKS);
    device.status.uart.baud = 57600;
    CHOOSE_UART(DATA_BITS, 7);
    CHECK(device.asked.baud == 57600 && device.asked.stop_bits == 2 && device.asked.data_bits == 7);
    CHECK(device.asked.parity == 'O');
    stop();
}

static void test_failed_settings_are_forgotten(void)
{
    start(sizeof(ring));
    ticks(1);
    PRESS_UART(GEAR);
    device.apply_later = true;
    CHOOSE_UART(STOP_BITS, 2);
    ticks(REQUEST_TICKS + 1); /* Accepted, but never in force. */
    CHOOSE_UART(DATA_BITS, 7);
    CHECK(device.asked.stop_bits == 1 && device.asked.data_bits == 7);

    device.apply_result = ESP_ERR_TIMEOUT;
    CHOOSE_UART(BAUD, 19200);
    CHECK_TEXT(TEXT(GSP_UART_BIND_SERIAL_ALERT), "Busy: not changed");
    device.apply_result = ESP_OK;
    CHOOSE_UART(PARITY, 'O');
    CHECK(device.asked.baud == 115200 && device.asked.parity == 'O');
    stop();
}

/* ---- Scenes ---- */

static void test_scene_change_reports_the_new_index(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(device.scene_changes == 1 && device.last_scene == APP_PANEL_SCENE_SYSTEM);
    change_scene(APP_PANEL_SCENE_UART);
    CHECK(device.scene_changes == 2 && device.last_scene == APP_PANEL_SCENE_UART);
    /* The panel follows the scene: the strip renames itself and the rate clears. */
    ticks(1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_STRIP_LABEL), "UART");
    CHECK_TEXT(TEXT(GSP_UART_BIND_RATE), "115200");
    stop();
}

static void test_swiping_keeps_the_run_state(void)
{
    start(sizeof(ring));
    receive("a");
    ticks(1);
    PRESS_UART(PAUSE);
    change_scene(APP_PANEL_SCENE_SYSTEM);
    receive("b");
    ticks(2); /* The record grows, but the pause holds. */
    change_scene(APP_PANEL_SCENE_UART);
    ticks(1);
    CHECK(VISIBLE(GSP_UART_BIND_PAUSED));
    CHECK_TEXT(ROW(0), "a" BLOCK);
    stop();
}

/* Bind ids are scene-local: the terminal's ALERT and the system scene's
 * NET_ADDRESS_LONG are both bind 0. Leaving a scene must not leave its text
 * where the other scene's bind would show it. */
static void test_leaving_a_scene_clears_its_leftover_text(void)
{
    start(sizeof(ring));
    ticks(1);
    pause_through_flood(); /* The loss alert fills the terminal's ALERT slot (bind 0). */
    set_net(APP_NET_JOINED, "Workshop", "", "192.168.178.123");
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1); /* The system scene writes its own text into the same bind. */
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_ADDRESS_LONG), "192.168.178.123");
    change_scene(APP_PANEL_SCENE_UART);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_ALERT), "Skipped to recent output");
    stop();
}

/* ---- Chrome ---- */

static void test_strip_names_the_scene_and_the_rate(void)
{
    start(sizeof(ring));
    ticks(1);
    CHECK_TEXT(TEXT(GSP_UART_BIND_STRIP_LABEL), "UART");
    CHECK_TEXT(TEXT(GSP_UART_BIND_RATE), "115200");
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_STRIP_LABEL), "System");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_RATE), "");
    stop();
}

static void test_gear_opens_and_closes_the_sheet(void)
{
    start(sizeof(ring));
    ticks(1);
    CHECK(!VISIBLE(GSP_UART_BIND_SETTINGS_SHEET));
    PRESS_UART(GEAR);
    CHECK(VISIBLE(GSP_UART_BIND_SETTINGS_SHEET));
    PRESS_UART(SETTINGS_CLOSE);
    CHECK(!VISIBLE(GSP_UART_BIND_SETTINGS_SHEET));
    stop();
}

/* ---- I2C scene ---- */

static void test_i2c_strip_names_the_scene_and_the_rate(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_STRIP_LABEL), "I2C");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_RATE), "100 kHz");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_HIT_0), ""); /* Nothing scanned yet. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_NOTE), "");
    CHECK(!VISIBLE(GSP_I2C_BIND_RUNMK));
    stop();
}

static void test_i2c_scan_lists_the_hits(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    PRESS_I2C(SCAN); /* The bus is down: the tap says why, nothing is queued. */
    CHECK(device.i2c_scan_requests == 0);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_ALERT), "Start the bus first");
    ticks(ALERT_TICKS + 1); /* The alert is no news once it has aged out. */
    device.status.i2c.running = true;
    ticks(STATUS_TICKS); /* The panel sees the bus up at its next status. */
    PRESS_I2C(SCAN);
    CHECK(device.i2c_scan_requests == 1);
    CHECK(!VISIBLE(GSP_I2C_BIND_ALERT));
    CHECK(VISIBLE(GSP_I2C_BIND_SCAN_LAMP));
    CHECK_TEXT(TEXT(GSP_I2C_BIND_NOTE), "Scanning 0x03-0x77...");
    /* The queued scan lands through the next status, as on the device, where the
     * hits never arrive in the same tick as the tap. */
    device.status.i2c.scanning = false;
    device.status.i2c.nhits = 2;
    device.status.i2c.hits[0].addr = 0x50;
    device.status.i2c.hits[1].addr = 0x68;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(GSP_I2C_BIND_SCAN_LAMP));
    CHECK_TEXT(TEXT(GSP_I2C_BIND_NOTE), "2 devices found");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_HIT_0), "0x50 EEPROM?"); /* In the EEPROM range. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_HIT_1), "0x68");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_HIT_2), "");
    stop();
}

static void test_i2c_scan_beyond_the_rows_says_so(void)
{
    start(sizeof(ring));
    device.status.i2c.running = true;
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    PRESS_I2C(SCAN);
    device.status.i2c.scanning = false;
    device.status.i2c.nhits = 10;
    for (size_t i = 0; i < 10; i++) {
        device.status.i2c.hits[i].addr = (uint8_t)(0x10 + i);
    }
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_NOTE), "10 devices, 8 shown");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_HIT_7), "0x17"); /* The last row shown. */
    stop();
}

static void test_i2c_hit_tap_opens_the_comm_sheet(void)
{
    start(sizeof(ring));
    device.status.i2c.running = true;
    device.status.i2c.nhits = 1;
    device.status.i2c.hits[0].addr = 0x50;
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    CHECK(!VISIBLE(GSP_I2C_BIND_COMM_SHEET));
    PRESS_I2C(COMM); /* No target yet: the tap says why. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_ALERT), "Tap a device first");
    CHOOSE_I2C(HIT, 0);
    CHECK(VISIBLE(GSP_I2C_BIND_COMM_SHEET));
    CHECK_TEXT(TEXT(GSP_I2C_BIND_COMM_TITLE), "0x50");
    stop();
}

static void test_i2c_comm_writes_and_reads_a_register(void)
{
    start(sizeof(ring));
    device.status.i2c.running = true;
    device.status.i2c.nhits = 1;
    device.status.i2c.hits[0].addr = 0x50;
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    CHOOSE_I2C(HIT, 0); /* The target opens; the data field has the focus. */
    CHOOSE_I2C(FOCUS, 0); /* The register field. */
    CHOOSE_I2C(KEY, 5);
    CHOOSE_I2C(KEY, 10); /* Register 5A. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_REG), "5A");
    CHOOSE_I2C(FOCUS, 1); /* Back to the data field. */
    CHOOSE_I2C(KEY, 10);
    CHOOSE_I2C(KEY, 11); /* The byte AB. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_DATA), "AB");
    PRESS_I2C(WRITE_REG);
    CHECK(device.i2c_transfers == 1);
    CHECK(device.i2c_op == APP_I2C_OP_WRITE_REG);
    CHECK(device.i2c_addr == 0x50);
    CHECK(device.i2c_reg == 0x5A);
    CHECK(device.i2c_reg_width == 8);
    CHECK(device.i2c_in_len == 1 && device.i2c_in[0] == 0xAB);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_OUT), "wrote 1");
    /* The read answers from the scripted bytes, two of them at length 2. */
    device.i2c_read_len = 2;
    device.i2c_read_bytes[0] = 0xDE;
    device.i2c_read_bytes[1] = 0xAD;
    PRESS_I2C(LEN_UP); /* Length 1 -> 2. */
    PRESS_I2C(READ_REG);
    CHECK(device.i2c_op == APP_I2C_OP_READ_REG);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_OUT), "DE AD");
    PRESS_I2C(WIDTH); /* The register width toggles to 16. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_WIDTH), "16");
    stop();
}

static void test_i2c_keypad_edits_the_focused_field(void)
{
    start(sizeof(ring));
    device.status.i2c.running = true;
    device.status.i2c.nhits = 1;
    device.status.i2c.hits[0].addr = 0x50;
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    CHOOSE_I2C(HIT, 0);
    CHOOSE_I2C(KEY, 1);
    CHOOSE_I2C(KEY, 2); /* The data field: 12. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_DATA), "12");
    CHOOSE_I2C(FOCUS, 0);
    CHOOSE_I2C(KEY, 3); /* The register field: 3; the data stays. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_REG), "3");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_DATA), "12");
    PRESS_I2C(DEL); /* The focused field loses its last digit. */
    CHECK_TEXT(TEXT(GSP_I2C_BIND_REG), "");
    CHOOSE_I2C(KEY, 3);
    PRESS_I2C(CLR);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_REG), "");
    /* The length stepper stays inside 1..I2C_LEN_MAX. */
    for (int i = 0; i < 20; i++) {
        PRESS_I2C(LEN_UP);
    }
    CHECK_TEXT(TEXT(GSP_I2C_BIND_LEN), "16");
    for (int i = 0; i < 20; i++) {
        PRESS_I2C(LEN_DN);
    }
    CHECK_TEXT(TEXT(GSP_I2C_BIND_LEN), "1");
    stop();
}

static void test_i2c_nak_shows_an_alert(void)
{
    start(sizeof(ring));
    device.status.i2c.running = true;
    device.status.i2c.nhits = 1;
    device.status.i2c.hits[0].addr = 0x68;
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    CHOOSE_I2C(HIT, 0);
    device.i2c_transfer_result = ESP_ERR_INVALID_RESPONSE;
    PRESS_I2C(READ);
    CHECK(device.i2c_transfers == 1);
    CHECK_TEXT(TEXT(GSP_I2C_BIND_ALERT), "No ack at 0x68");
    CHECK_TEXT(TEXT(GSP_I2C_BIND_OUT), ""); /* A failed read shows no result. */
    stop();
}

static void test_i2c_rate_choice_shows_in_force(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    CHECK(VISIBLE(GSP_I2C_BIND_ON_RATE_100K));
    CHECK(!VISIBLE(GSP_I2C_BIND_ON_RATE_400K));
    CHOOSE_I2C(RATE, APP_I2C_RATE_MAX_HZ);
    CHECK(device.i2c_rate == APP_I2C_RATE_MAX_HZ);
    CHECK(!VISIBLE(GSP_I2C_BIND_ON_RATE_100K));
    CHECK(VISIBLE(GSP_I2C_BIND_ON_RATE_400K));
    CHECK_TEXT(TEXT(GSP_I2C_BIND_RATE), "400 kHz");
    stop();
}

static void test_i2c_start_stop_follows_the_bus_state(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_I2C);
    ticks(1);
    PRESS_I2C(STARTSTOP);
    CHECK(device.i2c_starts == 1);
    device.status.i2c.running = true; /* The bus is up at the next status. */
    ticks(STATUS_TICKS);
    CHECK(VISIBLE(GSP_I2C_BIND_RUNMK));
    PRESS_I2C(STARTSTOP);
    CHECK(device.i2c_stops == 1);
    device.status.i2c.running = false;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(GSP_I2C_BIND_RUNMK));
    stop();
}

/* ---- SPI scene ---- */

static void test_spi_strip_names_the_scene_and_the_clock(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_STRIP_LABEL), "SPI");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RATE), "10 MHz");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ID), ""); /* No ID read yet. */
    CHECK_TEXT(TEXT(GSP_SPI_BIND_STATE), "Bus down");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "");
    CHECK(!VISIBLE(GSP_SPI_BIND_RUNMK));
    CHECK(!VISIBLE(GSP_SPI_BIND_OP_SHEET));
    CHECK(!VISIBLE(GSP_SPI_BIND_SETTINGS_SHEET));
    stop();
}

static void test_spi_start_stop_follows_the_bus_state(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    device.spi_start_result = ESP_ERR_INVALID_STATE;
    PRESS_SPI(STARTSTOP);
    CHECK(device.spi_starts == 1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Start failed");
    device.spi_start_result = ESP_OK;
    ticks(ALERT_TICKS + 1); /* The failure is no news once it has aged out. */
    PRESS_SPI(STARTSTOP);
    CHECK(device.spi_starts == 2);
    device.status.spi.running = true; /* The bus is up at the next status. */
    ticks(STATUS_TICKS);
    CHECK(VISIBLE(GSP_SPI_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_SPI_BIND_STATE), "Bus up at 10 MHz");
    PRESS_SPI(STARTSTOP);
    CHECK(device.spi_stops == 1);
    device.status.spi.running = false;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(GSP_SPI_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_SPI_BIND_STATE), "Bus down");
    stop();
}

static void test_spi_id_tap_reads_the_flash(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    PRESS_SPI(JEDEC); /* The bus is down: the tap says why. */
    CHECK(device.spi_jedecs == 0);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Start the bus first");
    device.status.spi.running = true;
    ticks(STATUS_TICKS);
    device.spi_jedec_id[0] = 0xEF;
    device.spi_jedec_id[1] = 0x40;
    device.spi_jedec_id[2] = 0x18;
    PRESS_SPI(JEDEC);
    CHECK(device.spi_jedecs == 1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "ID: EF 40 18");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ID), "EF 40 18"); /* The readout follows the snapshot. */
    device.spi_jedec_result = ESP_ERR_INVALID_RESPONSE;
    PRESS_SPI(JEDEC);
    CHECK(device.spi_jedecs == 2);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "ID read failed 0x108");
    stop();
}

static void test_spi_read_shows_the_bytes(void)
{
    start(sizeof(ring));
    device.status.spi.running = true;
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    PRESS_SPI(READ); /* The op sheet opens in READ mode. */
    CHECK(VISIBLE(GSP_SPI_BIND_OP_SHEET));
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OP_TITLE), "READ");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_LEN), "16"); /* The default length. */
    CHOOSE_SPI(FOCUS, 0); /* The address field. */
    PRESS_SPI(CLR); /* It starts as "000000". */
    CHOOSE_SPI(KEY, 1);
    CHOOSE_SPI(KEY, 2);
    CHOOSE_SPI(KEY, 3);
    CHOOSE_SPI(KEY, 4);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ADDR), "1234");
    device.spi_read_len = 4;
    device.spi_read_bytes[0] = 0xDE;
    device.spi_read_bytes[1] = 0xAD;
    device.spi_read_bytes[2] = 0xBE;
    device.spi_read_bytes[3] = 0xEF;
    PRESS_SPI(RUN);
    CHECK(device.spi_reads == 1);
    CHECK(device.spi_read_addr == 0x1234);
    CHECK(device.spi_read_cap == 16); /* The length stepper sets the read size. */
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "read 0x001234: DE AD BE EF");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "DE AD BE EF");
    /* The stepper's new size reaches the next read. */
    for (int i = 0; i < 15; i++) {
        PRESS_SPI(LEN_DN);
    }
    CHECK_TEXT(TEXT(GSP_SPI_BIND_LEN), "1");
    PRESS_SPI(RUN);
    CHECK(device.spi_read_cap == 1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "read 0x001234: DE");
    stop();
}

static void test_spi_write_programs_the_bytes(void)
{
    start(sizeof(ring));
    device.status.spi.running = true;
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    PRESS_SPI(WRITE);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OP_TITLE), "WRITE");
    /* Nothing is focused yet: the keys go to the data field. */
    CHOOSE_SPI(KEY, 13);
    CHOOSE_SPI(KEY, 14); /* D E */
    CHOOSE_SPI(KEY, 10);
    CHOOSE_SPI(KEY, 15); /* A F */
    CHECK_TEXT(TEXT(GSP_SPI_BIND_DATA), "DEAF");
    PRESS_SPI(RUN);
    CHECK(device.spi_programs == 1);
    CHECK(device.spi_program_addr == 0); /* The address field still holds "000000". */
    CHECK(device.spi_program_len == 2);
    CHECK(device.spi_in_len == 2 && device.spi_in[0] == 0xDE && device.spi_in[1] == 0xAF);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "wrote 2 bytes at 0x000000");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "wrote 2 bytes");
    /* An empty data field writes nothing. */
    PRESS_SPI(OP_CLOSE);
    PRESS_SPI(WRITE);
    PRESS_SPI(RUN);
    CHECK(device.spi_programs == 1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "No bytes to write");
    stop();
}

static void test_spi_erase_sector_and_chip_confirmation(void)
{
    start(sizeof(ring));
    device.status.spi.running = true;
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    PRESS_SPI(ERASE);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OP_TITLE), "ERASE");
    CHOOSE_SPI(FOCUS, 0);
    PRESS_SPI(CLR);
    CHOOSE_SPI(KEY, 1);
    CHOOSE_SPI(KEY, 2);
    CHOOSE_SPI(KEY, 3);
    CHOOSE_SPI(KEY, 4);
    CHOOSE_SPI(KEY, 5);
    CHOOSE_SPI(KEY, 6);
    PRESS_SPI(RUN);
    CHECK(device.spi_erase_sectors == 1);
    CHECK(device.spi_erase_addr == 0x123456); /* The service rounds the address down. */
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "sector 0x123000 erased");
    /* Chip erase needs its confirmation: the first tap arms, the second queues. */
    PRESS_SPI(CHIP);
    CHECK(device.spi_erase_chips == 0);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "Tap Chip again to erase all");
    /* The fake driver has not run the erase: the snapshot still says none. */
    device.status.spi.erase_result = APP_SPI_ERASE_RESULT_NONE;
    PRESS_SPI(CHIP);
    CHECK(device.spi_erase_chips == 1);
    CHECK(device.spi_erase_chip_confirmed);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "Erasing...");
    /* A tap while one is queued neither re-arms nor queues again. */
    PRESS_SPI(CHIP);
    CHECK(device.spi_erase_chips == 1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Already erasing");
    /* The erase task finished: the result follows the next status, as on the
     * device, where the flash never answers in the same tick as the tap. */
    device.status.spi.erasing = false;
    device.status.spi.erase_result = 0;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RESULT), "chip erased");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "chip erased");
    /* A failed erase reports its code, as the queued one always did. */
    device.status.spi.erase_result = APP_SPI_ERASE_RESULT_NONE;
    PRESS_SPI(CHIP);
    PRESS_SPI(CHIP);
    CHECK(device.spi_erase_chips == 2);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "Erasing...");
    device.status.spi.erasing = false;
    device.status.spi.erase_result = (uint16_t)ESP_ERR_TIMEOUT;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Erase failed 0x107"); /* ESP_ERR_TIMEOUT. */
    /* Reopening the sheet disarms the armed chip key. */
    PRESS_SPI(OP_CLOSE);
    PRESS_SPI(ERASE);
    PRESS_SPI(CHIP);
    CHECK(device.spi_erase_chips == 2); /* One tap only arms again. */
    CHECK_TEXT(TEXT(GSP_SPI_BIND_OUT), "Tap Chip again to erase all");
    stop();
}

static void test_spi_clock_choice_shows_in_force(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    CHECK(VISIBLE(GSP_SPI_BIND_ON_CLOCK_10M));
    CHECK(!VISIBLE(GSP_SPI_BIND_ON_CLOCK_100K));
    CHECK(!VISIBLE(GSP_SPI_BIND_ON_CLOCK_1M));
    CHECK(!VISIBLE(GSP_SPI_BIND_ON_CLOCK_40M));
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RATE), "10 MHz");
    CHOOSE_SPI(CLOCK, APP_SPI_CLOCK_MAX_HZ);
    CHECK(device.spi_clock == APP_SPI_CLOCK_MAX_HZ);
    CHECK(!VISIBLE(GSP_SPI_BIND_ON_CLOCK_10M));
    CHECK(VISIBLE(GSP_SPI_BIND_ON_CLOCK_40M));
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RATE), "40 MHz!"); /* The wiring warning rides along. */
    device.status.spi.running = true;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_STATE), "Bus up at 40 MHz - wiring!");
    CHOOSE_SPI(CLOCK, APP_SPI_CLOCK_MIN_HZ);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RATE), "100 kHz");
    CHECK(VISIBLE(GSP_SPI_BIND_ON_CLOCK_100K));
    CHECK(!VISIBLE(GSP_SPI_BIND_ON_CLOCK_40M));
    /* A refused clock change says so and keeps the clock in force. */
    device.spi_clock_result = ESP_ERR_INVALID_ARG;
    CHOOSE_SPI(CLOCK, 1000000);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Clock not applied");
    CHECK(device.spi_clock == APP_SPI_CLOCK_MIN_HZ);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_RATE), "100 kHz");
    stop();
}

static void test_spi_gear_opens_and_closes_the_sheet(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    CHECK(!VISIBLE(GSP_SPI_BIND_SETTINGS_SHEET));
    PRESS_SPI(GEAR);
    CHECK(VISIBLE(GSP_SPI_BIND_SETTINGS_SHEET));
    PRESS_SPI(SETTINGS_CLOSE);
    CHECK(!VISIBLE(GSP_SPI_BIND_SETTINGS_SHEET));
    stop();
}

static void test_spi_keypad_edits_the_focused_field(void)
{
    start(sizeof(ring));
    device.status.spi.running = true;
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    PRESS_SPI(READ);
    /* Nothing is focused yet: the keys go to the data field. */
    CHOOSE_SPI(KEY, 1);
    CHOOSE_SPI(KEY, 2);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_DATA), "12");
    CHOOSE_SPI(FOCUS, 0); /* The address field. */
    PRESS_SPI(CLR); /* It starts as "000000". */
    CHOOSE_SPI(KEY, 3);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ADDR), "3");
    CHECK_TEXT(TEXT(GSP_SPI_BIND_DATA), "12"); /* The data stays. */
    PRESS_SPI(DEL);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ADDR), "");
    /* The address takes six digits at most. */
    for (int i = 0; i < 7; i++) {
        CHOOSE_SPI(KEY, 1);
    }
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ADDR), "111111");
    /* The length stepper stays inside 1..SPI_LEN_MAX. */
    for (int i = 0; i < 70; i++) {
        PRESS_SPI(LEN_UP);
    }
    CHECK_TEXT(TEXT(GSP_SPI_BIND_LEN), "64");
    for (int i = 0; i < 70; i++) {
        PRESS_SPI(LEN_DN);
    }
    CHECK_TEXT(TEXT(GSP_SPI_BIND_LEN), "1");
    stop();
}

static void test_spi_op_failures_show_alerts(void)
{
    start(sizeof(ring));
    device.status.spi.running = true;
    change_scene(APP_PANEL_SCENE_SPI);
    ticks(1);
    PRESS_SPI(READ);
    device.spi_read_result = ESP_ERR_INVALID_STATE;
    PRESS_SPI(RUN);
    CHECK(device.spi_reads == 1);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Bus is down");
    device.spi_read_result = ESP_ERR_TIMEOUT;
    PRESS_SPI(RUN);
    CHECK(device.spi_reads == 2);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Flash busy at 0x000000");
    device.spi_read_result = ESP_ERR_INVALID_RESPONSE;
    PRESS_SPI(RUN);
    CHECK(device.spi_reads == 3);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Op failed 0x108");
    /* An op on a down bus never reaches the service. */
    device.status.spi.running = false;
    ticks(STATUS_TICKS);
    PRESS_SPI(RUN);
    CHECK(device.spi_reads == 3);
    CHECK_TEXT(TEXT(GSP_SPI_BIND_ALERT), "Start the bus first");
    stop();
}

/* ---- ADC scene ---- */

static void test_adc_strip_names_the_scene_and_the_rate(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_ADC);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_STRIP_LABEL), "ADC");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_RATE), "10 S/s");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_0), "CH0 46  --"); /* Enabled, tool down. */
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_1), "CH1 47  --");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_2), "CH2 48  off"); /* The optional pins are opt-in. */
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_3), "CH3 53  off");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_STATE), "Stopped");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_STATE), ""); /* No capture yet. */
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_KEY), "Capture");
    /* B1: the target reports calibrated=false, so the uncalibrated caveat is on the
     * note line even while the tool is down (see test_adc_note_warns_when_uncalibrated). */
    CHECK_TEXT(TEXT(GSP_ADC_BIND_NOTE), "Uncalibrated: mV are indicative; raw counts are exact");
    CHECK(!VISIBLE(GSP_ADC_BIND_RUNMK));
    CHECK(!VISIBLE(GSP_ADC_BIND_SETTINGS_SHEET));
    stop();
}

/* B1: the device scene carries the uncalibrated caveat exactly while the snapshot says
 * calibrated=false, and a bipolar (documented-model) reading renders with its sign. */
static void test_adc_note_warns_when_uncalibrated(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_ADC);
    ticks(1);
    CHECK(!device.status.adc.calibrated); /* The fake target has no calibration scheme. */
    CHECK_TEXT(TEXT(GSP_ADC_BIND_NOTE), "Uncalibrated: mV are indicative; raw counts are exact");
    /* A calibrated target reports no caveat. */
    device.status.adc.calibrated = true;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_NOTE), "");
    /* The documented model is bipolar: a negative reading shows its sign. */
    device.status.adc.calibrated = false;
    device.status.adc.running = true;
    device.status.adc.ch[0].enabled = true;
    device.status.adc.ch[0].active = true;
    device.status.adc.ch[0].mv = -135;
    device.status.adc.ch[0].min_mv = -1230;
    device.status.adc.ch[0].max_mv = 135;
    device.status.adc.ch[0].mean_mv = 0;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_0), "CH0 46  -135 mV  -1230/ 135/   0");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_NOTE), "Uncalibrated: mV are indicative; raw counts are exact");
    stop();
}

static void test_adc_start_stop_follows_the_tool_state(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_ADC);
    ticks(1);
    device.adc_start_result = ESP_ERR_TIMEOUT;
    PRESS_ADC(STARTSTOP);
    CHECK(device.adc_starts == 1);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_ALERT), "Start failed");
    device.adc_start_result = ESP_OK;
    ticks(ALERT_TICKS + 1); /* The failure is no news once it has aged out. */
    PRESS_ADC(STARTSTOP);
    CHECK(device.adc_starts == 2);
    CHECK(device.status.adc.running);
    CHECK(VISIBLE(GSP_ADC_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_ADC_BIND_STATE), "Sampling 10 S/s, avg x1");
    /* A live row shows the value with its min/max/mean. */
    device.status.adc.ch[0].active = true;
    device.status.adc.ch[0].mv = 1650;
    device.status.adc.ch[0].min_mv = 1200;
    device.status.adc.ch[0].max_mv = 2100;
    device.status.adc.ch[0].mean_mv = 1649;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_0), "CH0 46  1650 mV  1200/2100/1649");
    /* An enabled channel without its pin shows no value: a degraded start. */
    device.status.adc.ch[2].enabled = true;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_2), "CH2 48  no pin");
    /* A rate change shows in the state line while the tool runs. */
    CHOOSE_ADC(RATE, 50);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_STATE), "Sampling 50 S/s, avg x1");
    PRESS_ADC(STARTSTOP);
    CHECK(device.adc_stops == 1);
    CHECK(!VISIBLE(GSP_ADC_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_ADC_BIND_STATE), "Stopped");
    stop();
}

static void test_adc_hold_freezes_the_enabled_channels(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_ADC);
    ticks(1);
    PRESS_ADC(HOLD_ALL);
    CHECK(device.adc_holds == 2); /* Only the two enabled channels. */
    CHECK(device.status.adc.ch[0].hold && device.status.adc.ch[1].hold);
    CHECK(!device.status.adc.ch[2].hold);
    PRESS_ADC(HOLD_ALL);
    CHECK(device.adc_holds == 4);
    CHECK(!device.status.adc.ch[0].hold && !device.status.adc.ch[1].hold);
    /* A row tap toggles one enabled channel only; an "off" row ignores its tap. */
    CHOOSE_ADC(HOLD, 1);
    CHECK(device.adc_holds == 5 && device.adc_last_hold_ch == 1 && device.adc_last_hold_on);
    CHOOSE_ADC(HOLD, 2);
    CHECK(device.adc_holds == 5);
    /* The row shows the HOLD flag at once, next to the frozen value. */
    device.status.adc.running = true;
    device.status.adc.ch[1].active = true;
    device.status.adc.ch[1].mv = 1650;
    device.status.adc.ch[1].min_mv = 1200;
    device.status.adc.ch[1].max_mv = 2100;
    device.status.adc.ch[1].mean_mv = 1649;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_1), "CH1 47  1650 mV  1200/2100/1649 HOLD");
    stop();
}

static void test_adc_capture_arms_stops_and_reports(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_ADC);
    ticks(1);
    PRESS_ADC(CAPTURE); /* The tool is down: the tap says why. */
    CHECK(device.adc_arms == 0);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_ALERT), "Start the tool first");
    device.adc_start_result = ESP_OK;
    ticks(ALERT_TICKS + 1);
    PRESS_ADC(STARTSTOP);
    CHECK(device.status.adc.running);
    device.adc_arm_result = ESP_ERR_NO_MEM;
    PRESS_ADC(CAPTURE);
    CHECK(device.adc_arms == 1);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_ALERT), "No memory for capture");
    device.adc_arm_result = ESP_ERR_INVALID_STATE;
    ticks(ALERT_TICKS + 1);
    PRESS_ADC(CAPTURE);
    CHECK(device.adc_arms == 2);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_ALERT), "Capture refused");
    device.adc_arm_result = ESP_OK;
    ticks(ALERT_TICKS + 1);
    PRESS_ADC(CAPTURE);
    CHECK(device.adc_arms == 3);
    CHECK(device.status.adc.capture_state == APP_ADC_CAPTURE_ARMED);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_STATE), "Capture armed: waiting for the trigger");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_KEY), "Stop"); /* The key becomes the stop. */
    /* The capture fills, then the key stops it early; the window reports what it holds. */
    device.status.adc.capture_state = APP_ADC_CAPTURE_CAPTURING;
    device.status.adc.capture_captured = 1234;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_STATE), "Capturing: 1234 samples");
    PRESS_ADC(CAPTURE);
    CHECK(device.adc_capture_stops == 1);
    device.status.adc.capture_state = APP_ADC_CAPTURE_DONE;
    device.status.adc.capture_captured = 4096;
    device.status.adc.capture_dropped = 7;
    device.status.adc.capture_partial = true;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_STATE), "Capture done: 4096 samples, 7 dropped (partial)");
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_KEY), "Capture"); /* Done: the key arms again. */
    /* A clean capture carries no dropped count. */
    device.status.adc.capture_partial = false;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CAPTURE_STATE), "Capture done: 4096 samples");
    stop();
}

static void test_adc_settings_sheet_and_choices(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_ADC);
    ticks(1);
    PRESS_ADC(GEAR);
    CHECK(VISIBLE(GSP_ADC_BIND_SETTINGS_SHEET));
    CHECK(VISIBLE(GSP_ADC_BIND_ON_RATE_10)); /* The driver's default rate. */
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_RATE_1));
    CHECK(VISIBLE(GSP_ADC_BIND_ON_AVG_1));
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_AVG_4));
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_CH_2));
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_CH_3));
    CHOOSE_ADC(RATE, 50);
    CHECK(device.adc_last_rate == 50);
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_RATE_10));
    CHECK(VISIBLE(GSP_ADC_BIND_ON_RATE_50));
    CHECK_TEXT(TEXT(GSP_ADC_BIND_RATE), "50 S/s"); /* The strip follows at once. */
    CHECK_TEXT(TEXT(GSP_ADC_BIND_STATE), "Stopped"); /* The rate waits for a running tool. */
    CHOOSE_ADC(RATE, 200);
    CHECK(VISIBLE(GSP_ADC_BIND_ON_RATE_200));
    device.adc_rate_result = ESP_ERR_INVALID_ARG;
    CHOOSE_ADC(RATE, 1);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_ALERT), "Rate not applied");
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_RATE_1)); /* The refused change keeps the old rate. */
    device.adc_rate_result = ESP_OK;
    CHOOSE_ADC(AVERAGING, 16);
    CHECK(device.adc_last_averaging == 16);
    CHECK(VISIBLE(GSP_ADC_BIND_ON_AVG_16));
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_AVG_1));
    device.adc_averaging_result = ESP_ERR_INVALID_ARG;
    CHOOSE_ADC(AVERAGING, 4);
    CHECK_TEXT(TEXT(GSP_ADC_BIND_ALERT), "Averaging not applied");
    device.adc_averaging_result = ESP_OK;
    /* The optional channels toggle from the sheet. */
    CHOOSE_ADC(ENABLE, 2);
    CHECK(device.adc_last_channel == 2 && device.adc_last_channel_on);
    CHECK(device.status.adc.ch[2].enabled);
    CHECK(VISIBLE(GSP_ADC_BIND_ON_CH_2));
    CHECK_TEXT(TEXT(GSP_ADC_BIND_CH_2), "CH2 48  --"); /* Enabled, tool down. */
    CHOOSE_ADC(ENABLE, 2);
    CHECK(!device.status.adc.ch[2].enabled);
    CHECK(!VISIBLE(GSP_ADC_BIND_ON_CH_2));
    PRESS_ADC(SETTINGS_CLOSE);
    CHECK(!VISIBLE(GSP_ADC_BIND_SETTINGS_SHEET));
    stop();
}

/* ---- Signal tool scene ---- */

static void test_signal_strip_names_the_scene_and_the_rate(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_PWM);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_STRIP_LABEL), "PWM");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_RATE), "1000 Hz"); /* The default PWM pair. */
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_PWM), "> PWM  1000 Hz  50.0 %");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_FREQ), "  FREQ  --");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_RMT), "  RMT  no pattern");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_STATE), "Stopped");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_PATTERN), "Pattern: none loaded");
    /* B1: the LEDC divider cannot realize 0.1 % steps above 78 kHz; the caveat is
     * always on the note line (see the component README). */
    CHECK_TEXT(TEXT(GSP_PWM_BIND_NOTE), "Above 78 kHz the duty step is 0.2 %, not 0.1 %");
    CHECK(!VISIBLE(GSP_PWM_BIND_RUNMK));
    CHECK(!VISIBLE(GSP_PWM_BIND_SETTINGS_SHEET));
    /* FREQ mode: the strip keeps the output state visible; "--" before the first
     * measurement or after a stop cleared the readout. */
    device.status.sig.mode = APP_SIG_MODE_FREQ;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_RATE), "--");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_FREQ), "> FREQ  --");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_PWM), "  PWM  1000 Hz  50.0 %");
    device.status.sig.running = true;
    device.status.sig.freq.hz = 12345;
    device.status.sig.freq.duty_millipct = 25500;
    device.status.sig.freq.stable = true;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_RATE), "12345 Hz");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_FREQ), "> FREQ  12345 Hz  25.5 % stable");
    CHECK(VISIBLE(GSP_PWM_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_PWM_BIND_STATE), "Counting on GPIO38");
    /* RMT mode: the strip shows the repeat rate, the row the loaded pattern. */
    device.status.sig.mode = APP_SIG_MODE_RMT;
    device.status.sig.pattern_runs = 2;
    device.status.sig.pattern_total_us = 1000;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_RATE), "100 Hz");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_RMT), "> RMT  2 runs  1000 us  100 Hz");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_PATTERN), "Pattern: 2 runs, 1000 us, repeat 100 Hz");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_STATE), "Pattern repeating on GPIO38");
    /* A pattern of a second or more shows seconds, one decimal. */
    device.status.sig.pattern_total_us = 1234567;
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_RMT), "> RMT  2 runs  1.2 s  100 Hz");
    stop();
}

static void test_signal_start_stop_follows_the_tool_state(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_PWM);
    ticks(1);
    device.signal_start_result = ESP_ERR_INVALID_STATE;
    PRESS_SIGNAL(STARTSTOP);
    CHECK(device.signal_starts == 1);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ALERT), "Start failed");
    device.signal_start_result = ESP_OK;
    ticks(ALERT_TICKS + 1); /* The failure is no news once it has aged out. */
    PRESS_SIGNAL(STARTSTOP);
    CHECK(device.signal_starts == 2);
    CHECK(device.status.sig.running);
    CHECK(VISIBLE(GSP_PWM_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_PWM_BIND_STATE), "Output up: 1000 Hz, 50.0 %");
    PRESS_SIGNAL(STARTSTOP);
    CHECK(device.signal_stops == 1);
    CHECK(!VISIBLE(GSP_PWM_BIND_RUNMK));
    CHECK_TEXT(TEXT(GSP_PWM_BIND_STATE), "Stopped");
    /* The settings survive the stop, like the ADC's rate and channel enables. */
    CHECK(device.status.sig.freq_hz == 1000 && device.status.sig.duty_millipct == 50000);
    stop();
}

static void test_signal_mode_cycle_and_rows(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_PWM);
    ticks(1);
    PRESS_SIGNAL(MODE); /* PWM -> FREQ. */
    CHECK(device.signal_modes == 1 && device.signal_last_mode == APP_SIG_MODE_FREQ);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_FREQ), "> FREQ  --");
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_PWM), "  PWM  1000 Hz  50.0 %");
    PRESS_SIGNAL(MODE); /* FREQ -> RMT. */
    CHECK(device.signal_last_mode == APP_SIG_MODE_RMT);
    PRESS_SIGNAL(MODE); /* RMT -> PWM. */
    CHECK(device.signal_last_mode == APP_SIG_MODE_PWM);
    /* A mode row tap selects that mode directly; an out-of-range arg is ignored. */
    CHOOSE_SIGNAL(MODE_SET, 2);
    CHECK(device.signal_modes == 4 && device.signal_last_mode == APP_SIG_MODE_RMT);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_RMT), "> RMT  no pattern");
    CHOOSE_SIGNAL(MODE_SET, 9);
    CHECK(device.signal_modes == 4);
    /* A refused mode switch shows an alert; the mode stays. */
    device.signal_set_mode_result = ESP_ERR_INVALID_STATE;
    PRESS_SIGNAL(MODE);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ALERT), "Mode not applied");
    CHECK(device.status.sig.mode == APP_SIG_MODE_RMT);
    stop();
}

static void test_signal_freq_and_duty_keys(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_PWM);
    ticks(1);
    PRESS_SIGNAL(FREQ_UP); /* The step is a tenth of the frequency: 1000 + 100. */
    CHECK(device.signal_pwm_sets == 1);
    CHECK(device.signal_last_freq == 1100 && device.signal_last_duty == 50000);
    /* The applied pair is in force at once, so the next press steps from 1100:
     * 1100 - 110 = 990. */
    PRESS_SIGNAL(FREQ_DOWN);
    CHECK(device.signal_last_freq == 990);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ROW_PWM), "> PWM  990 Hz  50.0 %");
    /* The step saturates at the bounds instead of wrapping. */
    device.status.sig.freq_hz = 100000;
    ticks(STATUS_TICKS);
    PRESS_SIGNAL(FREQ_UP);
    CHECK(device.signal_last_freq == 100000);
    device.status.sig.freq_hz = 1;
    ticks(STATUS_TICKS);
    PRESS_SIGNAL(FREQ_DOWN);
    CHECK(device.signal_last_freq == 1);
    /* The duty steps by 5 %, clamped to 0..100 %; the frequency rides along. */
    device.status.sig.freq_hz = 1000;
    device.status.sig.duty_millipct = 50000;
    ticks(STATUS_TICKS);
    PRESS_SIGNAL(DUTY_UP);
    CHECK(device.signal_last_freq == 1000 && device.signal_last_duty == 55000);
    device.status.sig.duty_millipct = 100000;
    ticks(STATUS_TICKS);
    PRESS_SIGNAL(DUTY_UP);
    CHECK(device.signal_last_duty == 100000);
    device.status.sig.duty_millipct = 0;
    ticks(STATUS_TICKS);
    PRESS_SIGNAL(DUTY_DOWN);
    CHECK(device.signal_last_duty == 0);
    /* A refused pair shows an alert and keeps the old settings. */
    device.signal_pwm_set_result = ESP_ERR_INVALID_ARG;
    PRESS_SIGNAL(FREQ_UP);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ALERT), "Frequency not applied");
    CHECK(device.status.sig.freq_hz == 1000); /* The refused pair was not applied. */
    stop();
}

static void test_signal_settings_sheet_and_choices(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_PWM);
    ticks(1);
    CHECK(!VISIBLE(GSP_PWM_BIND_SETTINGS_SHEET));
    CHECK(VISIBLE(GSP_PWM_BIND_ON_FREQ_1K)); /* The default frequency is marked. */
    CHECK(VISIBLE(GSP_PWM_BIND_ON_DUTY_50));
    CHECK(!VISIBLE(GSP_PWM_BIND_ON_FREQ_10K));
    PRESS_SIGNAL(GEAR);
    CHECK(VISIBLE(GSP_PWM_BIND_SETTINGS_SHEET));
    CHOOSE_SIGNAL(FREQ_PRESET, 10000);
    CHECK(device.signal_last_freq == 10000 && device.signal_last_duty == 50000);
    CHECK(!VISIBLE(GSP_PWM_BIND_ON_FREQ_1K));
    CHECK(VISIBLE(GSP_PWM_BIND_ON_FREQ_10K));
    CHECK_TEXT(TEXT(GSP_PWM_BIND_RATE), "10000 Hz"); /* The strip follows at once. */
    CHOOSE_SIGNAL(DUTY_PRESET, 25000);
    CHECK(device.signal_last_freq == 10000 && device.signal_last_duty == 25000);
    CHECK(VISIBLE(GSP_PWM_BIND_ON_DUTY_25));
    CHECK(!VISIBLE(GSP_PWM_BIND_ON_DUTY_50));
    PRESS_SIGNAL(SETTINGS_CLOSE);
    CHECK(!VISIBLE(GSP_PWM_BIND_SETTINGS_SHEET));
    /* A refused setting shows an alert and keeps the old marks. */
    device.signal_pwm_set_result = ESP_ERR_INVALID_ARG;
    PRESS_SIGNAL(GEAR);
    CHOOSE_SIGNAL(FREQ_PRESET, 100000);
    CHECK_TEXT(TEXT(GSP_PWM_BIND_ALERT), "Setting not applied");
    CHECK(VISIBLE(GSP_PWM_BIND_ON_FREQ_10K));
    stop();
}

/* ---- Wiring table ---- */

static void test_wiring_table_colors(void)
{
    start(sizeof(ring));
    give_tool(&device.status.tools[APP_PIN_TOOL_UART], APP_PIN_TOOL_UART, true, false,
    (const uint8_t[]) {
        10, 11
    }, 2);
    device.status.ntools = 1;
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    /* A running tool holds its pins. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H1_P6] == COLOR_ACCENT); /* GPIO 11, RX. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H1_P8] == COLOR_ACCENT); /* GPIO 10, TX. */
    /* An instrument pin whose tool does not run is outlined. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H1_P2] == COLOR_IDLE); /* GPIO 46, ADC1. */
    /* Unused, codec-muxed and power pins are dim. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H1_P1] == COLOR_DIM); /* GPIO 49, codec. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H1_P17] == COLOR_DIM); /* A power pin. */
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_PIN_H1_P6_FN), "RX");
    stop();
}

/* A degraded ADC whose optional pins a running tool holds shows who owns them. */
static void test_degraded_adc_renders_owned_by_spi(void)
{
    start(sizeof(ring));
    give_tool(&device.status.tools[APP_PIN_TOOL_UART], APP_PIN_TOOL_UART, true, false,
    (const uint8_t[]) {
        10, 11
    }, 2);
    give_tool(&device.status.tools[APP_PIN_TOOL_SPI], APP_PIN_TOOL_SPI, true, false,
    (const uint8_t[]) {
        19, 48, 53, 55
    }, 4);
    give_tool(&device.status.tools[APP_PIN_TOOL_ADC], APP_PIN_TOOL_ADC, true, true, NULL, 0);
    device.status.ntools = APP_PIN_TOOL_COUNT;
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    /* The ADC's optional pins SPI holds show who owns them, in warning color. */
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_PIN_H2_P2_FN), "owned by SPI"); /* GPIO 53. */
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_PIN_H2_P4_FN), "owned by SPI"); /* GPIO 48. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H2_P2] == COLOR_HELD);
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H2_P4] == COLOR_HELD);
    /* The rest of the table is unaffected. */
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_PIN_H2_P1_FN), "CLK");
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H2_P1] == COLOR_ACCENT); /* SPI holds GPIO 55. */
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H1_P11] == COLOR_IDLE); /* GPIO 38, PWM idle. */
    /* The notice goes away when the holding tool stops. */
    give_tool(&device.status.tools[APP_PIN_TOOL_SPI], APP_PIN_TOOL_SPI, false, false, NULL, 0);
    ticks(STATUS_TICKS);
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_PIN_H2_P2_FN), "MOSI");
    CHECK(gsp.colors[GSP_SYSTEM_BIND_PIN_H2_P2] == COLOR_IDLE);
    stop();
}

/* R13b: a tap on a lit instrument pin goes to the owning tool's scene. The running
 * tool holding the pin wins over the static map; UART, I2C and SPI have scenes. */
static void test_pin_tap_goes_to_the_owning_scene(void)
{
    start(sizeof(ring));
    give_tool(&device.status.tools[APP_PIN_TOOL_UART], APP_PIN_TOOL_UART, true, false,
    (const uint8_t[]) {
        10, 11
    }, 2);
    device.status.ntools = 1;
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    press_system(GSP_SYSTEM_ACTION_PIN, 8); /* H1 P8, GPIO 10: the running UART holds it. */
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_UART);
    /* The owner committed the change, and the panel was told about it. */
    CHECK(device.scene_changes == 2 && device.last_scene == APP_PANEL_SCENE_UART);
    CHECK(gsp.goto_calls == 0); /* The panel went through the port, not behind it. */
    stop();
}

static void test_pin_tap_prefers_the_snapshot_holder(void)
{
    start(sizeof(ring));
    give_tool(&device.status.tools[APP_PIN_TOOL_SPI], APP_PIN_TOOL_SPI, true, false,
    (const uint8_t[]) {
        10, 19, 48, 53, 55
    }, 5);
    device.status.ntools = APP_PIN_TOOL_COUNT;
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    /* GPIO 10: the static map would say UART, but the running SPI tool holds it,
     * so the tap goes to the holder's scene, not the map's. */
    press_system(GSP_SYSTEM_ACTION_PIN, 8);
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_SPI);
    stop();
}

static void test_pin_tap_without_a_scene_does_nothing(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    /* No tool runs: the static map answers, and its tools have no scene yet.
     * I2C, SPI and ADC have scenes now (Tasks 7-9, see the tests below), so a
     * power pin is what stays unmapped. */
    press_system(GSP_SYSTEM_ACTION_PIN, 20); /* H1 P20, a power pin. */
    CHECK(device.goto_calls == 0);
    stop();
}

/* R13b/T5: GPIO 0/1 map to I2C, and the I2C tool has its own scene. */
static void test_pin_tap_on_an_i2c_pin_goes_to_the_i2c_scene(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    press_system(GSP_SYSTEM_ACTION_PIN, 16); /* H1 P16, GPIO 0: the I2C tool. */
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_I2C);
    CHECK(device.scene_changes == 2 && device.last_scene == APP_PANEL_SCENE_I2C);
    stop();
}

/* R13b/T8: the SPI header pins go to the SPI scene. */
static void test_pin_tap_on_an_spi_pin_goes_to_the_spi_scene(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    press_system(GSP_SYSTEM_ACTION_PIN, 33); /* H2 P1, GPIO 55: the SPI tool. */
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_SPI);
    CHECK(device.scene_changes == 2 && device.last_scene == APP_PANEL_SCENE_SPI);
    stop();
}

/* R13b/T9: the ADC's default pins go to the ADC scene. The optional pins (48, 53)
 * keep falling back to SPI, which claims them first (R15). */
static void test_pin_tap_on_an_adc_pin_goes_to_the_adc_scene(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    press_system(GSP_SYSTEM_ACTION_PIN, 2); /* H1 P2, GPIO 46: the ADC voltmeter. */
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_ADC);
    CHECK(device.scene_changes == 2 && device.last_scene == APP_PANEL_SCENE_ADC);
    press_system(GSP_SYSTEM_ACTION_PIN, 34); /* H2 P2, GPIO 53: SPI claims it first. */
    CHECK(device.goto_calls == 2 && device.last_goto == APP_PANEL_SCENE_SPI);
    stop();
}

/* R13b/T10: the signal tool's pin goes to the signal scene. */
static void test_pin_tap_on_a_pwm_pin_goes_to_the_pwm_scene(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    press_system(GSP_SYSTEM_ACTION_PIN, 11); /* H1 P11, GPIO 38: the signal tool. */
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_PWM);
    CHECK(device.scene_changes == 2 && device.last_scene == APP_PANEL_SCENE_PWM);
    stop();
}

/* ---- Running tools ---- */

static void test_run_rows_list_the_running_tools(void)
{
    start(sizeof(ring));
    give_tool(&device.status.tools[APP_PIN_TOOL_UART], APP_PIN_TOOL_UART, true, false,
    (const uint8_t[]) {
        10, 11
    }, 2);
    give_tool(&device.status.tools[APP_PIN_TOOL_I2C], APP_PIN_TOOL_I2C, true, false,
    (const uint8_t[]) {
        0, 1
    }, 2);
    give_tool(&device.status.tools[APP_PIN_TOOL_ADC], APP_PIN_TOOL_ADC, true, true, NULL, 0);
    device.status.ntools = APP_PIN_TOOL_COUNT;
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_RUN_0), "I2C");
    CHECK(VISIBLE(GSP_SYSTEM_BIND_STOP_0));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_RUN_1), ""); /* SPI is idle. */
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_STOP_1));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_RUN_2), "ADC"); /* A degraded tool still runs. */
    CHECK(VISIBLE(GSP_SYSTEM_BIND_STOP_2));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_RUN_3), "");
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_STOP_3));
    /* UART always runs, but it is never listed. */
    stop();
}

/* A stop button calls the tool-stop port for its own tool only; slots address the
 * stoppable tools in tool-enum order, and UART is never one of them. */
static void test_stop_button_stops_only_its_tool(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    const app_pin_tool_t expected[] = {
        APP_PIN_TOOL_I2C, APP_PIN_TOOL_SPI, APP_PIN_TOOL_ADC, APP_PIN_TOOL_PWM
    };
    for (uint32_t slot = 0; slot < sizeof(expected) / sizeof(expected[0]); slot++) {
        press_system(GSP_SYSTEM_ACTION_STOP, slot);
        CHECK(device.stop_calls == (int)slot + 1);
        CHECK(device.last_stop == (int)expected[slot]);
    }
    press_system(GSP_SYSTEM_ACTION_STOP, 9); /* Beyond the rows: ignored. */
    CHECK(device.stop_calls == 4);
    stop();
}

static void test_suite_info(void)
{
    start(sizeof(ring));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    ticks(1);
    const char *info = TEXT(GSP_SYSTEM_BIND_SUITE_INFO);
    CHECK(strncmp(info, "record ", 7) == 0);
    const size_t len = strlen(info);
    CHECK(len > 15 && strcmp(info + len - 8, " kB free") == 0);
    stop();
}

/* ---- Connection ---- */

/* Shows the own network's first step with its code drawn, on the system scene. */
static void show_own_network(void)
{
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX) && gsp.shows_code);
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PASSWORD), PASSWORD);
}

static bool panel_holds(const void *data, size_t len)
{
    return memmem(panel, malloc_usable_size(panel), data, len) != NULL;
}

/* Neither the panel nor GSP may keep anything that lets someone in. Only callable
 * while the system scene is shown, where the credentials' elements live. */
static void check_forgotten(void)
{
    static const uint8_t modules[] = { QR_BLACK, QR_BLACK, QR_BLACK, QR_BLACK };
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_VALUE_0), "");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_ADDRESS_LONG), "");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PASSWORD), "");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PIN), "");
    CHECK(!panel_holds(PASSWORD_TAIL, strlen(PASSWORD_TAIL)));
    CHECK(!panel_holds(PIN_TAIL, strlen(PIN_TAIL)));
    CHECK(!panel_holds(modules, sizeof(modules)));
    CHECK(!gsp.shows_code);
}

static void test_code_is_drawn_once(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    ticks(STATUS_TICKS);
    CHECK(gsp.codes == 0); /* Not while the terminal is shown. */
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX) && gsp.shows_code);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_NET_DETAILS) && VISIBLE(GSP_SYSTEM_BIND_NET_STEP));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PASSWORD), PASSWORD);
    ticks(5 * STATUS_TICKS);
    CHECK(device.qr_calls == 1 && gsp.codes == 1 && gsp.blanks == 0);
    stop();
}

static void test_code_changes_while_decoding(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    press_system(GSP_SYSTEM_ACTION_STEP, 0);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX) && gsp.codes == 2);
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PASSWORD), "");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PIN), PIN);
    press_system(GSP_SYSTEM_ACTION_STEP, 0); /* Back, while the page's code is still being decoded. */
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX) && gsp.codes == 2);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX) && gsp.codes == 3); /* The page's code is never shown. */
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    stop();
}

static void test_credentials_go_with_their_network(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    ticks(NET_GUARD_TICKS);
    set_net(APP_NET_JOINING, "Caf\xc3\xa9", "", "");
    ticks(STATUS_TICKS); /* The state change is seen; the code is forgotten. */
    CHECK(device.retries == 0);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_NET_MESSAGE) && !VISIBLE(GSP_SYSTEM_BIND_NET_DETAILS) &&
          !VISIBLE(GSP_SYSTEM_BIND_NET_RETRY));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_NAME), "Caf?");
    CHECK(gsp.blanks == 1);
    finish_image(GSP_OK);
    check_forgotten();
    ticks(5 * STATUS_TICKS);
    CHECK(gsp.blanks == 1 && gsp.codes == 1);

    set_net(APP_NET_JOINED, "Caf\xc3\xa9", "", "192.168.178.123");
    ticks(STATUS_TICKS);
    CHECK(gsp.codes == 2 && !VISIBLE(GSP_SYSTEM_BIND_NET_STEP) && !VISIBLE(GSP_SYSTEM_BIND_NET_RETRY));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_ADDRESS_LONG), "192.168.178.123");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PIN), PIN);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    set_net(APP_NET_RETRYING, "Caf\xc3\xa9", "", "");
    ticks(STATUS_TICKS);
    finish_image(GSP_OK);
    check_forgotten();
    stop();
}

static void test_own_network_can_be_chosen(void)
{
    start(sizeof(ring));
    ticks(1);
    change_scene(APP_PANEL_SCENE_SYSTEM);
    set_net(APP_NET_JOINING, "Guests", "", "");
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_NET_USE_OWN) && !VISIBLE(GSP_SYSTEM_BIND_NET_RETRY));
    set_net(APP_NET_JOINED, "Guests", "", "192.168.1.7");
    ticks(STATUS_TICKS);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_NET_USE_OWN) && !VISIBLE(GSP_SYSTEM_BIND_NET_RETRY));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_NAME), "Guests");
    finish_image(GSP_OK);
    ticks(NET_GUARD_TICKS);
    PRESS_SYSTEM(USE_OWN);
    CHECK(device.own_requests == 1);

    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    device.status.net.own_chosen = true;
    ticks(STATUS_TICKS);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_NET_USE_OWN) && VISIBLE(GSP_SYSTEM_BIND_NET_RETRY));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_NOTE), "Chosen instead of saved Wi-Fi");
    CHECK(device.retries == 0);
    stop();
}

/* Retry takes the place of the button just pressed: a second tap must not undo it. */
static void test_second_tap_does_not_undo_the_first(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_JOINED, "Guests", "", "192.168.1.7");
    change_scene(APP_PANEL_SCENE_SYSTEM);
    finish_image(GSP_OK);
    ticks(NET_GUARD_TICKS);
    PRESS_SYSTEM(USE_OWN);
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    device.status.net.own_chosen = true;
    PRESS_SYSTEM(USE_OWN); /* Shows the change. */
    CHECK(VISIBLE(GSP_SYSTEM_BIND_NET_RETRY));
    PRESS_SYSTEM(RETRY);
    ticks(NET_GUARD_TICKS - 1);
    PRESS_SYSTEM(RETRY);
    CHECK(device.retries == 0);
    ticks(1);
    PRESS_SYSTEM(RETRY);
    CHECK(device.retries == 1);
    stop();
}

static void test_credentials_go_when_leaving_scene(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    change_scene(APP_PANEL_SCENE_UART);
    CHECK(gsp.blanks == 1);
    finish_image(GSP_OK);
    /* The panel keeps nothing that lets someone in; the scene it left holds only
     * what GSP itself renders when the scene comes back, and it is redrawn then. */
    CHECK(!panel_holds(PASSWORD_TAIL, strlen(PASSWORD_TAIL)));
    CHECK(!panel_holds(PIN_TAIL, strlen(PIN_TAIL)));
    CHECK(!gsp.shows_code);
    ticks(3 * STATUS_TICKS); /* Later status calls do not bring them back. */
    CHECK(!panel_holds(PASSWORD_TAIL, strlen(PASSWORD_TAIL)));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_PASSWORD), PASSWORD);
    CHECK(gsp.codes == 2);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    stop();
}

static void test_leaving_while_decoding(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_OWN, "Mosaico-AB12", PASSWORD, "192.168.4.1");
    change_scene(APP_PANEL_SCENE_SYSTEM); /* Submits the code; it is being decoded. */
    change_scene(APP_PANEL_SCENE_UART);
    CHECK(gsp.codes == 1 && gsp.blanks == 0); /* One image at a time. */
    finish_image(GSP_OK);
    ticks(1);
    CHECK(gsp.blanks == 1);
    change_scene(APP_PANEL_SCENE_SYSTEM); /* Back, while the blank image is being decoded. */
    finish_image(GSP_OK);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    ticks(1);
    CHECK(gsp.codes == 2 && !VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX) && gsp.shows_code);
    stop();
}

static void test_blank_image_is_repeated(void)
{
    start(sizeof(ring));
    ticks(1);
    show_own_network();
    gsp.image_error = ESP_GSP_ERR_TIMEOUT;
    set_net(APP_NET_JOINING, "Guest", "", ""); /* The code is no longer wanted. */
    ticks(STATUS_TICKS);
    CHECK(gsp.blanks == 0); /* A full queue is not a failure: it is repeated. */
    gsp.image_error = ESP_GSP_OK;
    ticks(STATUS_TICKS);
    CHECK(gsp.blanks == 1);
    finish_image(GSP_ERR_LIMIT_EXCEEDED);
    ticks(STATUS_TICKS);
    CHECK(gsp.blanks == 2);
    finish_image(GSP_OK);
    check_forgotten();
    ticks(3 * STATUS_TICKS);
    CHECK(gsp.blanks == 2);
    stop();
}

static void test_code_failures(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_JOINED, "Workshop", "", "192.168.1.7");
    change_scene(APP_PANEL_SCENE_SYSTEM);
    finish_image(GSP_ERR_LIMIT_EXCEEDED);
    ticks(ALERT_TICKS);
    CHECK(gsp.codes == 1 && !VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_QR_NOTE), "No code: type the details");
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_NET_VALUE_0), "192.168.1.7");
    change_scene(APP_PANEL_SCENE_UART); /* Coming back tries again. */
    if (gsp.decoding) {
        finish_image(GSP_OK);
    }
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(gsp.codes == 2);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX));

    gsp.image_error = ESP_GSP_ERR_TIMEOUT; /* A full queue is not a failure. */
    device.status.pin = "111111";
    ticks(STATUS_TICKS + 2);
    CHECK(gsp.codes == 2 && !VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_QR_NOTE), "Drawing the code");
    gsp.image_error = ESP_GSP_OK;
    ticks(1);
    CHECK(gsp.codes == 3);
    finish_image(GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_SYSTEM_BIND_QR_BOX));

    device.qr_result = ESP_FAIL;
    device.status.pin = "222222";
    ticks(STATUS_TICKS);
    CHECK(gsp.codes == 3 && !VISIBLE(GSP_SYSTEM_BIND_QR_BOX));
    CHECK_TEXT(TEXT(GSP_SYSTEM_BIND_QR_NOTE), "No code: type the details");
    stop();
}

/* ---- Lifecycle ---- */

static void test_arguments(void)
{
    const app_panel_ports_t ports = { 0 };
    app_panel_handle_t handle = (app_panel_handle_t)&instance;
    CHECK(app_panel_create(UI, &ports, &handle) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(handle == NULL);
    CHECK(app_panel_create(UI, &ports, NULL) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(app_panel_destroy(NULL) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(app_panel_destroy(&handle) == ESP_GSP_OK);

    /* Every port is required: one missing is refused before anything is created.
     * The record is a dummy here: it is never touched on the refused paths. */
    app_panel_ports_t full = make_ports();
    full.record = (app_record_handle_t)&instance;
#define REQUIRE_PORT(member) \
    do { \
        typeof(full.member) saved = full.member; \
        full.member = NULL; \
        CHECK(app_panel_create(UI, &full, &handle) == ESP_GSP_ERR_INVALID_ARG); \
        CHECK(handle == NULL); \
        full.member = saved; \
    } while (0)
    REQUIRE_PORT(record);
    REQUIRE_PORT(status);
    REQUIRE_PORT(send);
    REQUIRE_PORT(apply);
    REQUIRE_PORT(send_break);
    REQUIRE_PORT(retry_wifi);
    REQUIRE_PORT(use_own_network);
    REQUIRE_PORT(qr);
    REQUIRE_PORT(scene_goto);
    REQUIRE_PORT(scene_changed);
    REQUIRE_PORT(stop_tool);
    REQUIRE_PORT(i2c_start);
    REQUIRE_PORT(i2c_stop);
    REQUIRE_PORT(i2c_scan_request);
    REQUIRE_PORT(i2c_set_rate);
    REQUIRE_PORT(i2c_transfer);
    REQUIRE_PORT(spi_start);
    REQUIRE_PORT(spi_stop);
    REQUIRE_PORT(spi_jedec);
    REQUIRE_PORT(spi_set_clock);
    REQUIRE_PORT(spi_read);
    REQUIRE_PORT(spi_program);
    REQUIRE_PORT(spi_erase_sector);
    REQUIRE_PORT(spi_erase_chip);
    REQUIRE_PORT(adc_start);
    REQUIRE_PORT(adc_stop);
    REQUIRE_PORT(adc_set_rate);
    REQUIRE_PORT(adc_set_averaging);
    REQUIRE_PORT(adc_set_channel_enabled);
    REQUIRE_PORT(adc_set_hold);
    REQUIRE_PORT(adc_capture_arm);
    REQUIRE_PORT(adc_capture_stop);
#undef REQUIRE_PORT
}

static void test_destroy_flushes_first(void)
{
    start(sizeof(ring));
    ticks(1);
    gsp.flush_fails = true;
    CHECK(app_panel_destroy(&panel) == ESP_GSP_ERR_TIMEOUT);
    CHECK(panel != NULL && gsp.flushes == 1);
    gsp.flush_fails = false;
    CHECK(app_panel_destroy(&panel) == ESP_GSP_OK);
    CHECK(panel == NULL && gsp.flushes == 2);
    app_record_destroy(&record);
}

static void test_destroy_waits_for_image(void)
{
    start(sizeof(ring));
    ticks(1);
    set_net(APP_NET_JOINED, "Workshop", "", "192.168.1.7");
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(gsp.decoding);
    CHECK(app_panel_destroy(&panel) == ESP_GSP_ERR_INVALID_STATE);
    CHECK(panel != NULL && !gsp.tick && !gsp.event && gsp.flushes == 1);
    finish_image(GSP_ERR_CANCELLED);
    CHECK(app_panel_destroy(&panel) == ESP_GSP_OK);
    CHECK(panel == NULL);
    app_record_destroy(&record);
}

int main(void)
{
    RUN_TEST(test_rows);
    RUN_TEST(test_full_row_hides_cursor);
    RUN_TEST(test_only_changes_are_sent);
    RUN_TEST(test_refused_updates_are_repeated);
    RUN_TEST(test_cleared);
    RUN_TEST(test_pause);
    RUN_TEST(test_gap_notice);
    RUN_TEST(test_gap_after_pause);
    RUN_TEST(test_skip);
    RUN_TEST(test_keeps_up_with_the_fastest_output);
    RUN_TEST(test_burst_without_marks);
    RUN_TEST(test_alert_waits_off_the_terminal);
    RUN_TEST(test_failed_send_waits_for_loss_alert);
    RUN_TEST(test_send);
    RUN_TEST(test_note);
    RUN_TEST(test_settings_shown_are_those_in_force);
    RUN_TEST(test_settings_from_the_page_are_kept);
    RUN_TEST(test_failed_settings_are_forgotten);
    RUN_TEST(test_scene_change_reports_the_new_index);
    RUN_TEST(test_swiping_keeps_the_run_state);
    RUN_TEST(test_leaving_a_scene_clears_its_leftover_text);
    RUN_TEST(test_strip_names_the_scene_and_the_rate);
    RUN_TEST(test_gear_opens_and_closes_the_sheet);
    RUN_TEST(test_i2c_strip_names_the_scene_and_the_rate);
    RUN_TEST(test_i2c_scan_lists_the_hits);
    RUN_TEST(test_i2c_scan_beyond_the_rows_says_so);
    RUN_TEST(test_i2c_hit_tap_opens_the_comm_sheet);
    RUN_TEST(test_i2c_comm_writes_and_reads_a_register);
    RUN_TEST(test_i2c_keypad_edits_the_focused_field);
    RUN_TEST(test_i2c_nak_shows_an_alert);
    RUN_TEST(test_i2c_rate_choice_shows_in_force);
    RUN_TEST(test_i2c_start_stop_follows_the_bus_state);
    RUN_TEST(test_spi_strip_names_the_scene_and_the_clock);
    RUN_TEST(test_spi_start_stop_follows_the_bus_state);
    RUN_TEST(test_spi_id_tap_reads_the_flash);
    RUN_TEST(test_spi_read_shows_the_bytes);
    RUN_TEST(test_spi_write_programs_the_bytes);
    RUN_TEST(test_spi_erase_sector_and_chip_confirmation);
    RUN_TEST(test_spi_clock_choice_shows_in_force);
    RUN_TEST(test_spi_gear_opens_and_closes_the_sheet);
    RUN_TEST(test_spi_keypad_edits_the_focused_field);
    RUN_TEST(test_spi_op_failures_show_alerts);
    RUN_TEST(test_adc_strip_names_the_scene_and_the_rate);
    RUN_TEST(test_adc_note_warns_when_uncalibrated);
    RUN_TEST(test_adc_start_stop_follows_the_tool_state);
    RUN_TEST(test_adc_hold_freezes_the_enabled_channels);
    RUN_TEST(test_adc_capture_arms_stops_and_reports);
    RUN_TEST(test_adc_settings_sheet_and_choices);
    RUN_TEST(test_signal_strip_names_the_scene_and_the_rate);
    RUN_TEST(test_signal_start_stop_follows_the_tool_state);
    RUN_TEST(test_signal_mode_cycle_and_rows);
    RUN_TEST(test_signal_freq_and_duty_keys);
    RUN_TEST(test_signal_settings_sheet_and_choices);
    RUN_TEST(test_wiring_table_colors);
    RUN_TEST(test_degraded_adc_renders_owned_by_spi);
    RUN_TEST(test_pin_tap_goes_to_the_owning_scene);
    RUN_TEST(test_pin_tap_prefers_the_snapshot_holder);
    RUN_TEST(test_pin_tap_without_a_scene_does_nothing);
    RUN_TEST(test_pin_tap_on_an_i2c_pin_goes_to_the_i2c_scene);
    RUN_TEST(test_pin_tap_on_an_spi_pin_goes_to_the_spi_scene);
    RUN_TEST(test_pin_tap_on_an_adc_pin_goes_to_the_adc_scene);
    RUN_TEST(test_pin_tap_on_a_pwm_pin_goes_to_the_pwm_scene);
    RUN_TEST(test_run_rows_list_the_running_tools);
    RUN_TEST(test_stop_button_stops_only_its_tool);
    RUN_TEST(test_suite_info);
    RUN_TEST(test_code_is_drawn_once);
    RUN_TEST(test_code_changes_while_decoding);
    RUN_TEST(test_credentials_go_with_their_network);
    RUN_TEST(test_own_network_can_be_chosen);
    RUN_TEST(test_second_tap_does_not_undo_the_first);
    RUN_TEST(test_credentials_go_when_leaving_scene);
    RUN_TEST(test_leaving_while_decoding);
    RUN_TEST(test_blank_image_is_repeated);
    RUN_TEST(test_code_failures);
    RUN_TEST(test_arguments);
    RUN_TEST(test_destroy_flushes_first);
    RUN_TEST(test_destroy_waits_for_image);
    return 0;
}
