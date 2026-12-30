// SPDX-License-Identifier: Apache-2.0
/* The portable ADC capture/trigger core. See private/app_adc_capture.h for the
 * model and the pinned semantics; this file is pure C so tests/host can build
 * it without the ESP-IDF. */
#include <string.h>

#include "app_adc_capture.h"
#include "app_record_tools.h"

/* The crossing predicate, shared by the whole-stream search and the incremental
 * feed() scan so the two can never drift apart. */
static bool trigger_crossing(uint16_t prev, uint16_t cur, const app_adc_trigger_t *t)
{
    if (t->edge == 0) { /* rising */
        return prev < t->level && cur >= t->level;
    }
    return prev > t->level && cur <= t->level; /* falling */
}

int64_t app_adc_trigger_find(const uint16_t *samples, size_t n, size_t stride_channels,
                             size_t channel, const app_adc_trigger_t *t)
{
    if (samples == NULL || t == NULL || n == 0 || stride_channels == 0 ||
            channel >= stride_channels) {
        return -1;
    }
    size_t n_frames = n / stride_channels;
    if (n_frames < 2) {
        return -1; /* A crossing needs a previous and a current sample. */
    }
    uint16_t prev = samples[channel]; /* Frame 0. */
    for (size_t i = 1; i < n_frames; i++) {
        uint16_t cur = samples[i * stride_channels + channel];
        if (trigger_crossing(prev, cur, t)) {
            return (int64_t)i;
        }
        prev = cur;
    }
    return -1;
}

/* Recompute the stored-window bookkeeping from the current write position. The
 * window wants frames [win_start, trigger_idx + post]; the circular buffer
 * still holds the most recent cap_frames of them, so the intersection is what
 * was captured and the difference is what was dropped. */
static void compute_stats(app_adc_capture_t *c)
{
    if (!c->triggered) {
        c->stored_start = 0;
        c->win_captured = 0;
        c->win_dropped = 0;
        c->win_partial = false;
        c->trigger_pos = 0;
        return;
    }
    uint64_t win_end = c->trigger_idx + c->trig.post;
    uint64_t buf_start = (c->wr_total >= c->cap_frames) ? c->wr_total - c->cap_frames : 0;
    uint64_t buf_end = c->wr_total - 1; /* triggered implies wr_total >= 1. */
    uint64_t stored_start = (c->win_start > buf_start) ? c->win_start : buf_start;
    uint64_t stored_end = (win_end < buf_end) ? win_end : buf_end;
    size_t captured = (stored_end >= stored_start) ? (size_t)(stored_end - stored_start + 1) : 0;
    uint64_t intended = win_end - c->win_start + 1;
    uint64_t dropped = (intended > captured) ? intended - captured : 0;
    c->stored_start = (size_t)stored_start;
    c->win_captured = captured;
    c->win_dropped = dropped;
    c->win_partial = (dropped > 0);
    c->trigger_pos = (stored_start <= c->trigger_idx)
                     ? (size_t)(c->trigger_idx - stored_start)
                     : 0;
}

esp_err_t app_adc_capture_init(app_adc_capture_t *c, uint8_t *buf, size_t cap,
                               size_t channels, const app_adc_trigger_t *t)
{
    if (c == NULL || buf == NULL || t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (channels == 0 || channels > 255) {
        return ESP_ERR_INVALID_ARG;
    }
    if (t->edge > 1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (t->channel >= channels) {
        return ESP_ERR_INVALID_ARG;
    }
    /* The window wants pre + post + 1 frames; init insists on at least the
     * pre + post frames of room (one short, so an overflow is reachable and
     * counted), and on one frame at all when pre and post are both zero. */
    uint64_t min_frames = (t->pre + t->post == 0) ? 1 : (uint64_t)t->pre + t->post;
    uint64_t min_bytes = min_frames * channels * 2;
    if (cap < min_bytes) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(c, 0, sizeof(*c));
    c->buf = buf;
    c->cap = cap;
    c->channels = channels;
    c->frame_bytes = channels * 2;
    c->cap_frames = cap / c->frame_bytes;
    c->trig = *t;
    c->state = APP_ADC_CAPTURE_ARMED;
    return ESP_OK;
}

void app_adc_capture_set_rate(app_adc_capture_t *c, uint32_t rate_hz)
{
    if (c != NULL) {
        c->rate_hz = rate_hz;
    }
}

app_adc_capture_state_t app_adc_capture_state(const app_adc_capture_t *c)
{
    return (c != NULL) ? c->state : APP_ADC_CAPTURE_IDLE;
}

size_t app_adc_capture_trigger_index(app_adc_capture_t *c)
{
    if (c == NULL) {
        return 0;
    }
    compute_stats(c);
    return c->trigger_pos;
}

void app_adc_capture_feed(app_adc_capture_t *c, const uint16_t *samples, size_t n)
{
    if (c == NULL || samples == NULL || n == 0 || c->state == APP_ADC_CAPTURE_DONE) {
        return;
    }
    size_t n_frames = n / c->channels;
    if (n_frames == 0) {
        return;
    }
    for (size_t i = 0; i < n_frames; i++) {
        uint16_t cur = samples[(size_t)c->trig.channel * n_frames + i];

        /* Write the frame (frame-major) into the circular buffer. */
        size_t slot = (size_t)(c->wr_total % c->cap_frames);
        uint8_t *dst = c->buf + slot * c->frame_bytes;
        for (size_t ch = 0; ch < c->channels; ch++) {
            uint16_t s = samples[ch * n_frames + i];
            dst[ch * 2] = (uint8_t)(s & 0xFF);
            dst[ch * 2 + 1] = (uint8_t)(s >> 8);
        }
        c->wr_total++;
        uint64_t frame_index = c->fed;
        c->fed++;

        if (c->state == APP_ADC_CAPTURE_ARMED && c->have_prev &&
                trigger_crossing(c->prev_trig, cur, &c->trig)) {
            c->state = APP_ADC_CAPTURE_CAPTURING;
            c->triggered = true;
            c->trigger_idx = frame_index;
            c->win_start = (frame_index >= c->trig.pre) ? frame_index - c->trig.pre : 0;
        }
        c->prev_trig = cur;
        c->have_prev = true;

        if (c->state == APP_ADC_CAPTURE_CAPTURING &&
                c->wr_total - 1 >= c->trigger_idx + c->trig.post) {
            c->state = APP_ADC_CAPTURE_DONE; /* The post window is full. */
            return;
        }
    }
}

void app_adc_capture_finish(app_adc_capture_t *c)
{
    if (c == NULL || c->state == APP_ADC_CAPTURE_DONE) {
        return;
    }
    /* stats()/take() recompute from the triggered flag: a CAPTURING finish is
     * partial (the unfilled post frames count as dropped), an ARMED finish
     * captured nothing. */
    c->state = APP_ADC_CAPTURE_DONE;
}

void app_adc_capture_stats(app_adc_capture_t *c, app_adc_capture_stats_t *out)
{
    if (c == NULL || out == NULL) {
        return;
    }
    compute_stats(c);
    out->fed = c->fed;
    out->captured = c->win_captured;
    out->dropped = c->win_dropped;
    out->partial = c->win_partial;
}

esp_err_t app_adc_capture_take(app_adc_capture_t *c, uint8_t *out, size_t cap, size_t *n)
{
    if (c == NULL || out == NULL || n == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (c->state != APP_ADC_CAPTURE_DONE) {
        return ESP_ERR_INVALID_STATE;
    }
    compute_stats(c);
    size_t win_bytes = c->win_captured * c->channels * 2;
    size_t total = 8 + win_bytes;
    if (c->read_pos >= total) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t copy = (cap < total - c->read_pos) ? cap : total - c->read_pos;

    app_adc_capture_header_t h = {
        .rate_hz = c->rate_hz,
        .channels = (uint8_t)c->channels,
        .trigger_edge = c->trig.edge,
        .trigger_level = c->trig.level,
    };
    uint8_t hdr[8];
    app_adc_capture_header_encode(&h, hdr);

    for (size_t k = 0; k < copy; k++) {
        size_t pos = c->read_pos + k;
        if (pos < 8) {
            out[k] = hdr[pos];
            continue;
        }
        size_t woff = pos - 8;
        size_t plane = c->win_captured * 2; /* Bytes per channel plane. */
        size_t channel = woff / plane;
        size_t byte_in_plane = woff % plane;
        size_t sample_index = byte_in_plane / 2;
        size_t sub = byte_in_plane % 2;
        size_t frame = c->stored_start + sample_index;
        size_t slot = frame % c->cap_frames;
        out[k] = c->buf[slot * c->frame_bytes + channel * 2 + sub];
    }
    c->read_pos += copy;
    *n = copy;
    return ESP_OK;
}
