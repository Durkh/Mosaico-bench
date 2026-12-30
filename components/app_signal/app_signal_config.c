// SPDX-License-Identifier: Apache-2.0
/* The portable core of the signal tool: bound checks, the mode-switch rule and the
 * measurement maths. Pure C, no ESP-IDF, so tests/host/test_signal_config.c compiles
 * it directly and pins the brief's rows. The LEDC divider constants come from the
 * pinned ESP-IDF (esp_driver_ledc/src/ledc.c: LEDC_TIMER_DIV_NUM_MAX 0x3FFFF,
 * LEDC_LL_FRACTIONAL_MAX 255, 8 fractional bits) at the 80 MHz REF_F80M source. */
#include "app_signal_config.h"

const uint32_t app_sig_rx_resolutions_hz[APP_SIG_RX_RES_COUNT] = {
    10000u,     /* 100 us ticks: 0.15 Hz .. 5 kHz. */
    1000000u,   /* 1 us ticks: 15 Hz .. 500 kHz. */
    10000000u,  /* 100 ns ticks: 153 Hz .. 5 MHz. */
};

bool app_signal_pwm_valid(uint32_t freq_hz, uint32_t duty_millipct)
{
    return freq_hz >= APP_SIG_FREQ_MIN_HZ && freq_hz <= APP_SIG_FREQ_MAX_HZ &&
           duty_millipct <= APP_SIG_DUTY_MAX_MILLIPCT;
}

bool app_signal_pattern_valid(const app_sig_run_t *runs, size_t n)
{
    if (runs == NULL || n < APP_SIG_PATTERN_RUNS_MIN || n > APP_SIG_PATTERN_RUNS_MAX) {
        return false;
    }
    uint64_t total = 0;
    for (size_t i = 0; i < n; i++) {
        if (runs[i].level > 1 || runs[i].duration_us < 1) {
            return false;
        }
        total += runs[i].duration_us;
        if (total > APP_SIG_PATTERN_TOTAL_MAX_US) {
            return false; /* Stop early: the sum cannot shrink again. */
        }
    }
    return total >= APP_SIG_PATTERN_TOTAL_MIN_US;
}

bool app_signal_repeat_valid(uint32_t repeat_hz)
{
    return repeat_hz >= APP_SIG_REPEAT_MIN_HZ && repeat_hz <= APP_SIG_REPEAT_MAX_HZ;
}

bool app_signal_repeat_fits(uint32_t repeat_hz, uint32_t total_us)
{
    /* 1e6/repeat_hz >= total_us, cross-multiplied so no division is needed. */
    return (uint64_t)total_us * repeat_hz <= 1000000u;
}

app_sig_mode_t app_signal_mode_switch(app_sig_mode_t cur, app_sig_mode_t next)
{
    if (cur == APP_SIG_MODE_NONE || cur == next) {
        return APP_SIG_MODE_NONE; /* Nothing was running, or the mode did not change. */
    }
    return cur; /* The previous mode's output must be stopped first. */
}

uint8_t app_signal_ledc_res(uint32_t freq_hz)
{
    if (freq_hz == 0) {
        return 10; /* Callers validate; keep a sane default for the maths. */
    }
    const uint64_t f = freq_hz;
    /* res 10 gives the 0.1 % steps the UI offers; use it whenever the divider fits. */
    if (f * 1024u >= 78126u && f * 1024u <= 80313725u) {
        return 10;
    }
    if (f * 1024u > 80313725u) {
        /* Too fast for 10 bits: the widest resolution the divider still accepts. */
        for (int res = 9; res >= 1; res--) {
            if ((f << res) <= 80313725u) {
                return (uint8_t)res;
            }
        }
        return 1;
    }
    /* Too slow: grow the resolution until the divider fits (res 17 at 1 Hz). */
    for (int res = 11; res <= 20; res++) {
        if ((f << res) >= 78126u) {
            return (uint8_t)res;
        }
    }
    return 20;
}

uint32_t app_signal_duty_raw(uint32_t duty_millipct, uint8_t res)
{
    if (res > 20) {
        res = 20;
    }
    return (uint32_t)((((uint64_t)duty_millipct << res) + 50000u) / 100000u);
}

bool app_signal_rx_saturated(const app_sig_edge_t *edges, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (edges[i].ticks >= 32767u) { /* The 15-bit symbol field is exhausted. */
            return true;
        }
    }
    return false;
}

bool app_signal_freq_calc(const app_sig_edge_t *edges, size_t n, uint64_t tick_hz,
                          app_signal_freq_t *out)
{
    if (edges == NULL || n == 0 || out == NULL) {
        return false;
    }
    uint64_t total = 0;
    uint64_t high = 0;
    size_t rises = 0;
    uint64_t first_rise = 0;
    uint64_t last_rise = 0;
    uint64_t offset = 0;
    int prev_level = -1;
    for (size_t i = 0; i < n; i++) {
        total += edges[i].ticks;
        if (edges[i].level != 0) {
            high += edges[i].ticks;
        }
        if (prev_level == 0 && edges[i].level != 0) {
            if (rises == 0) {
                first_rise = offset;
            }
            last_rise = offset;
            rises++;
        }
        prev_level = edges[i].level == 0 ? 0 : 1;
        offset += edges[i].ticks;
    }
    if (rises < 2 || last_rise <= first_rise || total == 0) {
        return false; /* Fewer than two complete periods to average over. */
    }
    const uint64_t span = last_rise - first_rise;
    out->hz = (uint32_t)(((tick_hz * (rises - 1)) + span / 2) / span);
    out->duty_millipct = (uint32_t)((high * 100000u + total / 2) / total);
    return true;
}

bool app_signal_freq_stable(uint32_t prev_hz, uint32_t hz)
{
    if (prev_hz == 0 || hz == 0) {
        return false; /* The first reading has nothing to compare with. */
    }
    const uint32_t diff = prev_hz > hz ? prev_hz - hz : hz - prev_hz;
    const uint32_t larger = prev_hz > hz ? prev_hz : hz;
    return (uint64_t)diff * 50 <= larger; /* Within 2 % of the larger reading. */
}
