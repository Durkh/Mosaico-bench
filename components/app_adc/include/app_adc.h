// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_record.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The ADC voltmeter tool: the on-chip SAR as a live multi-channel voltmeter plus a
 * triggered time-series capture. Pins, the degraded-start rule, the driver split
 * (oneshot for live, continuous DMA for capture) and the calibration reality are in
 * the component README. Logical channels 0..3 map to GPIO 46/47/48/53; channel 3
 * (GPIO53) is ADC2 and interferes with Wi-Fi, so it is never enabled by default. */

#define APP_ADC_CHANNEL_COUNT 4 /* Logical channels 0..3 = GPIO 46/47/48/53. */

/* One trigger configuration; the capture core searches for it. edge: 0 rising
 * (prev < level && cur >= level), 1 falling (prev > level && cur <= level). pre/post
 * are frame counts, so the stored window is pre frames before the trigger, the trigger
 * frame itself, and post frames after it. channel is the plane index of the watched
 * channel within the capture (see app_adc_state_t.capture_map), not a GPIO. */
typedef struct {
    uint8_t channel;
    uint16_t level; /* Threshold in raw sample units. */
    uint8_t edge;   /* 0 rising, 1 falling. */
    uint32_t pre;
    uint32_t post;
} app_adc_trigger_t;

typedef enum {
    APP_ADC_CAPTURE_IDLE = 0,
    APP_ADC_CAPTURE_ARMED,     /* Waiting for the trigger. */
    APP_ADC_CAPTURE_CAPTURING, /* Trigger seen, filling the post window. */
    APP_ADC_CAPTURE_DONE,      /* Window complete or stopped early. */
} app_adc_capture_state_t;

/* One raw sample as whole millivolts under the documented model for this target,
 * clamped to +-2000. The pinned IDF documents the S31 input range as -2 V..+2 V with
 * the 0 V mid-scale code 2196 and the full-scale weighted sum 4393 (esp_adc
 * adc_oneshot.h / adc_continuous.h notes; S31 test app ADC_TEST_LOW_VAL 2196 /
 * ADC_TEST_HIGH_VAL 4393; hal/adc_types.h), so:
 *   P-side (odd SAR channel):  mv =  (2*raw - 4393) * 2000 / 4393
 *   N-side (even SAR channel): mv = -(2*raw - 4393) * 2000 / 4393
 * Even SAR channels are N-side and the IDF documents their raw data as polarity
 * inverted (raw 0 <-> +2 V, raw 4393 <-> -2 V; S31 test app: high -> 0, low -> 2196).
 * For this tool's pins that means logical ch0 (GPIO46 -> ADC1_CH4) and ch2
 * (GPIO48 -> ADC1_CH6) are N-side; ch1 (ADC1_CH5) and ch3 (ADC2_CH3) are P-side.
 * 0 V lands on raw 2196 for both polarities (2*2196 = 4392 ~= 4393, so the integer
 * formula truncates to 0 mV there). This is the documented model, not measured
 * silicon: Task 11 characterizes the real transfer function on hardware and replaces
 * it if the silicon disagrees. Until then the snapshot stays calibrated=false. */
int16_t app_adc_raw_to_mv(int raw, bool n_side);

/* Live sampling limits. The default ~10 S/s per channel keeps the SAR idle most of the
 * time; 200 S/s is the top of the justifiable range for oneshot reads with averaging.
 * The capture rate is a combined conversion ceiling, not a per-channel rate; see the
 * README for why the UI caps it below the DMA's theoretical maximum. */
#define APP_ADC_RATE_MIN_HZ         1u
#define APP_ADC_RATE_DEFAULT_HZ     10u
#define APP_ADC_RATE_MAX_HZ         200u
#define APP_ADC_CAPTURE_RATE_MAX_HZ 80000u
/* The capture window is reserved in PSRAM at arm time; a fixed ceiling keeps the
 * reservation bounded and the NO_MEM path honest. */
#define APP_ADC_CAPTURE_MAX_BYTES   (256u * 1024u)

typedef struct {
    bool enabled; /* User intent (set_channel_enabled). */
    bool hold;    /* Freeze this channel's displayed value. */
    bool active;  /* enabled and its pin is granted; derived, for display. */
    /* Millivolts under the documented model below: the range is -2000..+2000, so
     * these are signed. A grounded pin reads 0 on every polarity. */
    int16_t mv;
    int16_t min_mv;
    int16_t max_mv;
    int16_t mean_mv;
} app_adc_channel_t;

typedef struct {
    bool running; /* The tool is started: the pins are granted and the SAR is up. */
    app_adc_channel_t ch[APP_ADC_CHANNEL_COUNT];
    uint32_t rate_hz;
    uint8_t averaging;    /* 1, 4, 16 or 64 conversions averaged per sample. */
    bool calibrated;      /* False on ESP32-S31: it ships no calibration scheme. */
    uint32_t autolog_ms;  /* Live-value auto-log interval; 0 = off (the default). */

    /* The most recent capture. capture_map[i] is the logical channel of plane i; the
     * first capture_channels entries are valid. The counters/stats mirror the capture
     * core so a viewer never has to read the buffer itself. */
    app_adc_capture_state_t capture_state;
    uint32_t capture_rate_hz;
    uint8_t capture_channels;
    uint8_t capture_map[APP_ADC_CHANNEL_COUNT];
    uint64_t capture_fed;
    uint64_t capture_captured;
    uint64_t capture_dropped;
    bool capture_partial;
    size_t capture_trigger_index;
} app_adc_state_t;

/* Installs the record ring (borrowed; NULL records nothing) and creates the sampler and
 * capture tasks. ESP_ERR_INVALID_STATE if already set up; ESP_ERR_NO_MEM if a task or
 * the lock cannot be created. */
esp_err_t app_adc_setup(app_record_handle_t record);
/* Takes the {46,47}(+{48,53} when free) grant and brings the oneshot unit up. Against a
 * running SPI this SUCCEEDS DEGRADED (the optional pins are simply not granted), never
 * a confirm-refuse. ESP_ERR_INVALID_STATE if not set up or the pins are refused. */
esp_err_t app_adc_start(void);
/* Tears the driver down and releases the grant; a repeated stop is not an error. */
esp_err_t app_adc_stop(void);

esp_err_t app_adc_set_channel_enabled(uint8_t ch, bool on); /* ch 0..3. */
esp_err_t app_adc_set_rate(uint32_t hz);                    /* 1..200 S/s per channel. */
esp_err_t app_adc_set_averaging(uint8_t n);                 /* 1, 4, 16 or 64. */
esp_err_t app_adc_set_hold(uint8_t ch, bool on);
esp_err_t app_adc_set_autolog(uint32_t interval_ms);        /* 0 = off. */

/* Arm a capture over the active channels. The PSRAM window is reserved here;
 * ESP_ERR_NO_MEM if it cannot be. ESP_ERR_INVALID_STATE if not running or already
 * capturing; ESP_ERR_INVALID_ARG for a bad trigger (channel not captured, edge > 1). */
esp_err_t app_adc_capture_arm(const app_adc_trigger_t *t);
/* Request an early finish: a CAPTURING capture completes partial (unfilled frames are
 * counted as dropped), an ARMED one completes with nothing captured. */
esp_err_t app_adc_capture_stop(void);
/* Chunked read of the finished capture: the 8-byte capture header then the channel-major
 * u16 LE planes. Continues where the previous call stopped; ESP_ERR_NOT_FOUND once the
 * stream is exhausted, ESP_ERR_INVALID_STATE before DONE. The window buffer survives a
 * stop and a completion; the next arm replaces it. */
esp_err_t app_adc_capture_read(uint8_t *out, size_t cap, size_t *n);
/* Rewinds the chunked read to the capture header, so the window can be streamed again
 * (a new viewer, a re-plot). ESP_ERR_INVALID_STATE when no capture is finished. */
esp_err_t app_adc_capture_restart(void);

/* Fills out with the live + capture state; safe to call any time after setup. */
void app_adc_snapshot(app_adc_state_t *out);

#ifdef __cplusplus
}
#endif
