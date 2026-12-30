// SPDX-License-Identifier: Apache-2.0
/* Composition root: creates the services and connects them. Recording comes first,
 * and no failure that is reported to this file stops it. iris_ota_support_start() restarts
 * the device on some errors instead of reporting them. */
#include <stdbool.h>
#include <string.h>

#include "app_adc.h"
#include "app_adc_web.h"
#include "app_auth.h"
#include "app_display.h"
#include "app_i2c.h"
#include "app_i2c_web.h"
#include "app_net.h"
#include "app_panel.h"
#include "app_pins.h"
#include "app_record.h"
#include "app_signal.h"
#include "app_signal_web.h"
#include "app_spi.h"
#include "app_spi_web.h"
#include "app_uart.h"
#include "app_web.h"
#include "bootloader_random.h"
#include "bsp/button.h"
#include "esp_heap_caps.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "nvs_flash.h"
#include "panel_ports.h"
#include "ui_bundle.h"

#define RECORD_SIZE          (4 * 1024 * 1024)
#define RECORD_SIZE_FALLBACK (2 * 1024 * 1024)

static const char *TAG = "bench_companion";

/* Everything here lives until reboot. */
static struct {
    StaticSemaphore_t record_lock;
    StaticSemaphore_t auth_lock;
    app_record_handle_t record;     /* NULL if unavailable, as are the others. */
    app_auth_handle_t auth;
    esp_gsp_handle_t ui;
    app_panel_handle_t panel;
} application;

static void take_mutex(void *mutex)
{
    (void)xSemaphoreTake(mutex, portMAX_DELAY);
}

static void give_mutex(void *mutex)
{
    (void)xSemaphoreGive(mutex);
}

/* Logs a failed step; startup goes on with whatever does not need it. */
static bool succeeded(esp_err_t err, const char *step)
{
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", step, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static esp_err_t create_record(void)
{
    size_t size = RECORD_SIZE;
    uint8_t *buffer = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) {
        size = RECORD_SIZE_FALLBACK;
        buffer = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!buffer) {
        return ESP_ERR_NO_MEM;
    }
    const app_record_config_t config = {
        .buffer = buffer,
        .capacity = size,
        .lock = take_mutex,
        .unlock = give_mutex,
        .lock_ctx = xSemaphoreCreateMutexStatic(&application.record_lock),
    };
    const esp_err_t err = app_record_create(&config, &application.record);
    if (err != ESP_OK) {
        heap_caps_free(buffer);
        return err;
    }
    ESP_LOGI(TAG, "recording into %u KiB", (unsigned)(size / 1024));
    return ESP_OK;
}

static void start_recording(void)
{
    if (!succeeded(create_record(), "record") ||
            succeeded(app_uart_start(application.record), "serial port")) {
        return;
    }
    /* Otherwise the screen and the page would look like a silent target. */
    static const char text[] = "serial port failed to start: nothing is received";
    (void)app_record_append(application.record, APP_RECORD_SRC_SYSTEM, APP_RECORD_KIND_EVENT,
                            esp_timer_get_time(), text, strlen(text));
}

static esp_err_t create_auth(void)
{
    /* The PIN must not depend on Wi-Fi being up. On the ESP32-S31 this call only enables
     * the hardware generator, as startup code already does. ESP-IDF's general advice to
     * call bootloader_random_disable() afterwards must not be followed: on this chip that
     * switches the generator off, and session tokens and Wi-Fi need it later. */
    bootloader_random_enable();
    const app_auth_config_t config = {
        .random = esp_fill_random,
        .lock = take_mutex,
        .unlock = give_mutex,
        .lock_ctx = xSemaphoreCreateMutexStatic(&application.auth_lock),
    };
    return app_auth_create(&config, &application.auth);
}

/* The measurement tools the page may run. The server grants their pins before
 * start and releases them before stop; the tool table must outlive the server. */
static const app_web_tool_t web_tools[] = {
    {
        .name = "i2c", .start = app_i2c_web_start, .stop = app_i2c_web_stop,
        .op = app_i2c_web_op, .ctx = NULL
    },
    {
        .name = "spi", .start = app_spi_web_start, .stop = app_spi_web_stop,
        .op = app_spi_web_op, .ctx = NULL
    },
    /* The ADC streams a finished capture to the viewer that asked for it; pump is
     * its streaming hook (see the app_web README, "Tool streaming"). */
    {
        .name = "adc", .start = app_adc_web_start, .stop = app_adc_web_stop,
        .op = app_adc_web_op, .pump = app_adc_web_pump, .ctx = NULL
    },
    /* The signal tool streams nothing: a PWM output is silent and the frequency
     * readout is polled with the freq_read command, so it has no pump. */
    {
        .name = "pwm", .start = app_signal_web_start, .stop = app_signal_web_stop,
        .op = app_signal_web_op, .ctx = NULL
    },
};

static void start_web(void)
{
    /* app_net initializes the network stack on its own task, which may not have run when
     * the web server opens its first socket. Without the stack that would crash. */
    if (!succeeded(esp_netif_init(), "network stack") || !succeeded(app_net_start(), "network")) {
        return;
    }
    const app_web_config_t config = {
        .record = application.record,
        .auth = application.auth,
        .tools = web_tools,
        .ntools = sizeof(web_tools) / sizeof(web_tools[0]),
    };
    (void)succeeded(app_web_start(&config), "web server");
}

static void start_screen(void)
{
    esp_gsp_config_t scene;
    esp_gsp_esp_lcd_config_t display;
    if (!succeeded(ui_bundle_open(&scene), "screen contents") ||
            !succeeded(app_display_init(&display), "display")) {
        return;
    }
    /* GSP's decode task is the last pipeline stack still allocated from internal RAM
     * (the render stack already prefers PSRAM). Move it too, returning ~4 KiB of the
     * internal DMA heap that Wi-Fi's static buffers need. */
    (void)esp_gsp_config_set(&scene, ESP_GSP_FIELD_DECODE_TASK_STACK_PSRAM, 1);
    /* The mirror has to exist before the first frame. The screen works without it. */
    const bool mirrored = succeeded(iris_screen_mirror_init(), "screen mirror");
    const esp_err_t ui_err = esp_gsp_esp_lcd_start(&scene, &display, &application.ui);
    if (!succeeded(ui_err, "user interface")) {
        return;
    }
    if (mirrored) {
        (void)succeeded(iris_screen_mirror_attach(application.ui), "screen mirror");
    }
    app_panel_ports_t ports;
    if (!succeeded(panel_ports_create(application.ui, application.record, application.auth,
                                      &ports),
                   "screen connections")) {
        return;
    }
    const esp_gsp_err_t err = app_panel_create(application.ui, &ports, &application.panel);
    if (err != ESP_GSP_OK) {
        ESP_LOGE(TAG, "screen controller failed: %d", (int)err);
    }
}

/* The portable module mirrors the iot_button events; these asserts keep the mirror
 * honest if the component ever renumbers them. */
_Static_assert(APP_CHROME_SHORT_PRESS == BUTTON_SINGLE_CLICK, "iot_button event drift");
_Static_assert(APP_CHROME_DOUBLE_PRESS == BUTTON_DOUBLE_CLICK, "iot_button event drift");
_Static_assert(APP_CHROME_LONG_PRESS == BUTTON_LONG_PRESS_START, "iot_button event drift");

/* The AI button's app-runtime role: a short press toggles the chrome, a long press goes
 * to the UART scene. Double press stays unused, and the boot-time Vibe Mode role is
 * owned by the retained firmware before this app runs. The post returns promptly; the
 * panel applies the event on its next UI-loop tick. */
static void ai_button_cb(void *button_handle, void *user_data)
{
    (void)user_data;
    const app_chrome_event_t event = app_panel_chrome_map(iot_button_get_event(button_handle));
    if (event != APP_CHROME_NONE && application.panel != NULL) {
        (void)app_panel_post_button(application.panel, event);
    }
}

static void start_ai_button(void)
{
    button_handle_t buttons[BSP_BUTTON_NUM] = { 0 };
    int count = 0;
    if (!succeeded(bsp_iot_button_create(buttons, &count, BSP_BUTTON_NUM), "AI button")) {
        return;
    }
    if (!succeeded(iot_button_register_cb(buttons[BSP_BUTTON_AI], BUTTON_SINGLE_CLICK, NULL,
                                          ai_button_cb, NULL),
                   "AI short press")) {
        return;
    }
    (void)succeeded(iot_button_register_cb(buttons[BSP_BUTTON_AI], BUTTON_LONG_PRESS_START, NULL,
                                           ai_button_cb, NULL),
                    "AI long press");
}

/* The arbiter's changed callback: wakes every web viewer so the next status
 * shows a pin change at once (the app_web README pins this contract). The
 * viewers compare their snapshots within about 10 ms anyway; this only makes
 * the broadcast immediate. */
static void pins_changed(void *ctx)
{
    (void)ctx;
    app_web_pins_changed();
}

void app_main(void)
{
    /* First, as the app_web README's usage asks: the arbiter state is valid
     * from static initialization (UART holds {10,11}, every other tool idle),
     * so this only installs the callback and resets nothing. */
    (void)succeeded(app_pins_create(pins_changed, NULL), "pin arbiter");
    (void)succeeded(esp_iris_boot_probe(), "boot probe");
    /* Without NVS the defaults apply and nothing is saved. It is never erased here. */
    (void)succeeded(nvs_flash_init(), "settings storage");
    start_recording();
    /* The I2C instrument borrows the record (or nothing, if it failed) and lives
     * until reboot; its scan worker task starts here. */
    (void)succeeded(app_i2c_setup(application.record), "i2c");
    /* The SPI flash instrument likewise borrows the record; it runs fully on the
     * caller's task, so there is no worker task to start. */
    (void)succeeded(app_spi_setup(application.record), "spi");
    /* The ADC voltmeter borrows the record for its capture entries and starts its
     * capture and live-sampler tasks here; it owns no pins until something starts
     * it (the panel scene or the web tool). */
    (void)succeeded(app_adc_setup(application.record), "adc");
    /* The signal tool borrows the record for its output start/stop markers; it
     * owns no pins until the panel scene or the web tool starts it. */
    (void)succeeded(app_signal_setup(application.record), "signal");
    iris_ota_support_start(); /* From here on Vibe Mode can be entered. */
    (void)succeeded(create_auth(), "PIN");
    /* The screen comes up before the network on purpose. Wi-Fi driver init allocates
     * its DMA buffers on app_net's task; the display pipeline needs the same internal
     * DMA-capable heap for its first frame. Running the two together left that frame
     * short of memory (ESP_ERR_NO_MEM on hardware, 2026-12-30), so the screen wins
     * the boot race and the web interface simply appears a moment later. */
    start_screen();
    start_web();
    start_ai_button();
    ESP_LOGI(TAG, "started; free memory: %u KiB internal, %u KiB PSRAM",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}
