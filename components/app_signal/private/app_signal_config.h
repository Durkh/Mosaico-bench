#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_signal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Portable pure-C core of the signal tool: the bound checks, the mode-switch rule and
 * the measurement maths. Nothing here touches ESP-IDF, so tests/host compiles it
 * directly (tests/host/test_signal_config.c pins the brief's rows). */

/* 1..APP_SIG_FREQ_MAX_HZ and 0..APP_SIG_DUTY_MAX_MILLIPCT (0.1 % steps). */
bool app_signal_pwm_valid(uint32_t freq_hz, uint32_t duty_millipct);

/* 1..APP_SIG_PATTERN_RUNS_MAX runs, every level 0 or 1, every duration >= 1 us and
 * the total within APP_SIG_PATTERN_TOTAL_MIN_US..APP_SIG_PATTERN_TOTAL_MAX_US. */
bool app_signal_pattern_valid(const app_sig_run_t *runs, size_t n);

/* The repeat rate bound the pattern row carries: 1..APP_SIG_REPEAT_MAX_HZ. Kept
 * separate from app_signal_pattern_valid() because the brief's signature validates
 * the runs only; app_signal_pattern_set() checks both. */
bool app_signal_repeat_valid(uint32_t repeat_hz);

/* The repeat period must not be shorter than the pattern total, or playback would
 * overlap itself. True when 1e6/repeat_hz >= total_us (integer-safe). */
bool app_signal_repeat_fits(uint32_t repeat_hz, uint32_t total_us);

/* The mode that must be stopped before starting `next`, or APP_SIG_MODE_NONE when
 * nothing was running: PWM->FREQ returns PWM, FREQ->FREQ returns NONE. */
app_sig_mode_t app_signal_mode_switch(app_sig_mode_t cur, app_sig_mode_t next);

/* --- LEDC duty reality (see the README) ---
 * The legacy LEDC divider is valid while 255 < (clk<<8)/(freq*2^res) <= 0x3FFFF with
 * clk = 80 MHz (REF_F80M), i.e. 78126 <= freq*2^res <= 80313725. 0.1 % duty steps
 * need res >= 10, which only fits up to ~78.4 kHz; at 100 kHz the best is res 9
 * (~0.2 % steps). Below ~76 Hz the divider would overflow, so the resolution grows
 * (res 17 at 1 Hz) — finer than 0.1 %, never coarser than the frequency allows. */

/* The duty resolution (bits, 1..20) to use for `freq_hz`: the widest resolution the
 * divider accepts, but never below 10 bits when the divider allows it. */
uint8_t app_signal_ledc_res(uint32_t freq_hz);

/* The raw duty count for `duty_millipct` at `res` bits, rounded:
 * round(millipct * 2^res / 100000). */
uint32_t app_signal_duty_raw(uint32_t duty_millipct, uint8_t res);

/* --- Frequency counter maths --- */

/* One measured edge interval: the input held `level` for `ticks` RMT clock ticks. */
typedef struct {
    uint8_t level;
    uint32_t ticks;
} app_sig_edge_t;

/* The RMT RX resolution candidates (Hz) for the 1 Hz..5 MHz counter, coarse to
 * fine: 10 kHz reads 0.15 Hz..5 kHz, 1 MHz reads 15 Hz..500 kHz, 10 MHz reads
 * 153 Hz..5 MHz. The service retries with the next candidate when a measurement
 * saturates a symbol or sees no edges at all. */
#define APP_SIG_RX_RES_COUNT 3
extern const uint32_t app_sig_rx_resolutions_hz[APP_SIG_RX_RES_COUNT];

/* True when any edge interval hit the 15-bit symbol maximum (32767 ticks): the
 * signal is slower than this resolution can span. */
bool app_signal_rx_saturated(const app_sig_edge_t *edges, size_t n);

/* Frequency and duty from the captured edge intervals. `tick_hz` is the RMT clock
 * resolution. hz counts complete periods between the first and last rising edge
 * (one-period quantisation); duty_millipct is the high-time share of the whole
 * capture. False when the capture holds fewer than two rising edges. */
bool app_signal_freq_calc(const app_sig_edge_t *edges, size_t n, uint64_t tick_hz,
                          app_signal_freq_t *out);

/* The stability rule: two readings agree when they are within 2 % of each other
 * (relative to the larger). The first reading has nothing to compare with. */
bool app_signal_freq_stable(uint32_t prev_hz, uint32_t hz);

#ifdef __cplusplus
}
#endif
