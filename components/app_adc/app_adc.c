// SPDX-License-Identifier: Apache-2.0
/* The ADC voltmeter tool: the on-chip SAR as a live multi-channel voltmeter plus a
 * triggered time-series capture. Live sampling uses the oneshot API (its minimum
 * conversion rate is far above the ~10 S/s default the display wants), while capture
 * uses the continuous DMA engine; the two cannot share the SAR, so arming a capture
 * tears the oneshot unit down and the live task recreates it when the capture ends.
 * Ownership, the pin handshake, the degraded-start rule and the calibration reality are
 * in the component README. The trigger/window/read framing lives in the portable core
 * (app_adc_capture.c); this file owns pins, drivers, tasks, the record and the snapshot. */
#include "app_adc.h"

#include <string.h>

#include "app_adc_capture.h" /* private: the capture core this service drives. */
#include "app_pins.h"
#include "app_record_tools.h" /* app_adc_capture_header_t / _encode for the record chunks. */
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_continuous.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"

#define ADC_TASK_STACK    4096
#define ADC_TASK_PRIORITY 3 /* Below the web viewers (4), like the I2C scan task. */
#define DMA_CHUNK_BYTES   512 /* One adc_continuous_read() slice. */
#define DMA_READ_TIMEOUT  100

/* Logical channel -> GPIO. Channel 3 (GPIO53) is ADC2 and interferes with the always-on
 * Wi-Fi, so it is optional and never enabled by default. */
static const uint8_t s_chan_gpio[APP_ADC_CHANNEL_COUNT] = {46, 47, 48, 53};

/* The raw-to-millivolt model (app_adc_raw_to_mv() below, documented in app_adc.h).
 * The ESP32-S31 ships no adc_cali scheme (see cali_probe), so readings are the
 * vendor-documented linear model, not a calibration. The pinned IDF documents the S31
 * input range as -2 V..+2 V with the N-side raw code running 4393..0 (esp_adc
 * adc_oneshot.h's adc_oneshot_read note and adc_continuous.h's adc_continuous_read
 * note, both under SOC_ADC_DIFF_SUPPORTED, which soc/esp32s31 sets), the 0 V mid-scale
 * code as 2196 and the full-scale weighted sum as 4393 (esp_adc test_apps/adc
 * test_common_adc.h: ESP32S31 ADC_TEST_LOW_VAL 2196 / ADC_TEST_HIGH_VAL 4393;
 * hal/adc_types.h's S31 DMA format, max value 4393), and even SAR channels as N-side
 * with polarity-inverted raw data (test_common_adc.c: high -> 0, low -> 2196). For this
 * tool's pins (soc/esp32s31 adc_channel.h): logical ch0 GPIO46 -> ADC1_CH4 and ch2
 * GPIO48 -> ADC1_CH6 are even/N-side; ch1 (ADC1_CH5) and ch3 (ADC2_CH3) are odd/P-side.
 * This is the documented model, not measured silicon: Task 11 characterizes the real
 * transfer function on hardware and replaces these constants if it disagrees. Until
 * then displayed millivolts stay calibrated=false and indicative, and the recorded
 * capture data stays raw counts (exact, though N-side channels' raw data is inverted
 * per the documentation above -- the trigger works in raw units, so it is unaffected). */
#define APP_ADC_FULL_SCALE_MV 2000  /* One side of the documented -2 V..+2 V range. */
#define APP_ADC_FULL_SCALE_RAW 4393 /* The full-scale weighted sum; 0 V lands at 2196. */

/* Live min/max/mean window: the most recent samples per channel. */
#define APP_ADC_WINDOW 64

#define CAPTURE_RATE_DEFAULT_HZ 10000u /* Combined conversions per second at arm. */

static struct {
    app_record_handle_t record; /* Borrowed; NULL records nothing. */
    SemaphoreHandle_t lock;
    bool pins_owned;  /* start() took the grant itself; stop() must release it. */
    bool running;     /* The oneshot unit is up and live sampling may proceed. */
    bool oneshot_up;  /* A oneshot unit currently exists. */
    bool capturing;   /* A capture is armed and its task is running. */
    bool cap_stop;    /* capture_stop() asked the DMA loop to finish early. */

    uint32_t rate_hz;
    uint8_t averaging;
    uint32_t autolog_ms;
    int64_t autolog_next_us;

    bool chan_enabled[APP_ADC_CHANNEL_COUNT];
    bool chan_hold[APP_ADC_CHANNEL_COUNT];
    bool chan_active[APP_ADC_CHANNEL_COUNT]; /* enabled and granted; for the snapshot. */
    int16_t mv[APP_ADC_CHANNEL_COUNT]; /* Documented-model millivolts; signed. */
    int16_t win[APP_ADC_CHANNEL_COUNT][APP_ADC_WINDOW];
    uint8_t win_count[APP_ADC_CHANNEL_COUNT];
    uint8_t win_pos[APP_ADC_CHANNEL_COUNT];

    bool calibrated;      /* Always false on this target; see raw_to_mv(). */
    adc_cali_handle_t cali; /* Always NULL here; kept for a future calibrated target. */
    adc_oneshot_unit_handle_t oneshot[2]; /* Index by adc_unit_t; NULL when not created. */

    app_adc_capture_t cap;
    uint8_t *cap_buf;  /* PSRAM window; NULL between captures. */
    size_t cap_buf_size;
    adc_continuous_handle_t cont; /* NULL between captures. */
    uint8_t cap_map[APP_ADC_CHANNEL_COUNT]; /* plane i -> logical channel. */
    uint8_t cap_nplanes;
    uint32_t capture_rate_hz;

    QueueHandle_t cap_queue; /* One slot: arm wakes the capture task. */
    TaskHandle_t cap_task;
    TaskHandle_t live_task;
} s_adc;

/* cap_task-only scratch, kept out of the task stack. */
static uint8_t s_dma_buf[DMA_CHUNK_BYTES];
static uint16_t s_samples[DMA_CHUNK_BYTES / 4]; /* channel-major, <= DMA_CHUNK_BYTES/4 u16 */
static uint8_t s_rec_entry[APP_RECORD_MAX_PAYLOAD];

static void live_task(void *arg); /* Defined after the lifecycle; created by setup(). */

/* ---- Channels and pins ---- */

/* True when `pins` (ascending, npins of them) contains `gpio`. */
static bool pins_hold(const uint8_t *pins, uint8_t npins, uint8_t gpio)
{
    for (uint8_t i = 0; i < npins; i++) {
        if (pins[i] == gpio) {
            return true;
        }
    }
    return false;
}

/* Refreshes chan_active[] and fills out_map (ascending logical channels) with the active
 * ones: enabled by the user and granted by the pin arbiter. Returns the count. The
 * caller holds s_adc.lock; app_pins_snapshot() takes its own short critical section. */
static size_t refresh_active(uint8_t *out_map)
{
    app_pins_grant_t grants[APP_PIN_TOOL_COUNT];
    const size_t ng = app_pins_snapshot(grants, APP_PIN_TOOL_COUNT);
    const uint8_t *pins = NULL;
    uint8_t npins = 0;
    for (size_t i = 0; i < ng; i++) {
        if (grants[i].tool == APP_PIN_TOOL_ADC && grants[i].running) {
            pins = grants[i].pins;
            npins = grants[i].npins;
        }
    }
    size_t n = 0;
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        const bool granted = pins != NULL && pins_hold(pins, npins, s_chan_gpio[ch]);
        s_adc.chan_active[ch] = s_adc.chan_enabled[ch] && granted;
        if (s_adc.chan_active[ch]) {
            out_map[n++] = ch;
        }
    }
    return n;
}

/* ---- Calibration / conversion ---- */

/* The ESP32-S31 has no adc_cali scheme implementation: adc_cali_check_scheme() reports
 * an empty mask and there is no adc_cali create_scheme symbol to link against, so a
 * calibration handle can never be created here. We still probe the scheme mask at runtime
 * (so a future calibrated target is detectable) but always fall back to the documented
 * model in app_adc_raw_to_mv(); calibrated stays false. */
static void cali_probe(void)
{
    adc_cali_scheme_ver_t mask = 0;
    (void)adc_cali_check_scheme(&mask);
    s_adc.calibrated = false;
    s_adc.cali = NULL;
}

/* The documented raw-to-millivolt model (see app_adc.h for the full derivation and the
 * IDF evidence). The raw span about the 0 V mid-scale code is 2*raw - 4393 (-1 at raw
 * 2196, +1 at 2197 -- the true midpoint 2196.5 is not a code -- and +-4393 at the
 * ends); one code is APP_ADC_FULL_SCALE_MV * 2 / 4393 millivolts, so 0 V truncates to
 * 0 mV. N-side channels invert the raw data, which is exactly a negation of the
 * conversion. Integer division truncates toward zero, like the web mirror in tools.js. */
int16_t app_adc_raw_to_mv(int raw, bool n_side)
{
    const int64_t span = n_side ? (int64_t)APP_ADC_FULL_SCALE_RAW - 2 * (int64_t)raw
                         : 2 * (int64_t)raw - (int64_t)APP_ADC_FULL_SCALE_RAW;
    int64_t mv = span * APP_ADC_FULL_SCALE_MV / APP_ADC_FULL_SCALE_RAW;
    if (mv > APP_ADC_FULL_SCALE_MV) {
        mv = APP_ADC_FULL_SCALE_MV;
    } else if (mv < -APP_ADC_FULL_SCALE_MV) {
        mv = -APP_ADC_FULL_SCALE_MV;
    }
    return (int16_t)mv;
}

/* The snapshot-facing conversion: the calibration handle when a future target has one,
 * otherwise the documented model. `n_side` is the SAR channel's polarity (even channels
 * are N-side on this target; see sample_locked()). */
static int16_t raw_to_mv(int raw, bool n_side)
{
    if (s_adc.calibrated && s_adc.cali != NULL) {
        int mv = 0;
        if (adc_cali_raw_to_voltage(s_adc.cali, raw, &mv) == ESP_OK && mv >= 0) {
            return (int16_t)(mv > 32767 ? 32767 : mv);
        }
    }
    return app_adc_raw_to_mv(raw, n_side);
}

/* ---- Live window ---- */

static void win_push(uint8_t ch, int16_t val)
{
    s_adc.win[ch][s_adc.win_pos[ch]] = val;
    s_adc.win_pos[ch] = (uint8_t)((s_adc.win_pos[ch] + 1) % APP_ADC_WINDOW);
    if (s_adc.win_count[ch] < APP_ADC_WINDOW) {
        s_adc.win_count[ch]++;
    }
}

static void win_stats(uint8_t ch, int16_t *min, int16_t *max, int16_t *mean)
{
    const uint8_t n = s_adc.win_count[ch];
    if (n == 0) {
        *min = *max = *mean = 0;
        return;
    }
    int32_t sum = 0;
    int16_t mn = INT16_MAX, mx = INT16_MIN;
    for (uint8_t i = 0; i < n; i++) {
        const int16_t v = s_adc.win[ch][i];
        sum += v;
        if (v < mn) {
            mn = v;
        }
        if (v > mx) {
            mx = v;
        }
    }
    *min = mn;
    *max = mx;
    *mean = (int16_t)(sum / n);
}

/* ---- Oneshot (live) ---- */

/* Brings up a oneshot unit per ADC unit that has an active channel and configures each
 * active channel on it. Idempotent only in that it never re-creates an existing unit;
 * the caller tracks s_adc.oneshot_up so it is not called every sample. */
static esp_err_t oneshot_up(void)
{
    uint8_t map[APP_ADC_CHANNEL_COUNT];
    const size_t n = refresh_active(map);
    for (size_t i = 0; i < n; i++) {
        const uint8_t ch = map[i];
        adc_unit_t unit = ADC_UNIT_1;
        adc_channel_t chan = 0;
        if (adc_oneshot_io_to_channel((int)s_chan_gpio[ch], &unit, &chan) != ESP_OK) {
            continue;
        }
        if (s_adc.oneshot[unit] == NULL) {
            const adc_oneshot_unit_init_cfg_t cfg = {
                .unit_id = unit,
                .clk_src = ADC_DIGI_CLK_SRC_DEFAULT,
                .ulp_mode = ADC_ULP_MODE_DISABLE,
            };
            if (adc_oneshot_new_unit(&cfg, &s_adc.oneshot[unit]) != ESP_OK) {
                return ESP_ERR_INVALID_STATE;
            }
        }
        const adc_oneshot_chan_cfg_t ccfg = {
            .atten = ADC_ATTEN_DB_0,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        if (adc_oneshot_config_channel(s_adc.oneshot[unit], chan, &ccfg) != ESP_OK) {
            return ESP_ERR_INVALID_STATE;
        }
    }
    s_adc.oneshot_up = true;
    return ESP_OK;
}

static void oneshot_down(void)
{
    for (int u = 0; u < 2; u++) {
        if (s_adc.oneshot[u] != NULL) {
            (void)adc_oneshot_del_unit(s_adc.oneshot[u]);
            s_adc.oneshot[u] = NULL;
        }
    }
    s_adc.oneshot_up = false;
}

/* One live sample round: averages `averaging` conversions per active channel, converts to
 * millivolts and pushes into the per-channel window unless the channel is held. The caller
 * holds s_adc.lock. */
static void sample_locked(void)
{
    uint8_t map[APP_ADC_CHANNEL_COUNT];
    const size_t n = refresh_active(map);
    if (n == 0) {
        return;
    }
    if (!s_adc.oneshot_up && oneshot_up() != ESP_OK) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        const uint8_t ch = map[i];
        adc_unit_t unit = ADC_UNIT_1;
        adc_channel_t chan = 0;
        if (adc_oneshot_io_to_channel((int)s_chan_gpio[ch], &unit, &chan) != ESP_OK) {
            continue;
        }
        uint32_t sum = 0;
        int reads = 0;
        for (uint8_t k = 0; k < s_adc.averaging; k++) {
            int raw = 0;
            if (adc_oneshot_read(s_adc.oneshot[unit], chan, &raw) != ESP_OK) {
                continue;
            }
            sum += (uint32_t)(raw < 0 ? 0 : raw);
            reads++;
        }
        if (reads == 0) {
            continue;
        }
        /* Even SAR channels are N-side on this target, and the IDF documents their raw
         * data as polarity-inverted (the S31 test app applies the same parity rule);
         * the conversion negates them. */
        const bool n_side = (chan & 1) == 0;
        const int16_t mv = raw_to_mv((int)(sum / reads), n_side);
        if (s_adc.chan_hold[ch]) {
            continue; /* Freeze the displayed value and window. */
        }
        s_adc.mv[ch] = mv;
        win_push(ch, mv);
    }
    if (s_adc.autolog_ms != 0) {
        const int64_t now = esp_timer_get_time();
        if (now >= s_adc.autolog_next_us) {
            s_adc.autolog_next_us = now + (int64_t)s_adc.autolog_ms * 1000;
            if (s_adc.record != NULL) {
                char line[96];
                int len = snprintf(line, sizeof(line), "adc live");
                for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT && (size_t)len < sizeof(line); ch++) {
                    if (s_adc.chan_active[ch]) {
                        len += snprintf(line + len, sizeof(line) - len, " ch%u=%dmV", ch, s_adc.mv[ch]);
                    }
                }
                (void)app_record_append(s_adc.record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_EVENT,
                                        now, line, (size_t)len);
            }
        }
    }
}

/* ---- Capture (continuous DMA) ---- */

/* De-interleaves one DMA chunk into channel-major u16 planes and feeds the core. Words
 * arrive in pattern order (pattern j is plane j), so word i*channels+ch is plane ch of
 * frame i. Returns the frames fed (0 when the chunk held no whole frame). */
static size_t feed_chunk(uint32_t got, size_t channels)
{
    const uint32_t words = got / sizeof(uint32_t);
    const size_t nframes = words / channels;
    if (nframes == 0) {
        return 0;
    }
    for (size_t ch = 0; ch < channels; ch++) {
        for (size_t i = 0; i < nframes; i++) {
            const uint32_t word = ((const uint32_t *)s_dma_buf)[i * channels + ch];
            s_samples[ch * nframes + i] = (uint16_t)(word & 0x1FFFF); /* [16:0] weighted sum. */
        }
    }
    app_adc_capture_feed(&s_adc.cap, s_samples, nframes * channels);
    return nframes;
}

/* Appends the finished window to the record: one KIND_IN entry per <=1024-byte slice,
 * each an 8-byte capture header followed by whole rows (channel-major planes, so a slice
 * covers the same frame range on every channel and never ends mid-row), then a single
 * KIND_EVENT naming the sample count. The caller holds s_adc.lock. */
static void record_window(void)
{
    if (s_adc.record == NULL) {
        return;
    }
    app_adc_capture_stats_t st;
    app_adc_capture_stats(&s_adc.cap, &st);
    const int64_t now = esp_timer_get_time();
    if (st.captured == 0) {
        const char ev[] = "capture done 0 samples";
        (void)app_record_append(s_adc.record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_EVENT, now, ev,
                                sizeof(ev) - 1);
        return;
    }
    app_adc_capture_header_t h = {
        .rate_hz = s_adc.cap.rate_hz,
        .channels = (uint8_t)s_adc.cap.channels,
        .trigger_edge = s_adc.cap.trig.edge,
        .trigger_level = s_adc.cap.trig.level,
    };
    app_adc_capture_header_encode(&h, s_rec_entry); /* header lands at entry[0..8). */
    const size_t channels = s_adc.cap.channels;
    const size_t frame_bytes = s_adc.cap.frame_bytes;
    const size_t cap_frames = s_adc.cap.cap_frames;
    const size_t max_frames = (APP_RECORD_MAX_PAYLOAD - 8) / (channels * 2);
    size_t done = 0;
    while (done < st.captured) {
        size_t nframes = st.captured - done;
        if (nframes > max_frames) {
            nframes = max_frames;
        }
        for (size_t ch = 0; ch < channels; ch++) {
            for (size_t i = 0; i < nframes; i++) {
                const size_t slot = (s_adc.cap.stored_start + done + i) % cap_frames;
                const uint8_t *src = s_adc.cap.buf + slot * frame_bytes + ch * 2;
                uint8_t *dst = s_rec_entry + 8 + (ch * nframes + i) * 2;
                dst[0] = src[0];
                dst[1] = src[1];
            }
        }
        const size_t payload = 8 + nframes * channels * 2;
        (void)app_record_append(s_adc.record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_IN, now,
                                s_rec_entry, payload);
        done += nframes;
    }
    char ev[64];
    const int len = snprintf(ev, sizeof(ev), "capture done %llu samples%s",
                             (unsigned long long)st.captured, st.partial ? " (partial)" : "");
    (void)app_record_append(s_adc.record, APP_RECORD_SRC_ADC, APP_RECORD_KIND_EVENT, now, ev,
                            (size_t)len);
}

static void continuous_down(void)
{
    if (s_adc.cont != NULL) {
        (void)adc_continuous_stop(s_adc.cont);
        (void)adc_continuous_deinit(s_adc.cont);
        s_adc.cont = NULL;
    }
}

/* The capture task: waits for an arm, then drains the DMA into the core until the window
 * is complete or stopped, records the result and leaves the finished window in place for
 * the read API. The DMA loop runs without s_adc.lock so a viewer can still read the
 * snapshot while a capture fills; only the teardown and the record take the lock. */
static void cap_task(void *arg)
{
    (void)arg;
    while (true) {
        int armed = 0;
        if (xQueueReceive(s_adc.cap_queue, &armed, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        while (s_adc.capturing && !s_adc.cap_stop &&
                app_adc_capture_state(&s_adc.cap) != APP_ADC_CAPTURE_DONE) {
            uint32_t got = 0;
            if (adc_continuous_read(s_adc.cont, s_dma_buf, sizeof(s_dma_buf), &got,
                                    DMA_READ_TIMEOUT) != ESP_OK ||
                    got == 0) {
                break; /* DMA stalled or the script ran dry; finish with what we have. */
            }
            (void)feed_chunk(got, s_adc.cap_nplanes);
        }
        xSemaphoreTake(s_adc.lock, portMAX_DELAY);
        if (s_adc.capturing) {
            if (s_adc.cap_stop) {
                app_adc_capture_finish(&s_adc.cap); /* partial (or nothing) per the core. */
            }
            continuous_down();
            record_window();
            s_adc.capturing = false;
            s_adc.cap_stop = false;
            /* cap_buf stays alive: the finished window is the source of the chunked
             * read API until the next arm replaces it. This task is the only writer
             * of the continuous handle, the core and the buffer once armed, so no
             * other path may tear them down concurrently. */
        }
        xSemaphoreGive(s_adc.lock);
    }
}

/* ---- Lifecycle ---- */

esp_err_t app_adc_setup(app_record_handle_t record)
{
    if (s_adc.lock != NULL) {
        return ESP_ERR_INVALID_STATE; /* Already set up. */
    }
    s_adc.lock = xSemaphoreCreateMutex();
    s_adc.cap_queue = xQueueCreate(1, sizeof(int));
    if (s_adc.lock == NULL || s_adc.cap_queue == NULL) {
        vSemaphoreDelete(s_adc.lock);
        vQueueDelete(s_adc.cap_queue);
        s_adc.lock = NULL;
        s_adc.cap_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_adc.record = record;
    s_adc.rate_hz = APP_ADC_RATE_DEFAULT_HZ;
    s_adc.averaging = 1;
    s_adc.capture_rate_hz = CAPTURE_RATE_DEFAULT_HZ;
    s_adc.chan_enabled[0] = true; /* GPIO46/47 are the required pins; 48/53 are opt-in. */
    s_adc.chan_enabled[1] = true;
    cali_probe();
    if (xTaskCreate(cap_task, "app_adc_cap", ADC_TASK_STACK, NULL, ADC_TASK_PRIORITY,
                    &s_adc.cap_task) != pdPASS ||
            xTaskCreate(live_task, "app_adc_live", ADC_TASK_STACK, NULL, ADC_TASK_PRIORITY,
                        &s_adc.live_task) != pdPASS) {
        vSemaphoreDelete(s_adc.lock);
        vQueueDelete(s_adc.cap_queue);
        s_adc.lock = NULL;
        s_adc.cap_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_adc_start(void)
{
    if (s_adc.lock == NULL) {
        return ESP_ERR_INVALID_STATE; /* setup() has not run. */
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    if (s_adc.running) {
        xSemaphoreGive(s_adc.lock);
        return ESP_OK; /* Already up; the web layer may have granted the pins first. */
    }
    if (!app_pins_is_running(APP_PIN_TOOL_ADC)) {
        /* Against a running SPI this returns OK with the optional pins withheld (a
         * degraded start), never NEED_CONFIRM: the arbiter treats ADC's optional pins
         * held by SPI as degraded, not a conflict (R15). */
        if (app_pins_start(APP_PIN_TOOL_ADC, NULL, 0, NULL) != APP_PINS_START_OK) {
            xSemaphoreGive(s_adc.lock);
            return ESP_ERR_INVALID_STATE;
        }
        s_adc.pins_owned = true;
    }
    if (oneshot_up() != ESP_OK) {
        if (s_adc.pins_owned) {
            s_adc.pins_owned = false;
            (void)app_pins_stop(APP_PIN_TOOL_ADC);
        }
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_adc.running = true;
    s_adc.autolog_next_us = esp_timer_get_time() + (int64_t)s_adc.autolog_ms * 1000;
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_stop(void)
{
    if (s_adc.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    if (!s_adc.running) {
        xSemaphoreGive(s_adc.lock);
        return ESP_OK; /* Already down; a repeated stop is not an error. */
    }
    /* A mid-flight capture is asked to finish, not torn down here: the capture task
     * owns the continuous handle, the core and the window buffer once armed, and it
     * records the window before it goes idle. With no capture in flight the buffer has
     * no owner left, so this releases it; a buffer orphaned by a stop-during-capture
     * waits for the next arm (documented in the README). */
    s_adc.cap_stop = true;
    oneshot_down();
    if (!s_adc.capturing && s_adc.cap_buf != NULL) {
        heap_caps_free(s_adc.cap_buf);
        s_adc.cap_buf = NULL;
        s_adc.cap_buf_size = 0;
        s_adc.cap_nplanes = 0;
        memset(&s_adc.cap, 0, sizeof(s_adc.cap));
    }
    s_adc.running = false;
    if (s_adc.pins_owned) {
        s_adc.pins_owned = false;
        (void)app_pins_stop(APP_PIN_TOOL_ADC);
    }
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_set_channel_enabled(uint8_t ch, bool on)
{
    if (ch >= APP_ADC_CHANNEL_COUNT || s_adc.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    s_adc.chan_enabled[ch] = on;
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_set_rate(uint32_t hz)
{
    if (hz < APP_ADC_RATE_MIN_HZ || hz > APP_ADC_RATE_MAX_HZ || s_adc.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    s_adc.rate_hz = hz;
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_set_averaging(uint8_t n)
{
    if ((n != 1 && n != 4 && n != 16 && n != 64) || s_adc.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    s_adc.averaging = n;
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_set_hold(uint8_t ch, bool on)
{
    if (ch >= APP_ADC_CHANNEL_COUNT || s_adc.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    s_adc.chan_hold[ch] = on;
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_set_autolog(uint32_t interval_ms)
{
    if (s_adc.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    s_adc.autolog_ms = interval_ms;
    s_adc.autolog_next_us = esp_timer_get_time() + (int64_t)interval_ms * 1000;
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_capture_arm(const app_adc_trigger_t *t)
{
    if (t == NULL || s_adc.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    if (!s_adc.running || s_adc.capturing) {
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t map[APP_ADC_CHANNEL_COUNT];
    const size_t nplanes = refresh_active(map);
    if (nplanes == 0) {
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_STATE; /* No active channel to capture. */
    }
    if (t->channel >= nplanes || t->edge > 1) {
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_ARG;
    }
    /* Reserve the PSRAM window first, before anything else is touched: NO_MEM here
     * leaves the previous finished window (if any) and the armed state untouched. */
    uint8_t *buf = heap_caps_malloc(APP_ADC_CAPTURE_MAX_BYTES, MALLOC_CAP_SPIRAM);
    if (buf == NULL) {
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_NO_MEM;
    }
    /* The new window replaces a finished one from an earlier arm: its buffer goes and
     * the core goes back to IDLE, so nothing reads stale data from the new capture. */
    if (s_adc.cap_buf != NULL) {
        heap_caps_free(s_adc.cap_buf);
        s_adc.cap_buf = NULL;
        s_adc.cap_buf_size = 0;
    }
    s_adc.cap_nplanes = 0;
    memset(&s_adc.cap, 0, sizeof(s_adc.cap));
    if (app_adc_capture_init(&s_adc.cap, buf, APP_ADC_CAPTURE_MAX_BYTES, nplanes, t) != ESP_OK) {
        heap_caps_free(buf);
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_ARG;
    }
    app_adc_capture_set_rate(&s_adc.cap, s_adc.capture_rate_hz);

    /* Patterns in plane order; conv_mode covers SAR2 when an ADC2 channel is active. */
    adc_digi_pattern_config_t patterns[APP_ADC_CHANNEL_COUNT];
    bool need_unit2 = false;
    for (size_t i = 0; i < nplanes; i++) {
        adc_unit_t unit = ADC_UNIT_1;
        adc_channel_t chan = 0;
        if (adc_oneshot_io_to_channel((int)s_chan_gpio[map[i]], &unit, &chan) != ESP_OK) {
            continue;
        }
        patterns[i].atten = ADC_ATTEN_DB_0;
        patterns[i].channel = (uint8_t)chan;
        patterns[i].unit = (uint8_t)unit;
        need_unit2 = need_unit2 || unit == ADC_UNIT_2;
    }
    const adc_continuous_handle_cfg_t hcfg = {
        .max_store_buf_size = APP_ADC_CAPTURE_MAX_BYTES,
        .conv_frame_size = SOC_ADC_DIGI_DATA_BYTES_PER_CONV * 64,
        .flags.flush_pool = 1,
    };
    if (adc_continuous_new_handle(&hcfg, &s_adc.cont) != ESP_OK) {
        heap_caps_free(buf);
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_NO_MEM;
    }
    const adc_continuous_config_t ccfg = {
        .pattern_num = (uint32_t)nplanes,
        .adc_pattern = patterns,
        .sample_freq_hz = s_adc.capture_rate_hz,
        .conv_mode = need_unit2 ? ADC_CONV_BOTH_UNIT : ADC_CONV_SINGLE_UNIT_1,
    };
    if (adc_continuous_config(s_adc.cont, &ccfg) != ESP_OK ||
            adc_continuous_start(s_adc.cont) != ESP_OK) {
        continuous_down();
        heap_caps_free(buf);
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_STATE;
    }

    memcpy(s_adc.cap_map, map, nplanes);
    s_adc.cap_nplanes = (uint8_t)nplanes;
    s_adc.cap_buf = buf;
    s_adc.cap_buf_size = APP_ADC_CAPTURE_MAX_BYTES;
    s_adc.capturing = true;
    s_adc.cap_stop = false;
    oneshot_down(); /* The SAR now belongs to the DMA; live sampling resumes after. */
    const int armed = 1;
    (void)xQueueOverwrite(s_adc.cap_queue, &armed);
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_capture_stop(void)
{
    if (s_adc.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    if (!s_adc.capturing) {
        xSemaphoreGive(s_adc.lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_adc.cap_stop = true; /* The DMA loop notices and finishes (partial) promptly. */
    xSemaphoreGive(s_adc.lock);
    return ESP_OK;
}

esp_err_t app_adc_capture_read(uint8_t *out, size_t cap, size_t *n)
{
    if (out == NULL || n == NULL || s_adc.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    const esp_err_t err = app_adc_capture_take(&s_adc.cap, out, cap, n);
    xSemaphoreGive(s_adc.lock);
    return err;
}

esp_err_t app_adc_capture_restart(void)
{
    if (s_adc.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE; /* No finished window to re-read. */
    if (app_adc_capture_state(&s_adc.cap) == APP_ADC_CAPTURE_DONE) {
        s_adc.cap.read_pos = 0;
        err = ESP_OK;
    }
    xSemaphoreGive(s_adc.lock);
    return err;
}

void app_adc_snapshot(app_adc_state_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_adc.lock == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_adc.lock, portMAX_DELAY);
    memset(out, 0, sizeof(*out));
    out->running = s_adc.running;
    uint8_t map[APP_ADC_CHANNEL_COUNT];
    (void)refresh_active(map);
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        out->ch[ch].enabled = s_adc.chan_enabled[ch];
        out->ch[ch].hold = s_adc.chan_hold[ch];
        out->ch[ch].active = s_adc.chan_active[ch];
        out->ch[ch].mv = s_adc.mv[ch];
        win_stats(ch, &out->ch[ch].min_mv, &out->ch[ch].max_mv, &out->ch[ch].mean_mv);
    }
    out->rate_hz = s_adc.rate_hz;
    out->averaging = s_adc.averaging;
    out->calibrated = s_adc.calibrated;
    out->autolog_ms = s_adc.autolog_ms;
    out->capture_state = app_adc_capture_state(&s_adc.cap);
    out->capture_rate_hz = s_adc.capture_rate_hz;
    out->capture_channels = s_adc.cap_nplanes;
    memcpy(out->capture_map, s_adc.cap_map, sizeof(out->capture_map));
    app_adc_capture_stats_t st;
    app_adc_capture_stats(&s_adc.cap, &st);
    out->capture_fed = st.fed;
    out->capture_captured = st.captured;
    out->capture_dropped = st.dropped;
    out->capture_partial = st.partial;
    out->capture_trigger_index = app_adc_capture_trigger_index(&s_adc.cap);
    xSemaphoreGive(s_adc.lock);
}

/* The live sampler: self-paces at the configured rate. It is a device/simulator task and
 * is not run by the host service test (the shim's vTaskDelay only advances a clock, so a
 * free-running loop would never yield); the capture task above is the one idf_run_task()
 * drives. Pauses while a capture owns the SAR. */
static void live_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t rate;
        xSemaphoreTake(s_adc.lock, portMAX_DELAY);
        rate = s_adc.rate_hz;
        const bool sample = s_adc.running && !s_adc.capturing;
        if (sample) {
            sample_locked();
        }
        xSemaphoreGive(s_adc.lock);
        vTaskDelay(pdMS_TO_TICKS(1000u / (rate == 0 ? APP_ADC_RATE_DEFAULT_HZ : rate)));
    }
}
