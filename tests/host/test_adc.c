// SPDX-License-Identifier: Apache-2.0
/* The ADC tool's service on the host: app_adc.c runs against a fake esp_adc (oneshot +
 * continuous DMA + cali, all faked here), the real app_record ring and the real pin
 * grants. It pins the capture path end to end — a finished window must reach the record as
 * header+plane entries plus one event — and the two pin/calibration rules the dispatch
 * calls out: an ADC start against a running SPI succeeds degraded (R15), and arming a
 * capture without the pins or without PSRAM fails loudly rather than silently. */
#include <string.h>

#include "app_adc.h"
#include "app_pins.h"
#include "app_record.h"
#include "idf_shim.h"
#include "test_util.h"

/* --- The fake esp_adc driver --- */

struct idf_adc_oneshot {
    int magic;
};
struct idf_adc_continuous {
    int magic;
    bool started;
};

static struct idf_adc_oneshot s_oneshot[2]; /* One per adc_unit_t. */
static struct idf_adc_continuous s_continuous;

/* The scripted DMA stream: frame-major 22-bit words, low 17 bits the sample. The capture
 * test loads it; adc_continuous_read() serves it from s_script_pos onward. */
static uint32_t s_script[64];
static size_t s_script_len;
static size_t s_script_pos;

/* The last continuous config, so a test can assert the conv_mode/pattern choice. */
static adc_continuous_config_t s_last_config;
static adc_digi_pattern_config_t s_last_patterns[APP_ADC_CHANNEL_COUNT];

esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *cfg,
                               adc_oneshot_unit_handle_t *out)
{
    CHECK(cfg != NULL && out != NULL);
    CHECK(cfg->unit_id == ADC_UNIT_1 || cfg->unit_id == ADC_UNIT_2);
    *out = &s_oneshot[cfg->unit_id];
    return ESP_OK;
}

esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t handle, adc_channel_t channel,
                                     const adc_oneshot_chan_cfg_t *cfg)
{
    (void)channel;
    CHECK(handle != NULL && cfg != NULL);
    CHECK(cfg->atten == ADC_ATTEN_DB_0); /* The S31 has one attenuation; the service uses it. */
    return ESP_OK;
}

esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t handle, adc_channel_t channel, int *out_raw)
{
    (void)channel;
    CHECK(handle != NULL && out_raw != NULL);
    *out_raw = 1000; /* The live path is exercised on the device/sim, not here. */
    return ESP_OK;
}

esp_err_t adc_oneshot_del_unit(adc_oneshot_unit_handle_t handle)
{
    CHECK(handle != NULL);
    return ESP_OK;
}

esp_err_t adc_oneshot_io_to_channel(int gpio, adc_unit_t *unit, adc_channel_t *channel)
{
    switch (gpio) {
    case 46: *unit = ADC_UNIT_1; *channel = 4; break;
    case 47: *unit = ADC_UNIT_1; *channel = 5; break;
    case 48: *unit = ADC_UNIT_1; *channel = 6; break;
    case 53: *unit = ADC_UNIT_2; *channel = 3; break; /* ADC2: the Wi-Fi-interfering pin. */
    default: return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t adc_continuous_new_handle(const adc_continuous_handle_cfg_t *cfg,
                                    adc_continuous_handle_t *out)
{
    CHECK(cfg != NULL && out != NULL);
    CHECK(cfg->max_store_buf_size > 0);
    CHECK(cfg->conv_frame_size % SOC_ADC_DIGI_DATA_BYTES_PER_CONV == 0);
    *out = &s_continuous;
    return ESP_OK;
}

esp_err_t adc_continuous_config(adc_continuous_handle_t handle,
                                const adc_continuous_config_t *cfg)
{
    CHECK(handle == &s_continuous && cfg != NULL);
    CHECK(cfg->pattern_num >= 1 && cfg->pattern_num <= APP_ADC_CHANNEL_COUNT);
    CHECK(cfg->sample_freq_hz > 0);
    s_last_config = *cfg;
    for (uint32_t i = 0; i < cfg->pattern_num; i++) {
        s_last_patterns[i] = cfg->adc_pattern[i];
    }
    return ESP_OK;
}

esp_err_t adc_continuous_start(adc_continuous_handle_t handle)
{
    CHECK(handle == &s_continuous);
    s_continuous.started = true;
    return ESP_OK;
}

esp_err_t adc_continuous_read(adc_continuous_handle_t handle, uint8_t *buf, uint32_t length_max,
                              uint32_t *out_length, uint32_t timeout_ms)
{
    (void)timeout_ms;
    CHECK(handle == &s_continuous && buf != NULL && out_length != NULL);
    const size_t available = s_script_len - s_script_pos;
    size_t words = length_max / sizeof(uint32_t);
    if (words > available) {
        words = available;
    }
    for (size_t i = 0; i < words; i++) {
        memcpy(buf + i * sizeof(uint32_t), &s_script[s_script_pos + i], sizeof(uint32_t));
    }
    s_script_pos += words;
    *out_length = (uint32_t)(words * sizeof(uint32_t));
    return ESP_OK;
}

esp_err_t adc_continuous_stop(adc_continuous_handle_t handle)
{
    CHECK(handle == &s_continuous);
    s_continuous.started = false;
    return ESP_OK;
}

esp_err_t adc_continuous_deinit(adc_continuous_handle_t handle)
{
    CHECK(handle == &s_continuous);
    return ESP_OK;
}

esp_err_t adc_cali_check_scheme(adc_cali_scheme_ver_t *mask)
{
    CHECK(mask != NULL);
    *mask = 0; /* The ESP32-S31 ships no calibration scheme. */
    return ESP_OK;
}

esp_err_t adc_cali_raw_to_voltage(adc_cali_handle_t handle, int raw, int *out_mv)
{
    (void)handle;
    (void)raw;
    (void)out_mv;
    return ESP_ERR_NOT_SUPPORTED; /* Never reached: calibrated stays false on this target. */
}

/* --- The record ring and the tests --- */

static uint8_t s_ring[8192];
static app_record_handle_t s_record;
static uint64_t s_cursor;

/* R15: with SPI running on {55,53,19,48}, the ADC's optional pins 48/53 are held, but
 * that is a degraded start, not a conflict: app_adc_start() must succeed and the grant
 * must carry only the required {46,47}. */
static void test_degraded_start_against_spi(void)
{
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, NULL, 0, NULL) == APP_PINS_START_OK);
    CHECK(app_adc_start() == ESP_OK);

    app_pins_grant_t grants[APP_PIN_TOOL_COUNT];
    const size_t n = app_pins_snapshot(grants, APP_PIN_TOOL_COUNT);
    CHECK(n == APP_PIN_TOOL_COUNT);
    const app_pins_grant_t *adc = &grants[APP_PIN_TOOL_ADC];
    CHECK(adc->running);
    CHECK(adc->degraded); /* 48/53 are held by SPI. */
    CHECK(adc->npins == 2 && adc->pins[0] == 46 && adc->pins[1] == 47);

    /* Only the granted required channels are active; the optional ones are not. */
    app_adc_state_t st;
    app_adc_snapshot(&st);
    CHECK(st.ch[0].active && st.ch[1].active);
    CHECK(!st.ch[2].active && !st.ch[3].active);
    CHECK(!st.calibrated); /* No scheme on this target; readings use the documented model. */
}

/* The raw-to-millivolt model the driver converts with (review B2). The pinned IDF
 * documents the S31 input range as -2 V..+2 V, the 0 V mid-scale code as 2196 and the
 * full-scale weighted sum as 4393 (esp_adc adc_oneshot.h / adc_continuous.h notes; S31
 * test app test_common_adc.h ADC_TEST_LOW_VAL 2196 / ADC_TEST_HIGH_VAL 4393;
 * hal/adc_types.h), and even SAR channels are N-side with polarity-inverted raw data
 * (test_common_adc.c: high -> 0, low -> 2196) -- which for this tool's pins means
 * logical ch0 (GPIO46 -> ADC1_CH4) and ch2 (GPIO48 -> ADC1_CH6). These rows pin the
 * conversion to that documented model; Task 11 replaces it if the silicon disagrees. */
static void test_documented_conversion_model(void)
{
    /* P-side (odd SAR channel, e.g. GPIO47 -> ADC1_CH5). */
    CHECK(app_adc_raw_to_mv(2196, false) == 0);     /* 0 V lands on the mid-scale code. */
    CHECK(app_adc_raw_to_mv(2197, false) == 0);
    CHECK(app_adc_raw_to_mv(4393, false) == 2000);  /* Full scale maps to +2 V. */
    CHECK(app_adc_raw_to_mv(0, false) == -2000);    /* Raw 0 maps to -2 V. */
    CHECK(app_adc_raw_to_mv(2048, false) == -135);  /* trunc((2*2048-4393)*2000/4393). */
    CHECK(app_adc_raw_to_mv(90000, false) == 2000); /* Clamped at the documented range. */
    CHECK(app_adc_raw_to_mv(-5, false) == -2000);
    /* N-side (even SAR channel, e.g. GPIO46 -> ADC1_CH4): the raw data is inverted,
     * so raw 0 is the +2 V end (the test app's high level) and 4393 the -2 V end. */
    CHECK(app_adc_raw_to_mv(2196, true) == 0);
    CHECK(app_adc_raw_to_mv(0, true) == 2000);
    CHECK(app_adc_raw_to_mv(4393, true) == -2000);
    CHECK(app_adc_raw_to_mv(2048, true) == 135);    /* The inversion flips the sign. */
    CHECK(app_adc_raw_to_mv(90000, true) == -2000);
    /* The two polarities are exact negations of each other across the range. */
    for (int raw = 0; raw <= 4393; raw++) {
        CHECK(app_adc_raw_to_mv(raw, false) == -app_adc_raw_to_mv(raw, true));
    }
}

/* A finished capture must reach the record as one header+plane entry (channel-major, the
 * layout app_record_render_csv expects) plus a single "capture done" event. */
static void test_capture_done_records(void)
{
    /* Two channels; a rising trigger on plane 0 at 150, pre 2 / post 3. Plane 0 ramps
     * through 150 at frame 5, so the window is frames 3..8 (six frames). */
    static const uint16_t ch0[9] = {100, 110, 120, 130, 140, 200, 210, 220, 230};
    static const uint16_t ch1[9] = {10, 20, 30, 40, 50, 60, 70, 80, 90};
    s_script_len = 0;
    s_script_pos = 0;
    for (size_t i = 0; i < 9; i++) { /* Frame-major words: ch0 then ch1 per frame. */
        s_script[s_script_len++] = ch0[i];
        s_script[s_script_len++] = ch1[i];
    }

    const app_adc_trigger_t trig = {.channel = 0, .level = 150, .edge = 0, .pre = 2, .post = 3};
    CHECK(app_adc_capture_arm(&trig) == ESP_OK);
    CHECK(s_last_config.pattern_num == 2);
    CHECK(s_last_config.conv_mode == ADC_CONV_SINGLE_UNIT_1); /* Both active channels are SAR1. */
    CHECK(s_continuous.started);

    idf_run_task("app_adc_cap"); /* Runs the DMA loop to DONE, records, then blocks. */

    static uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    app_record_entry_t entry;
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_OK);
    CHECK(entry.source == APP_RECORD_SRC_ADC);
    CHECK(entry.kind == APP_RECORD_KIND_IN);
    CHECK(entry.len == 8 + 6 * 2 * 2); /* header + six frames of two u16 channels. */
    /* The 8-byte header: rate 10000 LE, 2 channels, rising, level 150 LE. */
    CHECK(buf[0] == 0x10 && buf[1] == 0x27 && buf[2] == 0x00 && buf[3] == 0x00);
    CHECK(buf[4] == 2 && buf[5] == 0 && buf[6] == 0x96 && buf[7] == 0x00);
    /* Channel-major planes of the window frames 3..8. */
    static const uint8_t want[6 * 2 * 2] = {
        130, 0, 140, 0, 200, 0, 210, 0, 220, 0, 230, 0, /* plane 0: ch0 frames 3..8 */
        40, 0, 50, 0, 60, 0, 70, 0, 80, 0, 90, 0,       /* plane 1: ch1 frames 3..8 */
    };
    CHECK(memcmp(buf + 8, want, sizeof(want)) == 0);
    /* The finished window stays readable through the service — the web stream's
     * source: header first, then the planes exactly as recorded, then NOT_FOUND;
     * a restart rewinds so the window can be streamed again. */
    static uint8_t stream[8 + 6 * 2 * 2];
    size_t n = 0;
    CHECK(app_adc_capture_read(stream, sizeof(stream), &n) == ESP_OK);
    CHECK(n == sizeof(stream));
    CHECK(memcmp(stream, buf, sizeof(stream)) == 0);
    CHECK(app_adc_capture_read(stream, sizeof(stream), &n) == ESP_ERR_NOT_FOUND);
    CHECK(app_adc_capture_restart() == ESP_OK);
    CHECK(app_adc_capture_read(stream, sizeof(stream), &n) == ESP_OK);
    CHECK(n == sizeof(stream));
    CHECK(memcmp(stream, buf, sizeof(stream)) == 0);
    s_cursor = entry.next;

    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_OK);
    CHECK(entry.source == APP_RECORD_SRC_ADC);
    CHECK(entry.kind == APP_RECORD_KIND_EVENT);
    static const char want_event[] = "capture done 6 samples";
    CHECK(entry.len == sizeof(want_event) - 1);
    CHECK(memcmp(buf, want_event, entry.len) == 0);
    s_cursor = entry.next;

    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_ERR_NOT_FOUND);
}

/* Arming without the pins (the tool never started) is a loud state error, never a silent
 * no-op or a zero-length capture. */
static void test_arm_without_pins_is_invalid_state(void)
{
    const app_adc_trigger_t trig = {.channel = 0, .level = 150, .edge = 0, .pre = 2, .post = 3};
    CHECK(app_adc_capture_arm(&trig) == ESP_ERR_INVALID_STATE);
}

/* The capture window is reserved in PSRAM at arm time; when that reservation fails the arm
 * reports ESP_ERR_NO_MEM and leaves nothing armed. */
static void test_arm_no_mem(void)
{
    const app_adc_trigger_t trig = {.channel = 0, .level = 150, .edge = 0, .pre = 2, .post = 3};
    idf_heap_caps_fail = true;
    CHECK(app_adc_capture_arm(&trig) == ESP_ERR_NO_MEM);
    idf_heap_caps_fail = false;
    /* The failure left no capture behind: a normal arm still works afterwards. */
    CHECK(app_adc_capture_arm(&trig) == ESP_OK);
    app_adc_capture_stop();
    idf_run_task("app_adc_cap"); /* Drain the armed capture so the task blocks again. */
}

int main(void)
{
    const app_record_config_t config = { .buffer = s_ring, .capacity = sizeof(s_ring) };
    CHECK(app_record_create(&config, &s_record) == ESP_OK);
    CHECK(app_adc_setup(s_record) == ESP_OK);

    RUN_TEST(test_arm_without_pins_is_invalid_state); /* Before any start. */
    RUN_TEST(test_degraded_start_against_spi);
    RUN_TEST(test_documented_conversion_model);
    RUN_TEST(test_capture_done_records);
    RUN_TEST(test_arm_no_mem);

    CHECK(app_adc_stop() == ESP_OK);
    return 0;
}
