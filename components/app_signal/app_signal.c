// SPDX-License-Identifier: Apache-2.0
/* The PWM / frequency counter / RMT pattern service. One pin (GPIO38), three
 * exclusive modes; the driver split and the LEDC duty-resolution reality are in the
 * component README. Recording follows R3/R8: output start/stop are binary IN entries
 * (freq u32 LE + duty u16 LE in tenths of a percent) rendered by app_record_tools'
 * text_pwm, mode changes are text EVENTs. Threading: the public API runs under
 * s_sig.lock; the frequency task is the single writer of the measurement and only
 * takes the lock to claim a cycle and to publish it, so a slow measurement never
 * blocks the UI or web. Teardown is cooperative: stop()/set_mode() never free the
 * RMT RX channel or the GPTIMER gate under an in-flight measurement — they request
 * the task's stand-down (freq_stop) and wait for the cycle to end (freq_busy) before
 * rx_down(), and the task re-checks running/mode/freq_stop before publishing, so
 * nothing lands after a stop. See freq_stand_down() and app_signal_freq_measure(). */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_signal.h"
#include "app_signal_config.h"
#include "app_signal_internal.h"
#include "app_pins.h"
#include "app_record.h"
#include "driver/gptimer.h"
#include "driver/ledc.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_rx.h"
#include "driver/rmt_tx.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SIG_PIN_GPIO        38
#define SIG_TASK_STACK      4096
#define SIG_TASK_PRIORITY   3 /* Below the web viewers (4), like the other tools. */
#define SIG_FREQ_POLL_MS    100 /* Gap between measurement cycles in FREQ mode. */

/* Cooperative frequency-counter teardown. A measurement window can run for seconds
 * (the slow range waits up to ~3.4 s), so stop()/set_mode() ask the task to stand
 * down (freq_stop) and wait for the cycle to end (freq_busy) before tearing the RX
 * channel / gate down; the RX-window wait is sliced so the task notices the stand-down
 * promptly instead of after the full window. */
#define SIG_RX_WAIT_POLL_MS        25 /* Slice of the abortable RX-window wait. */
#define SIG_FREQ_STANDDOWN_POLL_MS 2  /* Poll gap while waiting for the task to stand down. */
#define SIG_FREQ_STANDDOWN_TRIES   250 /* Stand-down bound (~0.5 s), far above the abort latency. */

/* PWM runs on LEDC timer 0 / channel 0, matrixed to GPIO38. The clock is the 80 MHz
 * REF_F80M (LEDC_USE_PLL_DIV_CLK): the fastest source keeps the divider window wide. */
#define SIG_LEDC_MODE       LEDC_LOW_SPEED_MODE
#define SIG_LEDC_TIMER      LEDC_TIMER_0
#define SIG_LEDC_CHANNEL    LEDC_CHANNEL_0

/* Pattern playback: 1 tick = 1 us, so a run's duration_us is its tick count directly.
 * The symbol buffer bounds the worst legal pattern (256 runs within a 10 s total plus
 * the idle gap up to the 1 Hz repeat period): see tx_encode. */
#define SIG_RMT_TX_RESOLUTION_HZ 1000000u
#define SIG_RMT_TX_MEM_SYMBOLS   320u
#define SIG_RMT_MAX_SEGMENT_TICKS 32767u /* The 15-bit symbol duration field. */

/* Frequency counter: RMT RX captures edge-timed symbols, the GPTIMER gates the window.
 * The three ranges overlap so any signal in 1 Hz..5 MHz lands in one of them:
 *   10 kHz ticks (100 us):  ~1 Hz .. 4.5 kHz   (6 symbols = 3 periods, 3.2 s window)
 *   1 MHz ticks  (1 us):    400 Hz .. 400 kHz  (48 symbols = 24 periods, 60 ms window)
 *   10 MHz ticks (100 ns):  400 kHz .. 5 MHz   (same shape as the middle range)
 * signal_range_max_ns is the idle detector: a level held longer than it ends the
 * receive (a floating pin reads as "no signal" instead of hanging the window). */
#define SIG_RMT_RX_MEM_SYMBOLS 48u
#define SIG_RMT_RX_MIN_NS      100u /* Glitches narrower than this are ignored. */

typedef struct {
    uint32_t res_hz;  /* RMT RX resolution; the tick length is 1/res_hz. */
    uint32_t gate_us; /* GPTIMER window length. */
    uint32_t max_ns;  /* Idle detection bound. */
} rx_range_t;

static const rx_range_t s_rx_ranges[3] = {
    { 10000u,   3200000u, 1200000000u },
    { 1000000u, 60000u,   50000000u },
    { 10000000u, 60000u,  5000000u },
};
#define SIG_RX_CAND_MID  1
#define SIG_RX_CAND_SLOW 0
#define SIG_RX_CAND_FAST 2

static struct {
    app_record_handle_t record; /* Borrowed; NULL records nothing. */
    SemaphoreHandle_t lock;
    bool pins_owned; /* start() took the grant itself; stop() must release it. */
    bool running;
    app_sig_mode_t mode; /* The selected mode; kept across stop. */

    /* PWM output. freq_hz/duty_millipct are the last set values and survive a stop,
     * so a restart resumes them; the snapshot only shows them while running. */
    bool ledc_up;
    uint8_t ledc_res;
    uint32_t freq_hz;
    uint32_t duty_millipct;

    /* Pattern. runs[] holds the loaded pattern; pattern_loaded gates RMT start. */
    app_sig_run_t runs[APP_SIG_PATTERN_RUNS_MAX];
    size_t nruns;
    uint32_t pattern_total_us;
    uint32_t repeat_hz;
    bool pattern_loaded;
    rmt_channel_handle_t tx_chan;
    rmt_encoder_handle_t encoder;

    /* Frequency counter. rx_res_hz is the resolution of the live rx_chan (0: none). */
    rmt_channel_handle_t rx_chan;
    uint32_t rx_res_hz;
    gptimer_handle_t gate;
    SemaphoreHandle_t rx_done;  /* Given by the RMT receive-done callback. */
    SemaphoreHandle_t gate_done; /* Given by the GPTIMER alarm callback. */
    rmt_symbol_word_t rx_syms[SIG_RMT_RX_MEM_SYMBOLS];
    app_signal_freq_t freq;    /* Last published measurement; the task owns writes. */
    uint32_t prev_hz;          /* The measurement before it, for the stability rule. */
    /* Cooperative teardown (see freq_stand_down). freq_busy is the task's claim on a
     * measurement cycle; freq_stop is a teardown request the task honours by dropping
     * the cycle. Both are written under the lock and read lock-free by the task as an
     * abort hint; the authoritative gates are in app_signal_freq_measure(). */
    volatile bool freq_stop;
    volatile bool freq_busy;
    TaskHandle_t freq_task;
} s_sig;

/* task-only scratch, kept off the stack. */
static rmt_symbol_word_t s_tx_syms[SIG_RMT_TX_MEM_SYMBOLS];
static volatile size_t s_rx_nsymbols; /* Written by the RX callback, read after the wait. */

static void freq_task(void *arg); /* Defined after the lifecycle; created by setup(). */

/* ---- Recording (R3/R8) ---- */

/* One binary output entry: freq u32 LE Hz then duty u16 LE in tenths of a percent
 * (R8 converts the 0.1 % steps), exactly what app_record_tools' render_pwm reads. */
static void record_output(uint32_t freq_hz, uint32_t duty_millipct)
{
    uint8_t payload[6];
    payload[0] = (uint8_t)freq_hz;
    payload[1] = (uint8_t)(freq_hz >> 8);
    payload[2] = (uint8_t)(freq_hz >> 16);
    payload[3] = (uint8_t)(freq_hz >> 24);
    const uint32_t tenths = duty_millipct / 100u;
    payload[4] = (uint8_t)tenths;
    payload[5] = (uint8_t)(tenths >> 8);
    (void)app_record_append(s_sig.record, APP_RECORD_SRC_PWM, APP_RECORD_KIND_IN,
                            esp_timer_get_time(), payload, sizeof(payload));
}

static void record_mode(app_sig_mode_t mode)
{
    static const char *const NAMES[] = { "pwm", "freq", "rmt" };
    char ev[16];
    const int len = snprintf(ev, sizeof(ev), "mode %s", NAMES[mode]);
    (void)app_record_append(s_sig.record, APP_RECORD_SRC_PWM, APP_RECORD_KIND_EVENT,
                            esp_timer_get_time(), ev, (size_t)len);
}

/* The start entry carries the active mode's output frequency and duty: the PWM pair,
 * the last measured pair in FREQ mode, or the pattern's repeat rate in RMT mode.
 * The stop entry is the zero marker that renders as "pwm 0 Hz duty 0.0%". */
static void record_start(void)
{
    uint32_t freq = 0;
    uint32_t duty = 0;
    switch (s_sig.mode) {
    case APP_SIG_MODE_PWM:
        freq = s_sig.freq_hz;
        duty = s_sig.duty_millipct;
        break;
    case APP_SIG_MODE_FREQ:
        freq = s_sig.freq.hz;
        duty = s_sig.freq.duty_millipct;
        break;
    case APP_SIG_MODE_RMT:
        freq = s_sig.repeat_hz;
        break;
    default:
        break;
    }
    record_output(freq, duty);
}

/* ---- PWM output (LEDC) ---- */

static esp_err_t pwm_channel_apply(void)
{
    const ledc_channel_config_t chan = {
        .gpio_num = SIG_PIN_GPIO,
        .speed_mode = SIG_LEDC_MODE,
        .channel = SIG_LEDC_CHANNEL,
        .timer_sel = SIG_LEDC_TIMER,
        .duty = app_signal_duty_raw(s_sig.duty_millipct, s_sig.ledc_res),
        .hpoint = 0,
        .sleep_mode = LEDC_SLEEP_MODE_NO_ALIVE_NO_PD,
        .flags.output_invert = 0,
    };
    return ledc_channel_config(&chan);
}

static esp_err_t pwm_up(void)
{
    const uint8_t res = app_signal_ledc_res(s_sig.freq_hz);
    const ledc_timer_config_t timer = {
        .speed_mode = SIG_LEDC_MODE,
        .duty_resolution = (ledc_timer_bit_t)res,
        .timer_num = SIG_LEDC_TIMER,
        .freq_hz = s_sig.freq_hz,
        .clk_cfg = LEDC_USE_PLL_DIV_CLK,
    };
    const esp_err_t e = ledc_timer_config(&timer);
    if (e != ESP_OK) {
        return e;
    }
    s_sig.ledc_res = res;
    s_sig.ledc_up = true;
    return pwm_channel_apply();
}

/* Live update after pwm_set: a frequency change within the same resolution only
 * moves the divider and the duty counter; a resolution change re-binds both. */
static void pwm_apply(void)
{
    const uint8_t res = app_signal_ledc_res(s_sig.freq_hz);
    if (res != s_sig.ledc_res) {
        (void)pwm_up();
        return;
    }
    (void)ledc_set_freq(SIG_LEDC_MODE, SIG_LEDC_TIMER, s_sig.freq_hz);
    (void)ledc_set_duty(SIG_LEDC_MODE, SIG_LEDC_CHANNEL,
                        app_signal_duty_raw(s_sig.duty_millipct, res));
    (void)ledc_update_duty(SIG_LEDC_MODE, SIG_LEDC_CHANNEL);
}

static void pwm_down(void)
{
    if (!s_sig.ledc_up) {
        return;
    }
    (void)ledc_stop(SIG_LEDC_MODE, SIG_LEDC_CHANNEL, 0); /* Idle low: the pin rests low. */
    const ledc_channel_config_t de_chan = {
        .speed_mode = SIG_LEDC_MODE,
        .channel = SIG_LEDC_CHANNEL,
        .deconfigure = true,
    };
    (void)ledc_channel_config(&de_chan);
    const ledc_timer_config_t de_timer = {
        .speed_mode = SIG_LEDC_MODE,
        .timer_num = SIG_LEDC_TIMER,
        .deconfigure = true,
    };
    (void)ledc_timer_config(&de_timer);
    s_sig.ledc_up = false;
}

/* ---- Pattern playback (RMT TX) ---- */

/* Encodes the loaded pattern plus the idle gap up to the repeat period into RMT
 * symbols: every run is cut into segments of at most 32767 ticks and segments pack
 * two per symbol. A trailing odd segment ends with a zero-duration idle part.
 * Returns the symbol count, or 0 when the pattern does not fit the buffer. */
static size_t tx_encode(rmt_symbol_word_t *out, size_t cap_words)
{
    if (!s_sig.pattern_loaded) {
        return 0;
    }
    uint32_t total = 0;
    for (size_t i = 0; i < s_sig.nruns; i++) {
        total += s_sig.runs[i].duration_us;
    }
    /* The repeat period in us; pattern_set guaranteed it fits the total. */
    const uint32_t period_us = 1000000u / s_sig.repeat_hz;
    const uint32_t gap_us = period_us > total ? period_us - total : 0;

    size_t segs = 0;
    for (size_t i = 0; i < s_sig.nruns; i++) {
        segs += (s_sig.runs[i].duration_us + SIG_RMT_MAX_SEGMENT_TICKS - 1u) /
                SIG_RMT_MAX_SEGMENT_TICKS;
    }
    segs += (gap_us + SIG_RMT_MAX_SEGMENT_TICKS - 1u) / SIG_RMT_MAX_SEGMENT_TICKS;
    if ((segs + 1u) / 2u > cap_words) {
        return 0;
    }

    size_t si = 0; /* Segment index: even goes to part0, odd to part1. */
    for (size_t i = 0; i < s_sig.nruns; i++) {
        uint32_t rem = s_sig.runs[i].duration_us;
        while (rem != 0) {
            const uint32_t take = rem > SIG_RMT_MAX_SEGMENT_TICKS ? SIG_RMT_MAX_SEGMENT_TICKS
                                                                  : rem;
            if (si % 2u == 0) {
                out[si / 2u].level0 = s_sig.runs[i].level;
                out[si / 2u].duration0 = take;
            } else {
                out[si / 2u].level1 = s_sig.runs[i].level;
                out[si / 2u].duration1 = take;
            }
            rem -= take;
            si++;
        }
    }
    /* The idle gap holds the pin low until the repeat period elapses. */
    uint32_t gap_rem = gap_us;
    while (gap_rem != 0) {
        const uint32_t take = gap_rem > SIG_RMT_MAX_SEGMENT_TICKS ? SIG_RMT_MAX_SEGMENT_TICKS
                                                                  : gap_rem;
        if (si % 2u == 0) {
            out[si / 2u].level0 = 0;
            out[si / 2u].duration0 = take;
        } else {
            out[si / 2u].level1 = 0;
            out[si / 2u].duration1 = take;
        }
        gap_rem -= take;
        si++;
    }
    if (si % 2u != 0) { /* A trailing odd segment: end with a zero-duration low part. */
        out[si / 2u].level1 = 0;
        out[si / 2u].duration1 = 0;
    }
    return (si + 1u) / 2u;
}

static esp_err_t tx_send(void)
{
    if (!s_sig.pattern_loaded || s_sig.tx_chan == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const size_t nsym = tx_encode(s_tx_syms, SIG_RMT_TX_MEM_SYMBOLS);
    if (nsym == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    const rmt_transmit_config_t cfg = {
        .loop_count = -1, /* Loop forever; the gap inside the symbols sets the rate. */
        .flags.eot_level = 0,
    };
    return rmt_transmit(s_sig.tx_chan, s_sig.encoder, s_tx_syms,
                        nsym * sizeof(rmt_symbol_word_t), &cfg);
}

static esp_err_t tx_up(void)
{
    if (s_sig.tx_chan == NULL) {
        const rmt_tx_channel_config_t cfg = {
            .gpio_num = SIG_PIN_GPIO,
            .clk_src = RMT_CLK_SRC_DEFAULT,
            .resolution_hz = SIG_RMT_TX_RESOLUTION_HZ,
            .mem_block_symbols = SIG_RMT_TX_MEM_SYMBOLS,
            .trans_queue_depth = 1,
            .flags.with_dma = 1, /* The symbol buffer outgrows the 48-word memory. */
        };
        const esp_err_t e = rmt_new_tx_channel(&cfg, &s_sig.tx_chan);
        if (e != ESP_OK) {
            return e;
        }
        const rmt_copy_encoder_config_t enc_cfg = {}; /* The config is empty. */
        if (rmt_new_copy_encoder(&enc_cfg, &s_sig.encoder) != ESP_OK) {
            (void)rmt_del_channel(s_sig.tx_chan);
            s_sig.tx_chan = NULL;
            return ESP_ERR_NO_MEM;
        }
        if (rmt_enable(s_sig.tx_chan) != ESP_OK) {
            (void)rmt_del_encoder(s_sig.encoder);
            (void)rmt_del_channel(s_sig.tx_chan);
            s_sig.encoder = NULL;
            s_sig.tx_chan = NULL;
            return ESP_ERR_INVALID_STATE;
        }
    }
    return tx_send();
}

/* A live pattern change: the infinite loop never reaches a queued transmit, so the
 * channel is disabled, re-enabled and re-armed with the new symbols. */
static void tx_apply(void)
{
    if (s_sig.tx_chan == NULL) {
        return;
    }
    (void)rmt_disable(s_sig.tx_chan);
    (void)rmt_enable(s_sig.tx_chan);
    (void)tx_send();
}

static void tx_down(void)
{
    if (s_sig.tx_chan != NULL) {
        (void)rmt_disable(s_sig.tx_chan);
        (void)rmt_del_channel(s_sig.tx_chan);
        s_sig.tx_chan = NULL;
    }
    if (s_sig.encoder != NULL) {
        (void)rmt_del_encoder(s_sig.encoder);
        s_sig.encoder = NULL;
    }
}

/* ---- Frequency counter (RMT RX + GPTIMER gate) ---- */

static bool rx_done_cb(rmt_channel_handle_t chan, const rmt_rx_done_event_data_t *edata,
                       void *user)
{
    (void)chan;
    (void)user;
    s_rx_nsymbols = edata->num_symbols;
    BaseType_t woken = pdFALSE;
    (void)xSemaphoreGiveFromISR(s_sig.rx_done, &woken);
    return woken == pdTRUE;
}

static bool gate_cb(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *user)
{
    (void)timer;
    (void)edata;
    (void)user;
    BaseType_t woken = pdFALSE;
    (void)xSemaphoreGiveFromISR(s_sig.gate_done, &woken);
    return false; /* No task needs waking; the measurement waits on the semaphores. */
}

static void rx_channel_down(void)
{
    if (s_sig.rx_chan != NULL) {
        (void)rmt_disable(s_sig.rx_chan);
        (void)rmt_del_channel(s_sig.rx_chan);
        s_sig.rx_chan = NULL;
        s_sig.rx_res_hz = 0;
    }
}

/* Creates (or keeps) the RX channel at `res_hz`; the resolution is fixed per
 * channel, so an auto-range step recreates it. */
static esp_err_t rx_up(uint32_t res_hz)
{
    if (s_sig.rx_chan != NULL && s_sig.rx_res_hz == res_hz) {
        return ESP_OK;
    }
    rx_channel_down();
    const rmt_rx_channel_config_t cfg = {
        .gpio_num = SIG_PIN_GPIO,
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = res_hz,
        .mem_block_symbols = SIG_RMT_RX_MEM_SYMBOLS,
        .flags.with_dma = 0,
    };
    esp_err_t e = rmt_new_rx_channel(&cfg, &s_sig.rx_chan);
    if (e != ESP_OK) {
        return e;
    }
    s_sig.rx_res_hz = res_hz;
    const rmt_rx_event_callbacks_t cbs = { .on_recv_done = rx_done_cb };
    e = rmt_rx_register_event_callbacks(s_sig.rx_chan, &cbs, NULL);
    if (e == ESP_OK) {
        e = rmt_enable(s_sig.rx_chan);
    }
    if (e != ESP_OK) {
        rx_channel_down();
        return e;
    }
    return ESP_OK;
}

static esp_err_t gate_up(void)
{
    if (s_sig.gate != NULL) {
        return ESP_OK;
    }
    const gptimer_config_t cfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000u, /* 1 count = 1 us, matching the window lengths. */
    };
    esp_err_t e = gptimer_new_timer(&cfg, &s_sig.gate);
    if (e != ESP_OK) {
        return e;
    }
    const gptimer_event_callbacks_t cbs = { .on_alarm = gate_cb };
    e = gptimer_register_event_callbacks(s_sig.gate, &cbs, NULL);
    if (e == ESP_OK) {
        e = gptimer_enable(s_sig.gate);
    }
    if (e != ESP_OK) {
        (void)gptimer_del_timer(s_sig.gate);
        s_sig.gate = NULL;
        return e;
    }
    return ESP_OK;
}

static void rx_down(void)
{
    if (s_sig.gate != NULL) {
        (void)gptimer_stop(s_sig.gate);
        (void)gptimer_disable(s_sig.gate);
        (void)gptimer_del_timer(s_sig.gate);
        s_sig.gate = NULL;
    }
    rx_channel_down();
}

typedef enum { RX_VALID, RX_SLOW, RX_NOSIGNAL } rx_kind_t;

typedef struct {
    rx_kind_t kind;
    app_signal_freq_t freq;
    int cand;
} rx_meas_t;

/* One gated measurement at range candidate `cand`: arm the RX, run the GPTIMER
 * window, wait for whichever ends first, then turn the symbols into a reading.
 * RX_SLOW means "this range is too coarse/short, try another"; RX_NOSIGNAL is the
 * terminal verdict (nothing to measure). */
static rx_meas_t rx_attempt(int cand)
{
    const rx_range_t *const r = &s_rx_ranges[cand];
    rx_meas_t m = { .kind = RX_NOSIGNAL, .cand = cand };
    if (s_sig.freq_stop) {
        return m; /* A teardown is pending: arm nothing, recreate no channel. */
    }
    if (rx_up(r->res_hz) != ESP_OK || gate_up() != ESP_OK) {
        return m;
    }
    /* Drop stale results from an earlier cycle. */
    while (xSemaphoreTake(s_sig.rx_done, 0) == pdTRUE) {
    }
    while (xSemaphoreTake(s_sig.gate_done, 0) == pdTRUE) {
    }
    s_rx_nsymbols = 0;
    const rmt_receive_config_t rcfg = {
        .signal_range_min_ns = SIG_RMT_RX_MIN_NS,
        .signal_range_max_ns = r->max_ns,
        .flags.en_partial_rx = 1,
    };
    if (rmt_receive(s_sig.rx_chan, s_sig.rx_syms, sizeof(s_sig.rx_syms), &rcfg) != ESP_OK) {
        return m;
    }
    const gptimer_alarm_config_t alarm = {
        .alarm_count = r->gate_us, /* 1 count = 1 us. */
        .reload_count = 0,
    };
    (void)gptimer_set_alarm_action(s_sig.gate, &alarm);
    (void)gptimer_start(s_sig.gate);
    /* Wait for the receive to complete or the window to end. The wait is sliced so a
     * teardown request (freq_stop) ends the cycle promptly instead of after the full
     * gate window (up to ~3.4 s in the slow range); slicing does not change the
     * measurement, only how fast a stand-down is noticed. */
    bool rx = false;
    const TickType_t budget = pdMS_TO_TICKS(r->gate_us / 1000u + 200u);
    const TickType_t began = xTaskGetTickCount();
    while (!s_sig.freq_stop) {
        const TickType_t elapsed = xTaskGetTickCount() - began;
        if (elapsed >= budget) {
            break;
        }
        TickType_t slice = budget - elapsed;
        const TickType_t max_slice = pdMS_TO_TICKS(SIG_RX_WAIT_POLL_MS);
        if (slice > max_slice) {
            slice = max_slice;
        }
        rx = xSemaphoreTake(s_sig.rx_done, slice) == pdTRUE;
        if (rx) {
            break;
        }
    }
    (void)gptimer_stop(s_sig.gate);
    if (!rx) {
        m.kind = RX_SLOW; /* The window ended before the buffer filled. */
        return m;
    }
    /* Symbols become edge intervals; zero-duration parts carry no time. */
    app_sig_edge_t edges[SIG_RMT_RX_MEM_SYMBOLS * 2];
    size_t n = 0;
    size_t nsym = s_rx_nsymbols;
    if (nsym > SIG_RMT_RX_MEM_SYMBOLS) {
        nsym = SIG_RMT_RX_MEM_SYMBOLS;
    }
    for (size_t i = 0; i < nsym; i++) {
        const rmt_symbol_word_t *const s = &s_sig.rx_syms[i];
        if (s->duration0 != 0) {
            edges[n].level = s->level0;
            edges[n].ticks = s->duration0;
            n++;
        }
        if (s->duration1 != 0) {
            edges[n].level = s->level1;
            edges[n].ticks = s->duration1;
            n++;
        }
    }
    if (n == 0) {
        m.kind = cand == SIG_RX_CAND_SLOW ? RX_NOSIGNAL : RX_SLOW;
        return m;
    }
    if (app_signal_rx_saturated(edges, n)) {
        m.kind = RX_SLOW; /* A level outlasted the symbol field: slower range needed. */
        return m;
    }
    app_signal_freq_t f;
    if (!app_signal_freq_calc(edges, n, r->res_hz, &f)) {
        m.kind = cand == SIG_RX_CAND_SLOW ? RX_NOSIGNAL : RX_SLOW;
        return m;
    }
    m.freq = f;
    m.kind = RX_VALID;
    return m;
}

/* The measurement cycle: probe the middle range, fall back to the slow range, then
 * take a precision pass when the reading landed in a coarser range than it needs.
 * Runs from the frequency task (device) or directly in the host test; publishes the
 * result under the lock so a slow window never blocks a reader. */
void app_signal_freq_measure(void)
{
    /* Claim the cycle under the lock: measure only while FREQ is active and no
     * teardown has been requested, and mark freq_busy so a concurrent stop() / mode
     * change waits for this cycle instead of tearing the handles down underneath it. */
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    if (!s_sig.running || s_sig.mode != APP_SIG_MODE_FREQ || s_sig.freq_stop ||
        s_sig.rx_chan == NULL || s_sig.gate == NULL) {
        xSemaphoreGive(s_sig.lock);
        return;
    }
    s_sig.freq_busy = true;
    xSemaphoreGive(s_sig.lock);

    app_signal_freq_t result = { 0 };
    bool got = false;
    int from_cand = -1;

    rx_meas_t m = rx_attempt(SIG_RX_CAND_MID);
    if (m.kind == RX_VALID) {
        result = m.freq;
        got = true;
        from_cand = m.cand;
    } else if (m.kind == RX_SLOW && !s_sig.freq_stop) {
        const rx_meas_t m0 = rx_attempt(SIG_RX_CAND_SLOW);
        if (m0.kind == RX_VALID) {
            result = m0.freq;
            got = true;
            from_cand = m0.cand;
        }
    }
    if (got && !s_sig.freq_stop && result.hz > 400000u && from_cand != SIG_RX_CAND_FAST) {
        const rx_meas_t m2 = rx_attempt(SIG_RX_CAND_FAST);
        if (m2.kind == RX_VALID) {
            result = m2.freq;
            from_cand = m2.cand;
        }
    } else if (got && !s_sig.freq_stop && result.hz > 4500u &&
               from_cand == SIG_RX_CAND_SLOW) {
        const rx_meas_t m1 = rx_attempt(SIG_RX_CAND_MID);
        if (m1.kind == RX_VALID) {
            result = m1.freq;
            from_cand = m1.cand;
        }
    }

    /* Release the cycle, then publish only if the tool is still up and no teardown was
     * requested: a result produced after a stop or a mode change is dropped, so the
     * readout never outlives the counter. */
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    s_sig.freq_busy = false;
    if (s_sig.running && s_sig.mode == APP_SIG_MODE_FREQ && !s_sig.freq_stop) {
        s_sig.freq.hz = got ? result.hz : 0;
        s_sig.freq.duty_millipct = got ? result.duty_millipct : 0;
        s_sig.freq.stable = got && app_signal_freq_stable(s_sig.prev_hz, result.hz);
        s_sig.prev_hz = got ? result.hz : 0;
    }
    xSemaphoreGive(s_sig.lock);
}

static void freq_measure_clear(void)
{
    s_sig.freq.hz = 0;
    s_sig.freq.duty_millipct = 0;
    s_sig.freq.stable = false;
    s_sig.prev_hz = 0;
}

/* Cooperative stand-down for the frequency counter. Called with s_sig.lock held by a
 * teardown path (stop(), or a mode switch away from FREQ). If the task is idle the
 * counter can come down right now; otherwise a teardown is requested (freq_stop) and
 * the lock is released only for the wait, so the task can finish the cycle — it aborts
 * promptly on freq_stop — and the caller then tears the handles down with no
 * measurement in flight. freq_stop is left set: the caller clears it only once
 * running/mode has committed, so the task cannot slip a new cycle into the gap. */
static void freq_stand_down(void)
{
    if (!s_sig.freq_busy) {
        return; /* Task idle: the counter can come down now. */
    }
    s_sig.freq_stop = true;
    xSemaphoreGive(s_sig.lock);
    for (int i = 0; i < SIG_FREQ_STANDDOWN_TRIES && s_sig.freq_busy; i++) {
        vTaskDelay(pdMS_TO_TICKS(SIG_FREQ_STANDDOWN_POLL_MS));
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
}

/* ---- Mode plumbing ---- */

static void mode_output_down(app_sig_mode_t mode)
{
    switch (mode) {
    case APP_SIG_MODE_PWM:
        pwm_down();
        break;
    case APP_SIG_MODE_RMT:
        tx_down();
        break;
    case APP_SIG_MODE_FREQ:
        rx_down();
        break;
    default:
        break;
    }
}

static esp_err_t mode_output_up(app_sig_mode_t mode)
{
    switch (mode) {
    case APP_SIG_MODE_PWM:
        return pwm_up();
    case APP_SIG_MODE_RMT:
        return tx_up();
    case APP_SIG_MODE_FREQ:
        return rx_up(s_rx_ranges[SIG_RX_CAND_MID].res_hz) == ESP_OK ? gate_up()
                                                                    : ESP_ERR_INVALID_STATE;
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

/* ---- Public API ---- */

esp_err_t app_signal_setup(app_record_handle_t record)
{
    if (s_sig.lock != NULL) {
        return ESP_ERR_INVALID_STATE; /* Already set up. */
    }
    s_sig.lock = xSemaphoreCreateMutex();
    s_sig.rx_done = xSemaphoreCreateBinary();
    s_sig.gate_done = xSemaphoreCreateBinary();
    if (s_sig.lock == NULL || s_sig.rx_done == NULL || s_sig.gate_done == NULL) {
        vSemaphoreDelete(s_sig.lock);
        vSemaphoreDelete(s_sig.rx_done);
        vSemaphoreDelete(s_sig.gate_done);
        s_sig.lock = NULL;
        s_sig.rx_done = NULL;
        s_sig.gate_done = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_sig.record = record;
    s_sig.mode = APP_SIG_MODE_PWM;
    s_sig.freq_hz = 1000;     /* A 1 kHz default is the safest first output. */
    s_sig.duty_millipct = 50000;
    s_sig.repeat_hz = 100;
    if (xTaskCreate(freq_task, "app_sig_freq", SIG_TASK_STACK, NULL, SIG_TASK_PRIORITY,
                    &s_sig.freq_task) != pdPASS) {
        vSemaphoreDelete(s_sig.lock);
        vSemaphoreDelete(s_sig.rx_done);
        vSemaphoreDelete(s_sig.gate_done);
        s_sig.lock = NULL;
        s_sig.rx_done = NULL;
        s_sig.gate_done = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_signal_start(void)
{
    if (s_sig.lock == NULL) {
        return ESP_ERR_INVALID_STATE; /* setup() has not run. */
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    if (s_sig.running) {
        xSemaphoreGive(s_sig.lock);
        return ESP_OK; /* Already up. */
    }
    if (s_sig.mode == APP_SIG_MODE_RMT && !s_sig.pattern_loaded) {
        xSemaphoreGive(s_sig.lock);
        return ESP_ERR_INVALID_STATE; /* Load a pattern before starting RMT mode. */
    }
    if (!app_pins_is_running(APP_PIN_TOOL_PWM)) {
        if (app_pins_start(APP_PIN_TOOL_PWM, NULL, 0, NULL) != APP_PINS_START_OK) {
            xSemaphoreGive(s_sig.lock);
            return ESP_ERR_INVALID_STATE;
        }
        s_sig.pins_owned = true;
    }
    if (mode_output_up(s_sig.mode) != ESP_OK) {
        if (s_sig.pins_owned) {
            s_sig.pins_owned = false;
            (void)app_pins_stop(APP_PIN_TOOL_PWM);
        }
        xSemaphoreGive(s_sig.lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_sig.running = true;
    record_start();
    xSemaphoreGive(s_sig.lock);
    return ESP_OK;
}

esp_err_t app_signal_stop(void)
{
    if (s_sig.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    if (!s_sig.running) {
        xSemaphoreGive(s_sig.lock);
        return ESP_OK; /* Already down; a repeated stop is not an error. */
    }
    if (s_sig.mode == APP_SIG_MODE_FREQ) {
        freq_stand_down(); /* Never free the RX/gate under an in-flight measurement. */
        rx_down();
    } else {
        mode_output_down(s_sig.mode);
    }
    record_output(0, 0); /* The stop marker, in every mode. */
    freq_measure_clear(); /* The readout does not outlive the tool. */
    s_sig.running = false;
    s_sig.freq_stop = false; /* The stand-down is done; the request is spent. */
    if (s_sig.pins_owned) {
        s_sig.pins_owned = false;
        (void)app_pins_stop(APP_PIN_TOOL_PWM);
    }
    xSemaphoreGive(s_sig.lock);
    return ESP_OK;
}

esp_err_t app_signal_set_mode(app_sig_mode_t mode)
{
    if (mode != APP_SIG_MODE_PWM && mode != APP_SIG_MODE_FREQ && mode != APP_SIG_MODE_RMT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_sig.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    if (mode == s_sig.mode) {
        xSemaphoreGive(s_sig.lock);
        return ESP_OK; /* Same mode: nothing to stop or restart. */
    }
    if (s_sig.running) {
        if (mode == APP_SIG_MODE_RMT && !s_sig.pattern_loaded) {
            xSemaphoreGive(s_sig.lock);
            return ESP_ERR_INVALID_STATE; /* RMT needs a pattern first. */
        }
        /* The pinned rule: the previous mode's output is stopped first. */
        const app_sig_mode_t stop_mode = app_signal_mode_switch(s_sig.mode, mode);
        if (stop_mode == APP_SIG_MODE_FREQ) {
            freq_stand_down(); /* Never free the RX/gate under an in-flight measurement. */
            rx_down();
            freq_measure_clear(); /* The readout does not outlive the counter. */
            s_sig.freq_stop = false; /* The counter is down; the request is spent. */
        } else {
            mode_output_down(stop_mode);
        }
        record_output(0, 0); /* Stop marker for the mode that was running. */
        s_sig.mode = mode;
        record_mode(mode);
        const esp_err_t e = mode_output_up(mode);
        if (e == ESP_OK) {
            record_start();
        }
        xSemaphoreGive(s_sig.lock);
        return e;
    }
    s_sig.mode = mode;
    record_mode(mode);
    xSemaphoreGive(s_sig.lock);
    return ESP_OK;
}

esp_err_t app_signal_pwm_set(uint32_t freq_hz, uint32_t duty_millipct)
{
    if (!app_signal_pwm_valid(freq_hz, duty_millipct) || s_sig.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    s_sig.freq_hz = freq_hz;
    s_sig.duty_millipct = duty_millipct;
    if (s_sig.running && s_sig.mode == APP_SIG_MODE_PWM) {
        pwm_apply();
    }
    xSemaphoreGive(s_sig.lock);
    return ESP_OK;
}

esp_err_t app_signal_pattern_set(const app_sig_run_t *runs, size_t n, uint32_t repeat_hz)
{
    if (!app_signal_pattern_valid(runs, n) || !app_signal_repeat_valid(repeat_hz) ||
        s_sig.lock == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t total = 0;
    for (size_t i = 0; i < n; i++) {
        total += runs[i].duration_us;
    }
    if (!app_signal_repeat_fits(repeat_hz, total)) {
        return ESP_ERR_INVALID_ARG; /* The repeat period would overlap the pattern. */
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    memcpy(s_sig.runs, runs, n * sizeof(app_sig_run_t));
    s_sig.nruns = n;
    s_sig.pattern_total_us = total;
    s_sig.repeat_hz = repeat_hz;
    s_sig.pattern_loaded = true;
    if (s_sig.running && s_sig.mode == APP_SIG_MODE_RMT) {
        tx_apply();
    }
    xSemaphoreGive(s_sig.lock);
    return ESP_OK;
}

void app_signal_freq_read(app_signal_freq_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_sig.lock == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    *out = s_sig.freq;
    xSemaphoreGive(s_sig.lock);
}

void app_signal_snapshot(app_signal_state_t *out)
{
    if (out == NULL) {
        return;
    }
    if (s_sig.lock == NULL) {
        memset(out, 0, sizeof(*out));
        out->mode = APP_SIG_MODE_NONE;
        return;
    }
    xSemaphoreTake(s_sig.lock, portMAX_DELAY);
    memset(out, 0, sizeof(*out));
    out->running = s_sig.running;
    out->mode = s_sig.mode;
    /* The settings survive a stop, like the ADC's rate and channel enables; the
     * output state (the measurement readout) was cleared by stop()/a mode change. */
    out->freq_hz = s_sig.freq_hz;
    out->duty_millipct = s_sig.duty_millipct;
    out->pattern_runs = (uint32_t)s_sig.nruns;
    out->pattern_total_us = s_sig.pattern_total_us;
    out->pattern_repeat_hz = s_sig.repeat_hz;
    out->freq = s_sig.freq;
    xSemaphoreGive(s_sig.lock);
}

static void freq_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (s_sig.running && s_sig.mode == APP_SIG_MODE_FREQ) {
            app_signal_freq_measure();
        }
        vTaskDelay(pdMS_TO_TICKS(SIG_FREQ_POLL_MS));
    }
}