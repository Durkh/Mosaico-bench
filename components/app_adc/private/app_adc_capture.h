// SPDX-License-Identifier: Apache-2.0
/* The portable ADC capture/trigger core: the trigger search, the pre-trigger
 * ring + post-capture window maths, the overflow partial semantics and the
 * chunked read framing. Pure C with no ESP-IDF types beyond the esp_err return
 * contract, so it builds and runs unchanged on the host
 * (tests/host/test_adc_capture.c).
 *
 * The service layer (app_adc.c) feeds de-interleaved samples channel-major and
 * reads the finished window back in chunks; this core knows nothing about pins,
 * DMA, calibration or the record ring. Samples are raw u16 ADC counts; the
 * trigger level is in the same raw units.
 *
 * Storage model: one circular buffer of cap_frames frames, each frame holding
 * `channels` u16 samples laid out frame-major (ch0, ch1, ... per frame). Frames
 * are written as they are fed; on overflow the oldest frame is overwritten and
 * the loss is counted, never silent. The read stream is the 8-byte capture
 * header followed by channel-major u16 LE planes of the stored window. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_adc.h" /* app_adc_trigger_t and app_adc_capture_state_t are public. */
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t fed;      /* Frames handed to feed() and processed. */
    uint64_t captured; /* Window frames stored. */
    uint64_t dropped;  /* Window frames lost (overflow or an early finish). */
    bool partial;      /* True when dropped is non-zero. */
} app_adc_capture_stats_t;

typedef struct {
    uint8_t *buf;            /* Window storage; not owned by the core. */
    size_t cap;              /* Buffer size in bytes. */
    size_t channels;         /* 1..255. */
    size_t frame_bytes;      /* channels * 2. */
    size_t cap_frames;       /* cap / frame_bytes. */
    app_adc_trigger_t trig;
    uint32_t rate_hz;        /* Set with app_adc_capture_set_rate; goes in the header. */
    app_adc_capture_state_t state;
    bool triggered;          /* A trigger crossing has been seen. */

    uint64_t fed;            /* Frames processed. */
    uint64_t wr_total;       /* Frames written to the circular buffer. */
    bool have_prev;          /* prev_trig holds the previous frame's channel sample. */
    uint16_t prev_trig;

    uint64_t trigger_idx;    /* Frame index of the trigger (valid once triggered). */
    uint64_t win_start;      /* First frame index the window wants. */

    /* Filled by compute_stats(); valid after DONE (and recomputed on demand). */
    size_t stored_start;     /* First frame index actually stored. */
    size_t win_captured;     /* Stored window frames. */
    uint64_t win_dropped;    /* Lost window frames. */
    bool win_partial;
    size_t trigger_pos;      /* Trigger frame index within the stored window. */

    size_t read_pos;         /* Bytes consumed by app_adc_capture_take(). */
} app_adc_capture_t;

/* Search an interleaved (frame-major) stream: frame i's sample for `channel`
 * is samples[i * stride_channels + channel]. Returns the frame index of the
 * first crossing (rising: prev < level && cur >= level; falling: prev > level
 * && cur <= level), or -1. At least two frames are needed; channel must be
 * < stride_channels. */
int64_t app_adc_trigger_find(const uint16_t *samples, size_t n, size_t stride_channels,
                             size_t channel, const app_adc_trigger_t *t);

/* Arm a capture over buf (cap bytes) for `channels` channels. Rejects with
 * ESP_ERR_INVALID_ARG a NULL buf/c/t, channels outside 1..255, edge > 1,
 * t->channel >= channels, or a cap below the (pre + post) * channels * 2 minimum
 * (at least one frame of room even when pre and post are both zero). On success
 * the state is ARMED. */
esp_err_t app_adc_capture_init(app_adc_capture_t *c, uint8_t *buf, size_t cap,
                               size_t channels, const app_adc_trigger_t *t);

void app_adc_capture_set_rate(app_adc_capture_t *c, uint32_t rate_hz);
app_adc_capture_state_t app_adc_capture_state(const app_adc_capture_t *c);
/* The trigger frame's index within the stored window, or 0 when nothing was
 * captured. Recomputes the window stats, so it is valid right after DONE. */
size_t app_adc_capture_trigger_index(app_adc_capture_t *c);

/* Feed channel-major planes: samples holds `channels` planes of n/channels
 * frames each (all of channel 0, then channel 1, ...), the layout the read
 * stream and the record chunks use. Frames past a completed window are
 * ignored; feeding after DONE changes nothing. */
void app_adc_capture_feed(app_adc_capture_t *c, const uint16_t *samples, size_t n);

/* Stop early. A CAPTURING capture finishes partial with the unfilled frames
 * counted as dropped; an ARMED capture (never triggered) finishes with nothing
 * captured and is not partial. */
void app_adc_capture_finish(app_adc_capture_t *c);

void app_adc_capture_stats(app_adc_capture_t *c, app_adc_capture_stats_t *out);

/* Chunked read of the finished capture: the 8-byte header (the
 * app_adc_capture_header_t encoding) then the channel-major u16 LE planes.
 * Continues where the previous call stopped; returns ESP_ERR_NOT_FOUND once
 * the stream is exhausted and ESP_ERR_INVALID_STATE before DONE. */
esp_err_t app_adc_capture_take(app_adc_capture_t *c, uint8_t *out, size_t cap, size_t *n);

#ifdef __cplusplus
}
#endif
