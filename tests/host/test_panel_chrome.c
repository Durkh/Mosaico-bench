// SPDX-License-Identifier: Apache-2.0
/* The AI button and the chrome toggle. The portable half (map/apply) is tested on its
 * own; the panel half runs the real controller against a small fake GSP: a posted
 * button event flips the strip/soft-key visibility on the UI loop, and a long press
 * goes to the UART scene without ever touching the chrome state. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_panel.h"
#define GSP_BUNDLE_ENABLE_RAW_IDS 1 /* The asserts below address elements by bind. */
#include "bundle_gsp.h"
#include "test_util.h"

#define TICK_MS      50
#define BIND_LIMIT   256 /* The bundle's largest bind id is below 192. */
#define BUTTON_SLOTS 4   /* The panel's post-button ring, kept in step with app_panel.c. */

#define VISIBLE(bind) gsp.visible[bind]

/* ---- The portable mapping: iot_button events in, actions out ---- */

static void test_map_short_press_toggles_chrome(void)
{
    CHECK(app_panel_chrome_map(APP_CHROME_SHORT_PRESS) == APP_CHROME_TOGGLE);
}

static void test_map_long_press_goes_uart_home(void)
{
    CHECK(app_panel_chrome_map(APP_CHROME_LONG_PRESS) == APP_CHROME_UART_HOME);
}

static void test_map_double_press_is_unused(void)
{
    CHECK(app_panel_chrome_map(APP_CHROME_DOUBLE_PRESS) == APP_CHROME_NONE);
}

static void test_map_other_events_do_nothing(void)
{
    /* Press down/up, repeats, the long-press hold and unknown values carry no action. */
    CHECK(app_panel_chrome_map(0) == APP_CHROME_NONE); /* BUTTON_PRESS_DOWN */
    CHECK(app_panel_chrome_map(1) == APP_CHROME_NONE); /* BUTTON_PRESS_UP */
    CHECK(app_panel_chrome_map(2) == APP_CHROME_NONE); /* BUTTON_PRESS_REPEAT */
    CHECK(app_panel_chrome_map(8) == APP_CHROME_NONE); /* BUTTON_LONG_PRESS_HOLD */
    CHECK(app_panel_chrome_map(9) == APP_CHROME_NONE); /* BUTTON_LONG_PRESS_UP */
    CHECK(app_panel_chrome_map(-1) == APP_CHROME_NONE);
    CHECK(app_panel_chrome_map(999) == APP_CHROME_NONE);
}

/* ---- The portable state: two confirmed states, and nothing else ---- */

static void test_toggle_flips_between_the_two_states(void)
{
    app_chrome_state_t state = APP_CHROME_STRIP;
    app_panel_chrome_apply(&state, APP_CHROME_TOGGLE);
    CHECK(state == APP_CHROME_KEYS);
    app_panel_chrome_apply(&state, APP_CHROME_TOGGLE);
    CHECK(state == APP_CHROME_STRIP);
}

static void test_toggle_never_leaves_the_two_states(void)
{
    /* Any run of toggles lands on one of the two confirmed states, and a state that
     * somehow holds neither is normalised by the next toggle. */
    for (int start = 0; start < 4; start++) {
        app_chrome_state_t state = start < 2 ? (app_chrome_state_t)start
                                             : (app_chrome_state_t)(100 + start);
        for (int n = 0; n < 6; n++) {
            app_panel_chrome_apply(&state, APP_CHROME_TOGGLE);
            CHECK(state == APP_CHROME_STRIP || state == APP_CHROME_KEYS);
        }
    }
}

static void test_uart_home_never_changes_the_chrome_state(void)
{
    app_chrome_state_t state = APP_CHROME_STRIP;
    app_panel_chrome_apply(&state, APP_CHROME_UART_HOME);
    CHECK(state == APP_CHROME_STRIP);
    app_panel_chrome_apply(&state, APP_CHROME_TOGGLE);
    app_panel_chrome_apply(&state, APP_CHROME_UART_HOME);
    CHECK(state == APP_CHROME_KEYS);
    app_panel_chrome_apply(&state, APP_CHROME_NONE);
    CHECK(state == APP_CHROME_KEYS);
}

static void test_boot_state_is_strip(void)
{
    /* R12: a fresh boot shows the strip with the keys hidden. The panel boots from
     * zero-initialized memory, so APP_CHROME_STRIP must be the enum's first value. */
    CHECK(APP_CHROME_STRIP == 0);
    const app_chrome_state_t fresh = { 0 };
    CHECK(fresh == APP_CHROME_STRIP);
}

/* ---- The fake GSP: only what the panel's create/tick/destroy path calls ---- */

static struct {
    bool visible[BIND_LIMIT];
    int visible_updates;

    int goto_calls; /* Direct GSP calls: the panel must never make them. */

    esp_gsp_timer_cb_t tick;
    esp_gsp_event_cb_t event;
    void *tick_ctx, *event_ctx;
} gsp;

static int instance;
#define UI ((esp_gsp_handle_t)(void *)&instance)

esp_gsp_err_t esp_gsp_set_text(esp_gsp_handle_t ui, uint16_t bind, const char *text)
{
    CHECK(ui == UI && bind < BIND_LIMIT && text != NULL);
    (void)text;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_set_visible(esp_gsp_handle_t ui, uint16_t bind, bool visible)
{
    CHECK(ui == UI && bind < BIND_LIMIT);
    gsp.visible_updates++;
    gsp.visible[bind] = visible;
    return ESP_GSP_OK;
}

esp_gsp_err_t esp_gsp_set_color(esp_gsp_handle_t ui, uint16_t bind, uint32_t color)
{
    CHECK(ui == UI && bind < BIND_LIMIT);
    (void)color;
    return ESP_GSP_OK;
}

/* The panel never switches scenes itself: it asks the owner through scene_goto(). This
 * fake exists so a direct call would be visible instead of silently doing nothing. */
esp_gsp_err_t esp_gsp_goto_scene(esp_gsp_handle_t ui, uint16_t scene_id,
                                 esp_gsp_transition_t transition)
{
    CHECK(ui == UI && scene_id < APP_PANEL_SCENE_COUNT && transition == ESP_GSP_SLIDE_LEFT);
    gsp.goto_calls++;
    return ESP_GSP_OK;
}

/* No test reaches a QR code: the status snapshot stays empty, so no network is usable
 * and the panel never asks for an image. A call here means the test setup drifted. */
esp_gsp_err_t esp_gsp_set_image_ex(esp_gsp_handle_t ui, uint16_t bind, const void *data, size_t size,
                                   const esp_gsp_image_options_t *options)
{
    (void)ui;
    (void)bind;
    (void)data;
    (void)size;
    (void)options;
    CHECK(!"unexpected QR image in the chrome tests");
    return ESP_GSP_ERR_TIMEOUT;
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
    CHECK(ui == UI && timer == &gsp.tick && gsp.tick);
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
    return ESP_GSP_OK;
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
    int goto_calls;
    int last_goto;
} device;

static uint8_t ring[1 << 20];
static app_record_handle_t record;
static app_panel_handle_t panel;

static void port_status(void *ctx, app_panel_status_t *out)
{
    (void)ctx;
    (void)out; /* The panel zeroes the snapshot; nothing here is interesting. */
}

static esp_err_t port_send(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    (void)data;
    (void)len;
    return ESP_OK;
}

static esp_err_t port_apply(void *ctx, const app_uart_settings_t *settings)
{
    (void)ctx;
    (void)settings;
    return ESP_OK;
}

static esp_err_t port_send_break(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static void port_retry_wifi(void *ctx)
{
    (void)ctx;
}

static void port_use_own_network(void *ctx)
{
    (void)ctx;
}

static esp_err_t port_qr(void *ctx, const char *text, uint8_t *modules, size_t cap, int *size)
{
    (void)ctx;
    (void)text;
    (void)modules;
    (void)cap;
    (void)size;
    return ESP_ERR_INVALID_STATE; /* Never reached: no network is usable. */
}

static esp_err_t port_scene_goto(void *ctx, int scene)
{
    (void)ctx;
    CHECK(scene >= 0 && scene < APP_PANEL_SCENE_COUNT);
    device.goto_calls++;
    device.last_goto = scene;
    change_scene(scene); /* The owner picks the transition and commits the change. */
    return ESP_OK;
}

static void port_scene_changed(void *ctx, int scene)
{
    (void)ctx;
    (void)scene;
}

static esp_err_t port_stop_tool(void *ctx, int tool)
{
    (void)ctx;
    (void)tool;
    return ESP_ERR_INVALID_STATE;
}

/* The I2C ports: create demands them, but no chrome test touches the I2C scene. */
static esp_err_t port_i2c_start(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_i2c_stop(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_i2c_scan_request(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_i2c_set_rate(void *ctx, uint32_t hz)
{
    (void)ctx;
    (void)hz;
    return ESP_OK;
}

static esp_err_t port_i2c_transfer(void *ctx, app_i2c_transfer_t *request)
{
    (void)ctx;
    (void)request;
    return ESP_OK;
}

/* The SPI ports: create demands them, but no chrome test touches the SPI scene. */
static esp_err_t port_spi_start(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_spi_stop(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_spi_jedec(void *ctx, uint8_t id[3])
{
    (void)ctx;
    (void)id;
    return ESP_OK;
}

static esp_err_t port_spi_set_clock(void *ctx, uint32_t hz)
{
    (void)ctx;
    (void)hz;
    return ESP_OK;
}

static esp_err_t port_spi_read(void *ctx, uint32_t addr, uint8_t *out, size_t cap, size_t *len)
{
    (void)ctx;
    (void)addr;
    (void)out;
    (void)cap;
    (void)len;
    return ESP_OK;
}

static esp_err_t port_spi_program(void *ctx, uint32_t addr, const uint8_t *data, size_t len)
{
    (void)ctx;
    (void)addr;
    (void)data;
    (void)len;
    return ESP_OK;
}

static esp_err_t port_spi_erase_sector(void *ctx, uint32_t addr)
{
    (void)ctx;
    (void)addr;
    return ESP_OK;
}

static esp_err_t port_spi_erase_chip(void *ctx, bool confirmed)
{
    (void)ctx;
    (void)confirmed;
    return ESP_OK;
}

static esp_err_t port_adc_start(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_adc_stop(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_adc_set_rate(void *ctx, uint32_t hz)
{
    (void)ctx;
    (void)hz;
    return ESP_OK;
}

static esp_err_t port_adc_set_averaging(void *ctx, uint8_t n)
{
    (void)ctx;
    (void)n;
    return ESP_OK;
}

static esp_err_t port_adc_set_channel_enabled(void *ctx, uint8_t ch, bool on)
{
    (void)ctx;
    (void)ch;
    (void)on;
    return ESP_OK;
}

static esp_err_t port_adc_set_hold(void *ctx, uint8_t ch, bool on)
{
    (void)ctx;
    (void)ch;
    (void)on;
    return ESP_OK;
}

static esp_err_t port_adc_capture_arm(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_adc_capture_stop(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

/* The chrome tests never press the signal scene's keys; the ports only have to
 * exist so app_panel_create()'s validation passes. */
static esp_err_t port_signal_start(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_signal_stop(void *ctx)
{
    (void)ctx;
    return ESP_OK;
}

static esp_err_t port_signal_set_mode(void *ctx, app_sig_mode_t mode)
{
    (void)ctx;
    (void)mode;
    return ESP_OK;
}

static esp_err_t port_signal_pwm_set(void *ctx, uint32_t freq_hz, uint32_t duty_millipct)
{
    (void)ctx;
    (void)freq_hz;
    (void)duty_millipct;
    return ESP_OK;
}

static void start(void)
{
    memset(&gsp, 0, sizeof(gsp));
    memset(&device, 0, sizeof(device));
    const app_record_config_t config = { .buffer = ring, .capacity = sizeof(ring) };
    CHECK(app_record_create(&config, &record) == ESP_OK);
    const app_panel_ports_t ports = {
        .ctx = &device, .record = record, .status = port_status, .send = port_send,
        .apply = port_apply, .send_break = port_send_break, .retry_wifi = port_retry_wifi,
        .use_own_network = port_use_own_network, .qr = port_qr, .scene_goto = port_scene_goto,
        .scene_changed = port_scene_changed, .stop_tool = port_stop_tool,
        .i2c_start = port_i2c_start, .i2c_stop = port_i2c_stop,
        .i2c_scan_request = port_i2c_scan_request, .i2c_set_rate = port_i2c_set_rate,
        .i2c_transfer = port_i2c_transfer,
        .spi_start = port_spi_start, .spi_stop = port_spi_stop, .spi_jedec = port_spi_jedec,
        .spi_set_clock = port_spi_set_clock, .spi_read = port_spi_read,
        .spi_program = port_spi_program, .spi_erase_sector = port_spi_erase_sector,
        .spi_erase_chip = port_spi_erase_chip,
        .adc_start = port_adc_start, .adc_stop = port_adc_stop,
        .adc_set_rate = port_adc_set_rate, .adc_set_averaging = port_adc_set_averaging,
        .adc_set_channel_enabled = port_adc_set_channel_enabled,
        .adc_set_hold = port_adc_set_hold,
        .adc_capture_arm = port_adc_capture_arm, .adc_capture_stop = port_adc_capture_stop,
        .signal_start = port_signal_start, .signal_stop = port_signal_stop,
        .signal_set_mode = port_signal_set_mode, .signal_pwm_set = port_signal_pwm_set,
    };
    CHECK(app_panel_create(UI, &ports, &panel) == ESP_GSP_OK);
}

static void stop(void)
{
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

/* ---- The panel wiring ---- */

static void test_boot_shows_the_strip_and_hides_the_keys(void)
{
    start();
    /* Start from the opposite values, so a passing assert proves the first tick sent
     * the boot state instead of inheriting it. */
    gsp.visible[GSP_UART_BIND_STRIP] = false;
    gsp.visible[GSP_UART_BIND_SOFTKEYS] = true;
    ticks(1);
    CHECK(VISIBLE(GSP_UART_BIND_STRIP));   /* R12: the strip is visible on boot. */
    CHECK(!VISIBLE(GSP_UART_BIND_SOFTKEYS));
    const int updates = gsp.visible_updates;
    ticks(3 * (500 / TICK_MS)); /* The state is stable: nothing more is sent. */
    CHECK(gsp.visible_updates == updates);
    stop();
}

static void test_short_press_shows_the_keys_and_hides_the_strip(void)
{
    start();
    ticks(1);
    CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
    ticks(1);
    CHECK(!VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(VISIBLE(GSP_UART_BIND_SOFTKEYS));
    CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
    ticks(1);
    CHECK(VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(!VISIBLE(GSP_UART_BIND_SOFTKEYS));
    stop();
}

static void test_repeated_toggle_stays_between_two_states(void)
{
    start();
    ticks(1);
    for (int i = 0; i < 6; i++) {
        CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
        ticks(1);
        const bool strip = VISIBLE(GSP_UART_BIND_STRIP);
        const bool keys = VISIBLE(GSP_UART_BIND_SOFTKEYS);
        /* Exactly one of the two confirmed states: never both, never neither. */
        CHECK(strip != keys);
    }
    stop();
}

static void test_posted_event_waits_for_the_ui_loop(void)
{
    start();
    ticks(1);
    /* The button task posts between ticks: nothing moves until the UI loop runs. */
    CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
    CHECK(VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(!VISIBLE(GSP_UART_BIND_SOFTKEYS));
    ticks(1);
    CHECK(!VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(VISIBLE(GSP_UART_BIND_SOFTKEYS));
    stop();
}

static void test_long_press_goes_to_the_uart_scene(void)
{
    start();
    ticks(1);
    change_scene(APP_PANEL_SCENE_SYSTEM);
    device.goto_calls = 0;
    CHECK(app_panel_post_button(panel, APP_CHROME_UART_HOME) == ESP_GSP_OK);
    ticks(1);
    CHECK(device.goto_calls == 1 && device.last_goto == APP_PANEL_SCENE_UART);
    CHECK(gsp.goto_calls == 0); /* The panel went through the port, not behind it. */
    /* The long press never changes the chrome state: the boot state still shows. */
    CHECK(VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(!VISIBLE(GSP_UART_BIND_SOFTKEYS));
    stop();
}

static void test_long_press_in_keys_state_keeps_the_keys(void)
{
    start();
    ticks(1);
    CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
    ticks(1);
    CHECK(!VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(VISIBLE(GSP_UART_BIND_SOFTKEYS));
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(app_panel_post_button(panel, APP_CHROME_UART_HOME) == ESP_GSP_OK);
    ticks(1);
    CHECK(device.last_goto == APP_PANEL_SCENE_UART);
    /* Back on the UART scene, still in the keys state. */
    CHECK(!VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(VISIBLE(GSP_UART_BIND_SOFTKEYS));
    stop();
}

static void test_scene_changes_keep_the_chrome_state(void)
{
    start();
    ticks(1);
    CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
    ticks(1);
    change_scene(APP_PANEL_SCENE_SYSTEM);
    CHECK(!VISIBLE(GSP_SYSTEM_BIND_STRIP)); /* The strip hides in the keys state too. */
    change_scene(APP_PANEL_SCENE_UART);
    CHECK(!VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(VISIBLE(GSP_UART_BIND_SOFTKEYS));
    stop();
}

static void test_post_button_refuses_what_it_cannot_apply(void)
{
    start();
    ticks(1);
    CHECK(app_panel_post_button(NULL, APP_CHROME_TOGGLE) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(app_panel_post_button(panel, APP_CHROME_NONE) == ESP_GSP_ERR_INVALID_ARG);
    CHECK(VISIBLE(GSP_UART_BIND_STRIP)); /* A refused post changes nothing. */
    stop();
}

static void test_queue_full_refuses_instead_of_blocking(void)
{
    start();
    ticks(1);
    /* The ring holds BUTTON_SLOTS events; a further one is refused, never blocked on,
     * so the button task always returns promptly. */
    for (int i = 0; i < BUTTON_SLOTS; i++) {
        CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_OK);
    }
    CHECK(app_panel_post_button(panel, APP_CHROME_TOGGLE) == ESP_GSP_ERR_INVALID_STATE);
    ticks(1); /* The UI loop drains all four: two flips land back where they started. */
    CHECK(VISIBLE(GSP_UART_BIND_STRIP));
    CHECK(!VISIBLE(GSP_UART_BIND_SOFTKEYS));
    stop();
}

int main(void)
{
    RUN_TEST(test_map_short_press_toggles_chrome);
    RUN_TEST(test_map_long_press_goes_uart_home);
    RUN_TEST(test_map_double_press_is_unused);
    RUN_TEST(test_map_other_events_do_nothing);
    RUN_TEST(test_toggle_flips_between_the_two_states);
    RUN_TEST(test_toggle_never_leaves_the_two_states);
    RUN_TEST(test_uart_home_never_changes_the_chrome_state);
    RUN_TEST(test_boot_state_is_strip);
    RUN_TEST(test_boot_shows_the_strip_and_hides_the_keys);
    RUN_TEST(test_short_press_shows_the_keys_and_hides_the_strip);
    RUN_TEST(test_repeated_toggle_stays_between_two_states);
    RUN_TEST(test_posted_event_waits_for_the_ui_loop);
    RUN_TEST(test_long_press_goes_to_the_uart_scene);
    RUN_TEST(test_long_press_in_keys_state_keeps_the_keys);
    RUN_TEST(test_scene_changes_keep_the_chrome_state);
    RUN_TEST(test_post_button_refuses_what_it_cannot_apply);
    RUN_TEST(test_queue_full_refuses_instead_of_blocking);
    printf("ALL TESTS PASSED\n");
    return EXIT_SUCCESS;
}