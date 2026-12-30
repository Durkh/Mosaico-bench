#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_record.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The PWM / frequency counter / RMT pattern tool: one output pin (GPIO38) with three
 * exclusive modes. Starting one mode stops the previous one, stopping the tool stops
 * the output and leaves the pin idle. The driver split (LEDC for PWM, RMT TX for
 * pattern playback, RMT RX + GPTIMER gate for the frequency counter) and the LEDC
 * duty-resolution reality are in the component README. */

typedef enum {
    APP_SIG_MODE_PWM = 0,
    APP_SIG_MODE_FREQ = 1,
    APP_SIG_MODE_RMT = 2,
    APP_SIG_MODE_NONE = 0xFF, /* Nothing running / no mode selected. */
} app_sig_mode_t;

/* Limits pinned by the task brief and the design spec. */
#define APP_SIG_FREQ_MIN_HZ          1u
#define APP_SIG_FREQ_MAX_HZ          100000u
#define APP_SIG_DUTY_MAX_MILLIPCT    100000u /* 100.0 % in 0.1 % steps. */
#define APP_SIG_PATTERN_RUNS_MIN     1u
#define APP_SIG_PATTERN_RUNS_MAX     256u
#define APP_SIG_PATTERN_TOTAL_MIN_US 10u
#define APP_SIG_PATTERN_TOTAL_MAX_US 10000000u /* 10 s. */
#define APP_SIG_REPEAT_MIN_HZ        1u
#define APP_SIG_REPEAT_MAX_HZ        10000u
#define APP_SIG_FREQ_COUNTER_MAX_HZ  5000000u /* The counter's verified-by-design top. */

/* One pattern run: the output holds `level` (0 or 1) for `duration_us` microseconds.
 * A pattern is 1..APP_SIG_PATTERN_RUNS_MAX runs whose total is
 * APP_SIG_PATTERN_TOTAL_MIN_US..APP_SIG_PATTERN_TOTAL_MAX_US. */
typedef struct {
    uint8_t level;
    uint32_t duration_us;
} app_sig_run_t;

/* One frequency-counter measurement. duty_millipct is in the same 0.1 % steps as the
 * PWM duty; stable is true when the last two measurements agreed closely enough. */
typedef struct {
    uint32_t hz;
    uint32_t duty_millipct;
    bool stable;
} app_signal_freq_t;

typedef struct {
    bool running;             /* The tool is started: the pin grant is held. */
    app_sig_mode_t mode;      /* The selected mode; kept across stop. */
    /* The tool's settings: they survive a stop, like the ADC's rate and channel
     * enables, so a viewer can show and edit them while the tool is down. */
    uint32_t freq_hz;         /* Last PWM frequency set. */
    uint32_t duty_millipct;   /* Last PWM duty set, 0.1 % steps. */
    uint32_t pattern_runs;    /* Runs in the loaded pattern (0 until one is loaded). */
    uint32_t pattern_total_us;
    uint32_t pattern_repeat_hz;
    /* The live output state: a stop clears it (running drops, the measurement
     * readout zeroes), so a viewer shows the output only while the tool runs. */
    app_signal_freq_t freq;   /* Most recent frequency-counter measurement. */
} app_signal_state_t;

/* Installs the record ring (borrowed; NULL records nothing) and the state lock.
 * ESP_ERR_INVALID_STATE if already set up; ESP_ERR_NO_MEM if the lock cannot be
 * created. No driver is touched until start(). */
esp_err_t app_signal_setup(app_record_handle_t record);

/* Takes the {38} grant and brings up the driver for the selected mode. PWM defaults
 * to 1 kHz at 50.0 %; RMT mode needs a pattern first (ESP_ERR_INVALID_STATE).
 * ESP_ERR_INVALID_STATE if not set up, already running or the pin is refused. */
esp_err_t app_signal_start(void);
/* Stops the output, tears the driver down and releases the grant; the snapshot's
 * output state (the running flag and the measurement readout) is cleared while the
 * settings (frequency, duty, pattern) and the mode are kept. A repeated stop is not
 * an error. */
esp_err_t app_signal_stop(void);

/* Selects the mode. Switching stops the previous mode's output first (a mode change
 * is recorded as a text EVENT); when the tool is running the new mode's output
 * starts right away. ESP_ERR_INVALID_ARG for an unknown mode. */
esp_err_t app_signal_set_mode(app_sig_mode_t mode);

/* Sets the PWM output frequency and duty. ESP_ERR_INVALID_ARG outside
 * 1..100000 Hz or 0..100000 milli-%. Applies live while PWM mode runs. */
esp_err_t app_signal_pwm_set(uint32_t freq_hz, uint32_t duty_millipct);

/* Loads a pattern for RMT playback. ESP_ERR_INVALID_ARG when the runs are invalid
 * (see app_sig_run_t), the repeat rate is outside 1..10000 Hz, or the repeat period
 * is shorter than the pattern total (the pattern would overlap itself). Applies
 * live while RMT mode runs. */
esp_err_t app_signal_pattern_set(const app_sig_run_t *runs, size_t n, uint32_t repeat_hz);

/* One frequency-counter measurement: fills out with the latest reading (hz 0 when
 * the counter has not measured yet). Safe in every mode; meaningful in FREQ mode. */
void app_signal_freq_read(app_signal_freq_t *out);

/* Fills out with the tool state; safe to call any time after setup. */
void app_signal_snapshot(app_signal_state_t *out);

#ifdef __cplusplus
}
#endif
