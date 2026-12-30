// SPDX-License-Identifier: Apache-2.0
/* The signal tool on the host: app_signal.c runs against faked LEDC/RMT/GPTIMER
 * drivers (faked here), the real app_record ring and the real pin grants. It pins
 * the brief's rows verbatim — the pwm_valid / pattern / mode_switch bounds, the
 * stop-clears-output-state snapshot rule — plus the recording contract (R3/R8:
 * binary start/stop entries with duty in tenths of a percent, text EVENT mode
 * changes), the frequency counter's measurement cycle through its internal seam,
 * and the B1 recording coverage at the max legal pattern payload. */
#include <string.h>

#include "app_pins.h"
#include "app_record.h"
#include "app_signal.h"
#include "app_signal_config.h"
#include "app_signal_internal.h"
#include "idf_shim.h"
#include "test_util.h"

/* --- The fake LEDC driver --- */

static struct {
    bool timer_up, timer_down;
    uint32_t timer_freq;
    uint8_t timer_res;
    bool chan_up, chan_down;
    int chan_gpio;
    uint32_t chan_duty;
    uint32_t last_freq, last_duty; /* The live set_freq / set_duty pair. */
    bool updated;
    bool stopped;
    uint32_t idle_level;
} s_ledc;

esp_err_t ledc_timer_config(const ledc_timer_config_t *cfg)
{
    CHECK(cfg != NULL);
    if (cfg->deconfigure) {
        s_ledc.timer_up = false;
        s_ledc.timer_down = true;
        return ESP_OK;
    }
    CHECK(cfg->speed_mode == LEDC_LOW_SPEED_MODE); /* The S31 has no high-speed mode. */
    CHECK(cfg->timer_num == LEDC_TIMER_0);
    CHECK(cfg->clk_cfg == LEDC_USE_PLL_DIV_CLK); /* The 80 MHz source, as documented. */
    CHECK(cfg->freq_hz >= 1 && cfg->freq_hz <= 100000);
    CHECK(cfg->duty_resolution >= LEDC_TIMER_1_BIT && cfg->duty_resolution <= LEDC_TIMER_20_BIT);
    s_ledc.timer_up = true;
    s_ledc.timer_down = false;
    s_ledc.timer_freq = cfg->freq_hz;
    s_ledc.timer_res = (uint8_t)cfg->duty_resolution;
    return ESP_OK;
}

esp_err_t ledc_channel_config(const ledc_channel_config_t *cfg)
{
    CHECK(cfg != NULL);
    if (cfg->deconfigure) {
        s_ledc.chan_up = false;
        s_ledc.chan_down = true;
        return ESP_OK;
    }
    CHECK(cfg->gpio_num == 38); /* The tool's single pin. */
    CHECK(cfg->speed_mode == LEDC_LOW_SPEED_MODE);
    CHECK(cfg->channel == LEDC_CHANNEL_0);
    CHECK(cfg->timer_sel == LEDC_TIMER_0);
    CHECK(cfg->sleep_mode == LEDC_SLEEP_MODE_NO_ALIVE_NO_PD);
    s_ledc.chan_up = true;
    s_ledc.chan_down = false;
    s_ledc.stopped = false;
    s_ledc.chan_gpio = cfg->gpio_num;
    s_ledc.chan_duty = cfg->duty;
    return ESP_OK;
}

esp_err_t ledc_set_freq(ledc_mode_t speed_mode, ledc_timer_t timer_num, uint32_t freq_hz)
{
    (void)speed_mode;
    CHECK(timer_num == LEDC_TIMER_0 && freq_hz >= 1 && freq_hz <= 100000);
    s_ledc.last_freq = freq_hz;
    return ESP_OK;
}

esp_err_t ledc_set_duty(ledc_mode_t speed_mode, ledc_channel_t channel, uint32_t duty)
{
    (void)speed_mode;
    CHECK(channel == LEDC_CHANNEL_0);
    s_ledc.last_duty = duty;
    return ESP_OK;
}

esp_err_t ledc_update_duty(ledc_mode_t speed_mode, ledc_channel_t channel)
{
    (void)speed_mode;
    CHECK(channel == LEDC_CHANNEL_0);
    s_ledc.updated = true;
    return ESP_OK;
}

esp_err_t ledc_stop(ledc_mode_t speed_mode, ledc_channel_t channel, uint32_t idle_level)
{
    (void)speed_mode;
    CHECK(channel == LEDC_CHANNEL_0);
    s_ledc.stopped = true;
    s_ledc.idle_level = idle_level;
    return ESP_OK;
}

/* --- The fake RMT driver --- */

struct idf_rmt_channel {
    bool tx, rx;
    uint32_t resolution;
    bool enabled;
};

struct idf_rmt_encoder {
    int magic;
};

static struct idf_rmt_channel s_tx_chan, s_rx_chan;
static struct idf_rmt_encoder s_encoder_obj;

/* The last transmit, so a test can assert the loop and the packed symbol count. */
static size_t s_tx_nsyms;
static rmt_symbol_word_t s_tx_first;

/* The RX script table: one entry per RMT resolution the service may pick. The
 * fake rmt_receive serves the matching entry once (consuming it) by firing the
 * registered receive-done callback; an empty entry means the window times out,
 * which is how the service's slow-range fallback and idle detection behave. */
#define SIG_RX_SYM_MAX 48
static struct {
    uint32_t res_hz;
    rmt_symbol_word_t syms[SIG_RX_SYM_MAX];
    size_t n;
} s_rx_scripts[3];

static rmt_rx_done_callback_t s_rx_cb;
static void *s_rx_cb_user;

static void rx_script(uint32_t res_hz, const rmt_symbol_word_t *syms, size_t n)
{
    CHECK(n <= SIG_RX_SYM_MAX);
    for (size_t i = 0; i < 3; i++) {
        if (s_rx_scripts[i].n != 0) {
            continue;
        }
        s_rx_scripts[i].res_hz = res_hz;
        s_rx_scripts[i].n = n;
        memcpy(s_rx_scripts[i].syms, syms, n * sizeof(*syms));
        return;
    }
    CHECK(!"script table full");
}

static void rx_scripts_clear(void)
{
    for (size_t i = 0; i < 3; i++) {
        s_rx_scripts[i].n = 0;
    }
}

/* One symbol holding a half period: high for `half_ticks`, then low. */
static rmt_symbol_word_t half_wave(uint16_t half_ticks)
{
    rmt_symbol_word_t s = { .val = 0 };
    s.level0 = 1;
    s.duration0 = half_ticks;
    s.level1 = 0;
    s.duration1 = half_ticks;
    return s;
}

esp_err_t rmt_new_tx_channel(const rmt_tx_channel_config_t *cfg, rmt_channel_handle_t *out)
{
    CHECK(cfg != NULL && out != NULL);
    CHECK(cfg->gpio_num == 38);
    CHECK(cfg->resolution_hz == 1000000); /* 1 tick = 1 us, as documented. */
    CHECK(cfg->flags.with_dma);           /* The symbol buffer outgrows the memory. */
    s_tx_chan = (struct idf_rmt_channel) {
        .tx = true
    };
    *out = &s_tx_chan;
    return ESP_OK;
}

esp_err_t rmt_new_rx_channel(const rmt_rx_channel_config_t *cfg, rmt_channel_handle_t *out)
{
    CHECK(cfg != NULL && out != NULL);
    CHECK(cfg->gpio_num == 38);
    CHECK(cfg->mem_block_symbols == SIG_RX_SYM_MAX);
    CHECK(cfg->resolution_hz == 10000u || cfg->resolution_hz == 1000000u ||
          cfg->resolution_hz == 10000000u);
    s_rx_chan = (struct idf_rmt_channel) {
        .rx = true,
        .resolution = cfg->resolution_hz,
    };
    *out = &s_rx_chan;
    return ESP_OK;
}

esp_err_t rmt_new_copy_encoder(const rmt_copy_encoder_config_t *cfg, rmt_encoder_handle_t *out)
{
    (void)cfg;
    CHECK(out != NULL);
    *out = &s_encoder_obj;
    return ESP_OK;
}

esp_err_t rmt_del_encoder(rmt_encoder_handle_t encoder)
{
    CHECK(encoder == &s_encoder_obj);
    return ESP_OK;
}

esp_err_t rmt_enable(rmt_channel_handle_t channel)
{
    CHECK(channel == &s_tx_chan || channel == &s_rx_chan);
    channel->enabled = true;
    return ESP_OK;
}

esp_err_t rmt_disable(rmt_channel_handle_t channel)
{
    CHECK(channel == &s_tx_chan || channel == &s_rx_chan);
    channel->enabled = false;
    return ESP_OK;
}

esp_err_t rmt_del_channel(rmt_channel_handle_t channel)
{
    CHECK(channel == &s_tx_chan || channel == &s_rx_chan);
    *channel = (struct idf_rmt_channel) {
        0
    };
    return ESP_OK;
}

esp_err_t rmt_transmit(rmt_channel_handle_t tx_channel, rmt_encoder_handle_t encoder,
                       const void *payload, size_t payload_bytes,
                       const rmt_transmit_config_t *config)
{
    CHECK(tx_channel == &s_tx_chan && tx_channel->enabled);
    CHECK(encoder == &s_encoder_obj);
    CHECK(config->loop_count == -1); /* The gap inside the symbols sets the rate. */
    CHECK(payload != NULL && payload_bytes % sizeof(rmt_symbol_word_t) == 0);
    s_tx_nsyms = payload_bytes / sizeof(rmt_symbol_word_t);
    CHECK(s_tx_nsyms <= 320); /* The service's symbol buffer bound. */
    if (s_tx_nsyms > 0) {
        s_tx_first = ((const rmt_symbol_word_t *)payload)[0];
    }
    return ESP_OK;
}

esp_err_t rmt_receive(rmt_channel_handle_t rx_channel, void *buffer, size_t buffer_size,
                      const rmt_receive_config_t *config)
{
    CHECK(rx_channel == &s_rx_chan && rx_channel->rx && rx_channel->enabled);
    CHECK(buffer != NULL && buffer_size >= SIG_RX_SYM_MAX * sizeof(rmt_symbol_word_t));
    CHECK(config->signal_range_min_ns == 100);
    CHECK(config->flags.en_partial_rx);
    for (size_t i = 0; i < 3; i++) {
        if (s_rx_scripts[i].n == 0 || s_rx_scripts[i].res_hz != rx_channel->resolution) {
            continue;
        }
        const size_t n = s_rx_scripts[i].n;
        memcpy(buffer, s_rx_scripts[i].syms, n * sizeof(rmt_symbol_word_t));
        s_rx_scripts[i].n = 0; /* Consume once: the next attempt times out. */
        CHECK(s_rx_cb != NULL);
        const rmt_rx_done_event_data_t edata = {
            .received_symbols = buffer,
            .num_symbols = n,
        };
        (void)s_rx_cb(rx_channel, &edata, s_rx_cb_user);
        break;
    }
    return ESP_OK;
}

esp_err_t rmt_rx_register_event_callbacks(rmt_channel_handle_t rx_channel,
                                          const rmt_rx_event_callbacks_t *cbs, void *user_data)
{
    CHECK(rx_channel == &s_rx_chan && cbs != NULL && cbs->on_recv_done != NULL);
    s_rx_cb = cbs->on_recv_done;
    s_rx_cb_user = user_data;
    return ESP_OK;
}

/* --- The fake GPTIMER driver --- */

struct idf_gptimer {
    bool enabled, started;
    uint64_t alarm;
};

static struct idf_gptimer s_gate_obj;

esp_err_t gptimer_new_timer(const gptimer_config_t *cfg, gptimer_handle_t *out)
{
    CHECK(cfg != NULL && out != NULL);
    CHECK(cfg->clk_src == GPTIMER_CLK_SRC_DEFAULT);
    CHECK(cfg->direction == GPTIMER_COUNT_UP);
    CHECK(cfg->resolution_hz == 1000000); /* 1 count = 1 us, matching the windows. */
    s_gate_obj = (struct idf_gptimer) {
        0
    };
    *out = &s_gate_obj;
    return ESP_OK;
}

esp_err_t gptimer_del_timer(gptimer_handle_t timer)
{
    CHECK(timer == &s_gate_obj);
    *timer = (struct idf_gptimer) {
        0
    };
    return ESP_OK;
}

esp_err_t gptimer_register_event_callbacks(gptimer_handle_t timer,
                                           const gptimer_event_callbacks_t *cbs,
                                           void *user_data)
{
    (void)user_data;
    CHECK(timer == &s_gate_obj && cbs != NULL && cbs->on_alarm != NULL);
    return ESP_OK;
}

esp_err_t gptimer_set_alarm_action(gptimer_handle_t timer,
                                   const gptimer_alarm_config_t *config)
{
    CHECK(timer == &s_gate_obj && config != NULL);
    s_gate_obj.alarm = config->alarm_count;
    return ESP_OK;
}

esp_err_t gptimer_enable(gptimer_handle_t timer)
{
    CHECK(timer == &s_gate_obj);
    timer->enabled = true;
    return ESP_OK;
}

esp_err_t gptimer_disable(gptimer_handle_t timer)
{
    CHECK(timer == &s_gate_obj);
    timer->enabled = false;
    return ESP_OK;
}

esp_err_t gptimer_start(gptimer_handle_t timer)
{
    CHECK(timer == &s_gate_obj && timer->enabled);
    timer->started = true;
    return ESP_OK;
}

esp_err_t gptimer_stop(gptimer_handle_t timer)
{
    CHECK(timer == &s_gate_obj);
    timer->started = false;
    return ESP_OK;
}

/* --- The record ring and the helpers --- */

static uint8_t s_ring[8192];
static app_record_handle_t s_record;
static uint64_t s_cursor;

/* One binary output entry, R3/R8: freq u32 LE Hz then duty u16 LE in tenths. */
static void expect_in(uint32_t freq, uint32_t tenths)
{
    app_record_entry_t entry;
    uint8_t buf[APP_RECORD_MAX_PAYLOAD]; /* app_record_read() refuses smaller caps. */
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_OK);
    CHECK(entry.source == APP_RECORD_SRC_PWM);
    CHECK(entry.kind == APP_RECORD_KIND_IN);
    CHECK(entry.len == 6);
    CHECK(buf[0] == (uint8_t)(freq & 0xFF) && buf[1] == (uint8_t)((freq >> 8) & 0xFF) &&
          buf[2] == (uint8_t)((freq >> 16) & 0xFF) && buf[3] == (uint8_t)((freq >> 24) & 0xFF));
    CHECK(buf[4] == (uint8_t)(tenths & 0xFF) && buf[5] == (uint8_t)((tenths >> 8) & 0xFF));
    s_cursor = entry.next;
}

static void expect_event(const char *text)
{
    app_record_entry_t entry;
    uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_OK);
    CHECK(entry.source == APP_RECORD_SRC_PWM);
    CHECK(entry.kind == APP_RECORD_KIND_EVENT);
    CHECK(entry.len == strlen(text));
    CHECK(memcmp(buf, text, entry.len) == 0);
    s_cursor = entry.next;
}

/* --- The brief's pinned rows: the portable core --- */

/* pwm_valid: 1 Hz ok, 100 kHz ok, 0 false, 100001 false;
 * duty 0 ok, 100000 ok, 100001 false. */
static void test_pwm_valid_rows(void)
{
    CHECK(app_signal_pwm_valid(1, 50000));
    CHECK(app_signal_pwm_valid(100000, 50000));
    CHECK(!app_signal_pwm_valid(0, 50000));
    CHECK(!app_signal_pwm_valid(100001, 50000));
    CHECK(app_signal_pwm_valid(1000, 0));
    CHECK(app_signal_pwm_valid(1000, 100000));
    CHECK(!app_signal_pwm_valid(1000, 100001));
}

/* pattern: 1 run ok; 257 runs false; run duration 0 false; total > 10 s false;
 * repeat 0 false, 10001 false. */
static void test_pattern_rows(void)
{
    static const app_sig_run_t one[1] = { { 1, 10 } };
    static app_sig_run_t many[257];
    for (size_t i = 0; i < 257; i++) {
        many[i] = (app_sig_run_t) {
            .level = 1, .duration_us = 1
        };
    }
    CHECK(app_signal_pattern_valid(one, 1));
    CHECK(!app_signal_pattern_valid(NULL, 0));
    CHECK(!app_signal_pattern_valid(NULL, 1));
    CHECK(app_signal_pattern_valid(many, 256)); /* The top of the run bound. */
    CHECK(!app_signal_pattern_valid(many, 257));
    static const app_sig_run_t zero_dur[2] = { { 1, 0 }, { 1, 10 } };
    CHECK(!app_signal_pattern_valid(zero_dur, 2));
    static const app_sig_run_t bad_level[1] = { { 2, 10 } };
    CHECK(!app_signal_pattern_valid(bad_level, 1));
    static const app_sig_run_t over_10s[2] = { { 1, 10000000 }, { 1, 1 } };
    CHECK(!app_signal_pattern_valid(over_10s, 2));
    static const app_sig_run_t exact_10s[1] = { { 1, 10000000 } };
    CHECK(app_signal_pattern_valid(exact_10s, 1)); /* Exactly 10 s is still legal. */
    static const app_sig_run_t under_min[1] = { { 1, 9 } };
    CHECK(!app_signal_pattern_valid(under_min, 1)); /* Total below 10 us. */
    /* The repeat row the pattern bound carries: 1..10000 Hz. */
    CHECK(app_signal_repeat_valid(1));
    CHECK(app_signal_repeat_valid(10000));
    CHECK(!app_signal_repeat_valid(0));
    CHECK(!app_signal_repeat_valid(10001));
    /* The repeat period must cover the pattern total. */
    CHECK(app_signal_repeat_fits(1000, 1000));  /* 1 ms total at 1 kHz: exactly fits. */
    CHECK(!app_signal_repeat_fits(2000, 1000)); /* 0.5 ms period would overlap. */
    CHECK(app_signal_repeat_fits(1, 1000000));
    CHECK(!app_signal_repeat_fits(1, 1000001));
}

/* mode_switch: PWM->FREQ returns PWM (must stop); FREQ->FREQ returns NONE. */
static void test_mode_switch_rows(void)
{
    CHECK(app_signal_mode_switch(APP_SIG_MODE_PWM, APP_SIG_MODE_FREQ) == APP_SIG_MODE_PWM);
    CHECK(app_signal_mode_switch(APP_SIG_MODE_FREQ, APP_SIG_MODE_FREQ) == APP_SIG_MODE_NONE);
    CHECK(app_signal_mode_switch(APP_SIG_MODE_NONE, APP_SIG_MODE_PWM) == APP_SIG_MODE_NONE);
    CHECK(app_signal_mode_switch(APP_SIG_MODE_PWM, APP_SIG_MODE_PWM) == APP_SIG_MODE_NONE);
    CHECK(app_signal_mode_switch(APP_SIG_MODE_RMT, APP_SIG_MODE_PWM) == APP_SIG_MODE_RMT);
}

/* The LEDC duty-resolution reality the README documents: 0.1 % steps (res 10) fit
 * 76.3 Hz..78.4 kHz, 100 kHz forces res 9 (0.2 % steps), 1 Hz needs res 17. */
static void test_ledc_reality_rows(void)
{
    CHECK(app_signal_ledc_res(1000) == 10);
    CHECK(app_signal_ledc_res(78431) == 10); /* The last frequency res 10 fits. */
    CHECK(app_signal_ledc_res(78432) == 9);  /* One Hz too fast: 0.2 % steps. */
    CHECK(app_signal_ledc_res(100000) == 9);
    CHECK(app_signal_ledc_res(76) == 11);    /* Just below the res-10 floor. */
    CHECK(app_signal_ledc_res(1) == 17);     /* The divider needs 17 bits at 1 Hz. */
    /* The raw duty rounds to the resolution in force. */
    CHECK(app_signal_duty_raw(50000, 10) == 512);
    CHECK(app_signal_duty_raw(100000, 9) == 512);
    CHECK(app_signal_duty_raw(99999, 10) == 1024);
    CHECK(app_signal_duty_raw(1, 10) == 0);
    /* The frequency maths: two complete periods of a synthetic 50 Hz / 50 % signal. */
    static const app_sig_edge_t edges[6] = {
        { 1, 10 }, { 0, 10 }, { 1, 10 }, { 0, 10 }, { 1, 10 }, { 0, 10 },
    };
    app_signal_freq_t f;
    CHECK(app_signal_freq_calc(edges, 6, 1000, &f));
    CHECK(f.hz == 50);
    CHECK(f.duty_millipct == 50000);
    static const app_sig_edge_t short_cap[2] = { { 1, 10 }, { 0, 10 } };
    CHECK(!app_signal_freq_calc(short_cap, 2, 1000, &f)); /* One period: no average. */
    CHECK(!app_signal_freq_calc(NULL, 0, 1000, &f));
    /* A level outlasting the 15-bit symbol field is saturation, not a reading. */
    static const app_sig_edge_t sat[1] = { { 1, 32767 } };
    static const app_sig_edge_t almost[1] = { { 1, 32766 } };
    CHECK(app_signal_rx_saturated(sat, 1));
    CHECK(!app_signal_rx_saturated(almost, 1));
    /* The stability rule: within 2 % of the larger reading, nothing to compare first. */
    CHECK(!app_signal_freq_stable(0, 1000));
    CHECK(app_signal_freq_stable(1000, 1000));
    CHECK(app_signal_freq_stable(1000, 1020));
    CHECK(!app_signal_freq_stable(1000, 1021));
    CHECK(app_signal_freq_stable(1000, 980));
}

/* --- The service on the faked drivers --- */

/* Start/stop lifecycle: the {38} grant, the PWM output up at the defaults, the live
 * set, and the pinned rule that a stop clears the output state in the snapshot. */
static void test_pwm_lifecycle_records(void)
{
    CHECK(app_signal_start() == ESP_OK);
    CHECK(app_pins_is_running(APP_PIN_TOOL_PWM));
    app_pins_grant_t grants[APP_PIN_TOOL_COUNT];
    CHECK(app_pins_snapshot(grants, APP_PIN_TOOL_COUNT) == APP_PIN_TOOL_COUNT);
    CHECK(grants[APP_PIN_TOOL_PWM].running && !grants[APP_PIN_TOOL_PWM].degraded);
    CHECK(grants[APP_PIN_TOOL_PWM].npins == 1 && grants[APP_PIN_TOOL_PWM].pins[0] == 38);
    CHECK(s_ledc.timer_up && s_ledc.timer_freq == 1000 && s_ledc.timer_res == 10);
    CHECK(s_ledc.chan_up && s_ledc.chan_gpio == 38 && s_ledc.chan_duty == 512);
    app_signal_state_t st;
    app_signal_snapshot(&st);
    CHECK(st.running && st.mode == APP_SIG_MODE_PWM);
    CHECK(st.freq_hz == 1000 && st.duty_millipct == 50000);
    expect_in(1000, 500); /* R8: 50.0 % records as 500 tenths. */

    /* A live set moves the divider and the duty counter; nothing is re-bound. */
    CHECK(app_signal_pwm_set(10000, 25000) == ESP_OK);
    CHECK(s_ledc.last_freq == 10000 && s_ledc.last_duty == 256 && s_ledc.updated);
    CHECK(app_signal_pwm_set(0, 50000) == ESP_ERR_INVALID_ARG);
    CHECK(app_signal_pwm_set(100001, 50000) == ESP_ERR_INVALID_ARG);
    CHECK(app_signal_pwm_set(1000, 100001) == ESP_ERR_INVALID_ARG);

    /* Stop: the output rests low, the grant goes, and the snapshot clears. */
    CHECK(app_signal_stop() == ESP_OK);
    CHECK(!app_pins_is_running(APP_PIN_TOOL_PWM));
    CHECK(s_ledc.stopped && s_ledc.idle_level == 0);
    CHECK(s_ledc.chan_down && s_ledc.timer_down);
    app_signal_snapshot(&st);
    /* "Stop clears output state in snapshot": the running flag and the measurement
     * readout clear, while the mode and the settings survive (the ADC pattern). */
    CHECK(!st.running && st.mode == APP_SIG_MODE_PWM);
    CHECK(st.freq.hz == 0 && st.freq.duty_millipct == 0 && !st.freq.stable);
    CHECK(st.freq_hz == 10000 && st.duty_millipct == 25000);
    expect_in(0, 0);
    CHECK(app_signal_stop() == ESP_OK); /* A repeated stop is not an error. */
}

/* The mode switch while running stops the previous output first (the pinned rule),
 * and the frequency counter reads a scripted signal through the measurement seam. */
static void test_freq_mode_switch_and_measure(void)
{
    app_signal_state_t st;
    CHECK(app_signal_start() == ESP_OK); /* PWM resumes the last set: 10 kHz / 25 %. */
    expect_in(10000, 250);
    CHECK(app_signal_set_mode(APP_SIG_MODE_FREQ) == ESP_OK);
    CHECK(s_ledc.stopped); /* PWM->FREQ: the PWM output stopped first. */
    expect_in(0, 0);
    expect_event("mode freq");
    expect_in(0, 0); /* The start entry: the counter has not measured yet. */
    CHECK(s_rx_chan.rx && s_rx_chan.resolution == 1000000);
    CHECK(s_gate_obj.enabled);

    /* A 1 kHz / 50 % signal scripted at the middle range (1 us ticks, 500-tick
     * halves) reads back exactly; two identical readings are stable. */
    rmt_symbol_word_t wave[12];
    for (size_t i = 0; i < 12; i++) {
        wave[i] = half_wave(500);
    }
    rx_script(1000000, wave, 12);
    app_signal_freq_measure();
    app_signal_freq_t f;
    app_signal_freq_read(&f);
    CHECK(f.hz == 1000 && f.duty_millipct == 50000 && !f.stable);
    CHECK(s_gate_obj.alarm == 60000); /* The middle-range window is 60 ms. */
    rx_script(1000000, wave, 12);
    app_signal_freq_measure();
    app_signal_freq_read(&f);
    CHECK(f.hz == 1000 && f.stable);

    /* Stop: the readout does not outlive the tool, and the counter comes down. */
    CHECK(app_signal_stop() == ESP_OK);
    expect_in(0, 0);
    app_signal_snapshot(&st);
    CHECK(!st.running && st.freq.hz == 0 && !st.freq.stable);
    CHECK(!s_rx_chan.rx && !s_gate_obj.enabled);

    /* The publish gate at the measure seam: a measurement cycle that runs after the
     * stop must not repopulate the readout (the tool is not running and the counter
     * is down). The cycle claims/gates under the lock, so this stays cleared. */
    app_signal_freq_measure();
    app_signal_snapshot(&st);
    CHECK(!st.running && st.freq.hz == 0 && !st.freq.stable);
}

/* The auto-range fallback: with nothing scripted at the middle range the window
 * times out and the slow range (100 us ticks) measures a 10 Hz signal. */
static void test_freq_falls_back_to_slow_range(void)
{
    CHECK(app_signal_start() == ESP_OK); /* FREQ: the mode was kept across the stop. */
    expect_in(0, 0);
    rx_scripts_clear(); /* The middle range sees nothing and times out. */
    rmt_symbol_word_t wave[6];
    for (size_t i = 0; i < 6; i++) {
        wave[i] = half_wave(500); /* 500 ticks at 10 kHz = 50 ms: a 10 Hz signal. */
    }
    rx_script(10000, wave, 6);
    app_signal_freq_measure();
    app_signal_freq_t f;
    app_signal_freq_read(&f);
    CHECK(f.hz == 10);
    CHECK(f.duty_millipct == 50000);
    CHECK(s_rx_chan.resolution == 10000); /* The fallback recreated the channel. */
    CHECK(app_signal_stop() == ESP_OK);
    expect_in(0, 0);
}

/* RMT playback and the B1 recording coverage at the max legal pattern payload:
 * 256 runs of 3906 us (999936 us total) at 1 Hz, the repeat period just covering
 * the total — the largest pattern the bounds allow. */
static void test_rmt_pattern_records(void)
{
    CHECK(app_signal_set_mode(APP_SIG_MODE_RMT) == ESP_OK);
    expect_event("mode rmt");
    /* RMT start without a pattern fails loudly and takes nothing. */
    CHECK(app_signal_start() == ESP_ERR_INVALID_STATE);
    CHECK(!app_pins_is_running(APP_PIN_TOOL_PWM));

    static app_sig_run_t big[257];
    for (size_t i = 0; i < 257; i++) {
        big[i] = (app_sig_run_t) {
            .level = (uint8_t)(!(i & 1)), .duration_us = 3906
        };
    }
    CHECK(app_signal_pattern_set(big, 256, 1) == ESP_OK);
    CHECK(!app_signal_pattern_valid(big, 257)); /* The run bound holds at 256. */
    CHECK(app_signal_pattern_set(big, 257, 1) == ESP_ERR_INVALID_ARG);
    CHECK(app_signal_pattern_set(big, 1, 0) == ESP_ERR_INVALID_ARG);     /* Repeat low. */
    CHECK(app_signal_pattern_set(big, 1, 10001) == ESP_ERR_INVALID_ARG); /* Repeat high. */
    /* A repeat period shorter than the pattern total would overlap itself. */
    static const app_sig_run_t overlap[2] = { { 1, 1000 }, { 0, 1000 } };
    CHECK(app_signal_pattern_set(overlap, 2, 1000) == ESP_ERR_INVALID_ARG);

    CHECK(app_signal_start() == ESP_OK);
    CHECK(s_tx_chan.tx && s_tx_chan.enabled);
    /* 256 run segments plus the 64 us gap segment, packed two per symbol. */
    CHECK(s_tx_nsyms == 129);
    CHECK(s_tx_first.level0 == 1 && s_tx_first.duration0 == 3906);
    CHECK(s_tx_first.level1 == 0 && s_tx_first.duration1 == 3906);
    expect_in(1, 0); /* The start entry carries the repeat rate as the "frequency". */

    /* A live pattern change re-arms the channel without a restart. */
    static const app_sig_run_t small[2] = { { 1, 500 }, { 0, 500 } };
    CHECK(app_signal_pattern_set(small, 2, 100) == ESP_OK);
    CHECK(s_tx_nsyms == 2); /* 2 run segments plus the 9 ms gap segment. */

    CHECK(app_signal_stop() == ESP_OK);
    CHECK(!s_tx_chan.tx);
    expect_in(0, 0);
    app_signal_state_t st;
    app_signal_snapshot(&st);
    CHECK(!st.running && st.pattern_runs == 2); /* The loaded pattern survives a stop. */
}

/* The mode stays selectable while stopped, and only the three real modes are. */
static void test_mode_back_to_pwm(void)
{
    CHECK(app_signal_set_mode(APP_SIG_MODE_PWM) == ESP_OK);
    expect_event("mode pwm");
    CHECK(app_signal_set_mode((app_sig_mode_t)0x7F) == ESP_ERR_INVALID_ARG);
    CHECK(app_signal_set_mode(APP_SIG_MODE_NONE) == ESP_ERR_INVALID_ARG);
    app_signal_state_t st;
    app_signal_snapshot(&st);
    CHECK(!st.running && st.mode == APP_SIG_MODE_PWM);
}

int main(void)
{
    const app_record_config_t config = { .buffer = s_ring, .capacity = sizeof(s_ring) };
    CHECK(app_record_create(&config, &s_record) == ESP_OK);
    CHECK(app_signal_setup(s_record) == ESP_OK);
    CHECK(app_signal_setup(s_record) == ESP_ERR_INVALID_STATE); /* Set up once. */

    RUN_TEST(test_pwm_valid_rows);
    RUN_TEST(test_pattern_rows);
    RUN_TEST(test_mode_switch_rows);
    RUN_TEST(test_ledc_reality_rows);
    RUN_TEST(test_pwm_lifecycle_records);
    RUN_TEST(test_freq_mode_switch_and_measure);
    RUN_TEST(test_freq_falls_back_to_slow_range);
    RUN_TEST(test_rmt_pattern_records);
    RUN_TEST(test_mode_back_to_pwm);

    app_record_entry_t entry;
    uint8_t buf[APP_RECORD_MAX_PAYLOAD];
    CHECK(app_record_read(s_record, s_cursor, &entry, buf, sizeof(buf)) == ESP_ERR_NOT_FOUND);
    CHECK(!app_pins_is_running(APP_PIN_TOOL_PWM));
    return 0;
}
