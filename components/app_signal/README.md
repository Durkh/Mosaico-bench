# app_signal

The bench signal tool: one output pin (GPIO38) with three exclusive modes —
**PWM** generator (1 Hz..100 kHz, 0..100 % duty in 0.1 % steps), **frequency
counter** (RMT edge capture gated by a GPTIMER, ~1 Hz..5 MHz with a stability
indicator) and **RMT pattern** playback (1..256 runs of level + microsecond
duration, repeated at 1 Hz..10 kHz). It depends on `app_record`, `app_pins`,
`app_web` (the tool table), the ESP-IDF `esp_driver_ledc`, `esp_driver_rmt` and
`esp_driver_gptimer` drivers, `esp_timer` and cJSON.

Starting one mode stops the previous one's output first; stopping the tool stops
the output and releases the pin. The `{38}` grant is exclusive and never
degraded, so there is no conflict path — a running tool simply refuses the
arbiter. The web server grants the pins before it calls the tool's start, so
`app_signal_start()` takes the grant itself only when nobody holds it yet (the
device scene path).

## Driver split

- **PWM**: LEDC (legacy API — the pinned IDF has no `ledc_new_channel` handle
  API), timer 0 / channel 0 matrixed to GPIO38, clock `LEDC_USE_PLL_DIV_CLK`
  (the 80 MHz REF_F80M — the fastest source keeps the divider window widest).
  The ESP32-S31 has no high-speed LEDC mode (`SOC_LEDC_SUPPORT_HS_MODE` is
  undefined), so only `LEDC_LOW_SPEED_MODE` exists.
- **Pattern**: RMT TX with a copy encoder, 1 tick = 1 µs so a run's
  `duration_us` is its tick count directly. Runs are cut into segments of at
  most 32767 ticks (the 15-bit symbol duration field) and two segments pack
  into one symbol; the idle gap that realizes the repeat period
  (`period − total`, held low) is appended inside the symbol stream, so the
  channel transmits with `loop_count = -1` and never needs a re-send. The
  channel uses DMA because the worst legal pattern (256 runs plus the 1 Hz
  repeat gap) exceeds the 48-word channel memory.
- **Frequency counter**: RMT RX captures edge-timed symbols while a GPTIMER
  gates the measurement window; the task converts the symbol stream to edge
  intervals and publishes `{hz, duty_millipct, stable}`.

## The LEDC duty-resolution reality (documented deviation)

The legacy LEDC divider is `clk / (freq · 2^res)` with 8 fractional bits, and
the driver rejects a divider ≤ 255 or > 262143. At 80 MHz that makes a
`(freq, resolution)` pair realizable exactly when

```
78126 <= freq · 2^res <= 80313725
```

The service picks the resolution per frequency (`app_signal_ledc_res`):

| Frequency            | Resolution | Duty step |
|----------------------|-----------|-----------|
| 76.3 Hz .. 78.4 kHz  | 10        | 0.1 %     |
| above 78.4 kHz       | 9         | 0.2 %     |
| below 76.3 Hz        | 11 .. 20  | finer than 0.1 % |

The API still accepts and validates duty in 0.1 % steps everywhere; the raw
duty is rounded to the resolution in force (`app_signal_duty_raw`). The honest
gap: **at the 100 kHz top end the duty step is 0.2 %, not 0.1 %**, because the
80 MHz divider cannot realize 0.1 % steps there. Frequency accuracy is the
divider's own (sub-0.1 % at these ratios); the page shows the set values, not
the rounded raw ones.

**LEDC over MCPWM:** the brief allows LEDC with this reality documented and
permits swapping to MCPWM only if measurement quality demands it. This tool is
output-only (no dead-time, complementary or fault inputs to justify MCPWM),
and the legacy LEDC API is stable in the pinned IDF, so LEDC stays. The
frequency counter does not depend on LEDC at all.

## Frequency counter ranges

Three RMT RX resolutions overlap so any signal in 1 Hz..5 MHz lands in one:

| Ticks        | Window        | Covers          |
|--------------|---------------|-----------------|
| 100 µs       | 3.2 s         | ~1 Hz .. 4.5 kHz |
| 1 µs         | 60 ms         | 400 Hz .. 400 kHz |
| 100 ns       | 60 ms         | 400 Hz .. 5 MHz |

The task measures the middle range first, falls back to the slow range when the
signal is too slow to edge inside it, and refines with the fast range above
400 kHz. `signal_range_max_ns` is the idle detector: a level held longer than
the bound ends the receive, so a floating pin reads as "no signal" instead of
hanging the window. A measurement is `stable` when the last two agreed within
2 %. The readout does not outlive the tool: stop clears it.

## Decisions

- **Repeat validation lives in `pattern_set`.** The brief's
  `app_signal_pattern_valid(runs, n)` carries no repeat parameter, so the repeat
  bounds (1..10000 Hz) and the rule that the repeat period is not shorter than
  the pattern total (the pattern would overlap itself) are enforced by
  `app_signal_pattern_set(runs, n, repeat_hz)`, which is the only entry point
  that sees both.
- **Stop records a constant zero marker.** Every stop appends the binary output
  entry `freq 0, duty 0` (rendered `pwm 0 Hz duty 0.0%`) regardless of mode, so
  the ledger always shows a clean stop line.
- **The snapshot clears the output state on stop, keeps the settings** (the
  pinned row): `running` drops and the measurement readout zeroes, while the
  mode, the last PWM pair and the loaded pattern survive — the same split the
  ADC snapshot makes between its rate/channel settings and its live readings.
  A viewer shows the output only while `running`, and can still edit or display
  the settings while the tool is down.

## Recording (R3/R8)

Output start and stop are binary `KIND_IN` entries from
`APP_RECORD_SRC_PWM` (5): six bytes, frequency u32 LE in Hz then duty u16 LE in
**tenths of a percent** (R8 converts the 0.1 % steps, `duty_millipct / 100`),
rendered by `app_record_tools`' `render_pwm` as `pwm N Hz duty X.Y%`. Mode
changes are `KIND_EVENT` text entries (`mode pwm`, `mode freq`, `mode rmt`),
passed through as UTF-8. A start entry carries the active mode's values: the
PWM pair, the frequency counter's last measurement, or the pattern's repeat
rate.

## Threading

The public API runs under the state lock. The frequency task (priority 3, below
the web viewers) is the single writer of the measurement; it takes the lock only
to claim a measurement cycle and to publish the result, so a slow 3.2 s window
never blocks the UI or web. The measurement cycle is exposed as
`app_signal_freq_measure()` (internal header) so the host test can drive it
directly with fake drivers.

Tearing the counter down is cooperative, because a window can run for seconds:
`stop()` and a mode switch away from FREQ never free the RMT RX channel or the
GPTIMER gate while a measurement is in flight. They request the task's stand-down
(`freq_stop`) and wait for the cycle to end (`freq_busy`) before tearing down,
and the task re-checks `running`/`mode`/`freq_stop` before publishing, so a
result produced after a stop is dropped and the readout never outlives the
counter. The RX-window wait is sliced so the task notices the stand-down
promptly instead of after the full window.

## Usage

```c
ESP_ERROR_CHECK(app_signal_setup(record)); /* once at boot; record may be NULL */

ESP_ERROR_CHECK(app_signal_start());       /* pins {38} + PWM up (default 1 kHz, 50 %) */
app_signal_pwm_set(10000, 25000);          /* 10 kHz at 25.0 %, live while running */
app_signal_set_mode(APP_SIG_MODE_FREQ);    /* stops PWM, starts the counter */
app_signal_freq_t f;
app_signal_freq_read(&f);                  /* {hz, duty_millipct, stable} */

const app_sig_run_t pat[] = { { 1, 500 }, { 0, 500 } };
ESP_ERROR_CHECK(app_signal_pattern_set(pat, 2, 100)); /* 10 ms pattern at 100 Hz */
ESP_ERROR_CHECK(app_signal_set_mode(APP_SIG_MODE_RMT));
app_signal_state_t st;
app_signal_snapshot(&st);                  /* readout 0 while stopped; settings kept */
ESP_ERROR_CHECK(app_signal_stop());
```

## Wiring help (shown on the device scene and the page)

- GPIO38 is the single output; the frequency counter measures the same pin, so
  loop the signal back when using PWM/pattern mode with the counter.
- The counter input is 3.3 V logic; never exceed 3.3 V, and keep leads short
  above 1 MHz.
- A floating input reads "no signal" (the idle detector ends the window);
  connect it to a known level when unused.
- Pattern runs hold the pin for whole microseconds; the smallest legal pattern
  total is 10 µs.
