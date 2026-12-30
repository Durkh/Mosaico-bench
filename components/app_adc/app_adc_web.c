// SPDX-License-Identifier: Apache-2.0
/* The ADC tool's web commands: the normalized args text in, the JSON data value
 * out, in the shapes the app_web README documents, plus the streaming pump hook
 * that sends a finished capture to the viewer that asked for it as type-3
 * binary chunks. Parsing accepts the scalars the page sends (a number or a
 * string holding one) and nothing else; every failure is an esp_err, and only
 * an unknown command is ESP_ERR_NOT_FOUND, which the viewer answers with
 * bad_request.
 *
 * The stream table below is keyed by the viewer's opaque pointer because the
 * capture_read op and the pump hook both run on the requesting viewer's task,
 * so the two never race over a slot, and op receives that same viewer. One
 * stream runs at a time: a capture_read takes the stream over from any other
 * viewer. A viewer that closes mid-stream leaves its slot behind; the client
 * ignores chunks of a session it did not ask for, and the next capture_read
 * reclaims the slot. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_adc.h"
#include "app_adc_web.h"
#include "app_web.h" /* app_web_viewer_push_capture() and app_web_viewer_event(). */
#include "cJSON.h"

/* One capture chunk on the wire; small enough that several chunks share one
 * 4 KiB viewer batch, big enough that a window streams in a few hundred sends. */
#define WEB_CHUNK_BYTES 512u
/* app_web runs at most MAX_VIEWERS viewers; the table only maps a viewer to
 * its stream slot. */
#define WEB_STREAM_SLOTS 4u
/* The largest pre/post frame count the args parser accepts; the capture core
 * rejects anything the window cannot hold, and this keeps the u32 cast honest. */
#define WEB_WINDOW_MAX 0x7FFFFFFFl

/* The data appends below are bounded by their inputs, so a failure is a bug;
 * this keeps the call sites short without pulling in a logging macro. */
#define DATA_OR_RETURN(expr)                 \
    do {                                     \
        const esp_err_t data_err_ = (expr);  \
        if (data_err_ != ESP_OK) {           \
            return data_err_;                \
        }                                    \
    } while (0)

/* ---- The stream table ---- */

struct stream_slot {
    app_web_viewer_t *viewer; /* The streaming viewer's identity; NULL when unused. */
    bool active;
    bool header_done;    /* The 8-byte header chunk has been sent. */
    uint16_t seq;        /* Sequence number of the next chunk. */
    bool have_pending;   /* A chunk read from the window but not yet in a batch. */
    uint8_t pending[WEB_CHUNK_BYTES];
    size_t pending_len;
};

static struct stream_slot s_stream[WEB_STREAM_SLOTS];

/* ---- Args ---- */

/* One scalar arg as a number: a JSON number, or a string holding one. */
static esp_err_t get_number(const cJSON *root, const char *key, long *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (item == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (cJSON_IsNumber(item)) {
        *out = (long)item->valuedouble;
        return ESP_OK;
    }
    if (cJSON_IsString(item) && item->valuestring != NULL) {
        char *end = NULL;
        const long value = strtol(item->valuestring, &end, 0);
        if (end == item->valuestring || *end != '\0') {
            return ESP_ERR_INVALID_ARG;
        }
        *out = value;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

/* One boolean arg; anything but a JSON true/false is invalid. */
static esp_err_t get_bool(const cJSON *root, const char *key, bool *out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    if (cJSON_IsTrue(item)) {
        *out = true;
        return ESP_OK;
    }
    if (cJSON_IsFalse(item)) {
        *out = false;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

/* ---- Data output ---- */

/* Appends one piece to the data buffer; fails when it would not fit. */
static esp_err_t data_append(char *data, size_t cap, size_t *len, const char *fmt, ...)
__attribute__((format(printf, 4, 5)));

static esp_err_t data_append(char *data, size_t cap, size_t *len, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int written = vsnprintf(data + *len, cap - *len, fmt, args);
    va_end(args);
    if (written < 0 || (size_t)written >= cap - *len) {
        return ESP_ERR_INVALID_SIZE;
    }
    *len += (unsigned)written;
    return ESP_OK;
}

/* The capture's channel map, for the responses that carry it. */
static esp_err_t data_map(const app_adc_state_t *st, char *data, size_t cap, size_t *len)
{
    DATA_OR_RETURN(data_append(data, cap, len, "\"map\":["));
    for (uint8_t i = 0; i < st->capture_channels; i++) {
        DATA_OR_RETURN(data_append(data, cap, len, "%s%u", i ? "," : "", st->capture_map[i]));
    }
    return data_append(data, cap, len, "]");
}

/* ---- Commands ---- */

/* state: the live voltmeter — per-channel millivolts with the window min/max/mean,
 * the rate and averaging in force, and this target's calibration reality. */
static esp_err_t web_state(char *data, size_t cap)
{
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len,
                               "{\"running\":%s,\"rate_hz\":%lu,\"averaging\":%u,"
                               "\"calibrated\":%s,\"autolog_ms\":%lu,\"ch\":[",
                               st.running ? "true" : "false", (unsigned long)st.rate_hz,
                               (unsigned)st.averaging, st.calibrated ? "true" : "false",
                               (unsigned long)st.autolog_ms));
    for (uint8_t ch = 0; ch < APP_ADC_CHANNEL_COUNT; ch++) {
        DATA_OR_RETURN(data_append(
                           data, cap, &len,
                           "%s{\"mv\":%d,\"min\":%d,\"max\":%d,\"mean\":%d,\"on\":%s,\"hold\":%s,\"active\":%s}",
                           ch ? "," : "", (int)st.ch[ch].mv, (int)st.ch[ch].min_mv, (int)st.ch[ch].max_mv,
                           (int)st.ch[ch].mean_mv,
                           st.ch[ch].enabled ? "true" : "false", st.ch[ch].hold ? "true" : "false",
                           st.ch[ch].active ? "true" : "false"));
    }
    return data_append(data, cap, &len, "]}");
}

/* capture_state: the capture bookkeeping — state machine, window size and the
 * plane -> logical-channel map, the counters and the trigger position. */
static esp_err_t web_capture_state(char *data, size_t cap)
{
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len,
                               "{\"state\":%d,\"rate_hz\":%lu,\"channels\":%u,",
                               (int)st.capture_state, (unsigned long)st.capture_rate_hz,
                               (unsigned)st.capture_channels));
    DATA_OR_RETURN(data_map(&st, data, cap, &len));
    return data_append(data, cap, &len,
                       ",\"fed\":%llu,\"captured\":%llu,\"dropped\":%llu,\"partial\":%s,"
                       "\"trigger_index\":%zu}",
                       (unsigned long long)st.capture_fed, (unsigned long long)st.capture_captured,
                       (unsigned long long)st.capture_dropped,
                       st.capture_partial ? "true" : "false", st.capture_trigger_index);
}

/* set_rate / set_averaging: the service validates the ranges; the answer echoes
 * what is now in force. */
static esp_err_t web_set_rate(const cJSON *root, char *data, size_t cap)
{
    long hz = 0;
    if (get_number(root, "hz", &hz) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = app_adc_set_rate((uint32_t)hz);
    if (err != ESP_OK) {
        return err;
    }
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    return data_append(data, cap, &len, "{\"rate_hz\":%lu}", (unsigned long)st.rate_hz);
}

static esp_err_t web_set_averaging(const cJSON *root, char *data, size_t cap)
{
    long n = 0;
    if (get_number(root, "n", &n) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = app_adc_set_averaging((uint8_t)n);
    if (err != ESP_OK) {
        return err;
    }
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    return data_append(data, cap, &len, "{\"averaging\":%u}", (unsigned)st.averaging);
}

/* enable / hold: one channel each; the answer is null. */
static esp_err_t web_channel_bool(const cJSON *root, esp_err_t (*set)(uint8_t, bool))
{
    long ch = -1;
    bool on = false;
    if (get_number(root, "ch", &ch) != ESP_OK || get_bool(root, "on", &on) != ESP_OK ||
            ch < 0 || ch > 255) {
        return ESP_ERR_INVALID_ARG;
    }
    return set((uint8_t)ch, on);
}

/* autolog: the live-value logging interval in ms; 0 turns it off. The answer
 * is null. */
static esp_err_t web_set_autolog(const cJSON *root)
{
    long ms = -1;
    if (get_number(root, "ms", &ms) != ESP_OK || ms < 0 || ms > WEB_WINDOW_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    return app_adc_set_autolog((uint32_t)ms);
}

/* capture_arm: the trigger configuration in raw sample units; the answer carries
 * the window's channel map and the state it armed into. A successful arm replaces
 * any window an older stream was reading, so the stream table goes with it. */
static esp_err_t web_capture_arm(const cJSON *root, char *data, size_t cap)
{
    long channel = -1, level = -1, edge = -1, pre = -1, post = -1;
    if (get_number(root, "channel", &channel) != ESP_OK || get_number(root, "level", &level) != ESP_OK ||
            get_number(root, "edge", &edge) != ESP_OK || get_number(root, "pre", &pre) != ESP_OK ||
            get_number(root, "post", &post) != ESP_OK) {
        return ESP_ERR_INVALID_ARG;
    }
    if (channel < 0 || channel > 255 || level < 0 || level > 65535 || edge < 0 || edge > 1 ||
            pre < 0 || pre > WEB_WINDOW_MAX || post < 0 || post > WEB_WINDOW_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    const app_adc_trigger_t trig = {
        .channel = (uint8_t)channel,
        .level = (uint16_t)level,
        .edge = (uint8_t)edge,
        .pre = (uint32_t)pre,
        .post = (uint32_t)post,
    };
    const esp_err_t err = app_adc_capture_arm(&trig);
    if (err != ESP_OK) {
        return err;
    }
    for (size_t i = 0; i < WEB_STREAM_SLOTS; i++) {
        s_stream[i].active = false; /* The new window replaces any older stream. */
    }
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    DATA_OR_RETURN(data_append(data, cap, &len, "{\"state\":%d,\"rate_hz\":%lu,\"channels\":%u,",
                               (int)st.capture_state, (unsigned long)st.capture_rate_hz,
                               (unsigned)st.capture_channels));
    DATA_OR_RETURN(data_map(&st, data, cap, &len));
    return data_append(data, cap, &len, "}");
}

/* capture_stop: asks for an early finish; the answer is the state and counter
 * at the call. The window completes (partial when the post frames were not all
 * there) on the capture task, which also records it. */
static esp_err_t web_capture_stop(char *data, size_t cap)
{
    const esp_err_t err = app_adc_capture_stop();
    if (err != ESP_OK) {
        return err;
    }
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    return data_append(data, cap, &len, "{\"state\":%d,\"captured\":%llu,\"partial\":%s}",
                       (int)st.capture_state, (unsigned long long)st.capture_captured,
                       st.capture_partial ? "true" : "false");
}

/* capture_read: starts the window streaming to the requesting viewer. The pump
 * hook sends the header chunk, then the planes, then the done event; when the
 * capture has not finished yet the stream simply waits for it. One stream runs
 * at a time: any other viewer's stream hands over to this one. */
static esp_err_t web_capture_read(struct app_web_viewer *viewer, char *data, size_t cap)
{
    if (viewer == NULL) {
        return ESP_ERR_INVALID_STATE; /* Never reached through the viewer task. */
    }
    for (size_t i = 0; i < WEB_STREAM_SLOTS; i++) {
        if (s_stream[i].active && s_stream[i].viewer != viewer) {
            s_stream[i].active = false;
        }
    }
    struct stream_slot *slot = NULL;
    for (size_t i = 0; i < WEB_STREAM_SLOTS && slot == NULL; i++) {
        if (s_stream[i].viewer == viewer) {
            slot = &s_stream[i]; /* This viewer's own slot, stale or not. */
        }
    }
    for (size_t i = 0; i < WEB_STREAM_SLOTS && slot == NULL; i++) {
        if (!s_stream[i].active) {
            slot = &s_stream[i]; /* Reclaim an unused slot. */
        }
    }
    if (slot == NULL) {
        return ESP_ERR_INVALID_STATE; /* No slot free; the table is all active. */
    }
    *slot = (struct stream_slot) {
        .viewer = viewer, .active = true
    };
    /* Best effort: an ARMED/CAPTURING capture streams when it completes; an IDLE
     * one (never armed, or the tool stopped) ends the stream at once. */
    (void)app_adc_capture_restart();
    app_adc_state_t st;
    app_adc_snapshot(&st);
    size_t len = 0;
    data[0] = '\0';
    return data_append(data, cap, &len, "{\"state\":%d}", (int)st.capture_state);
}

/* ---- The streaming pump ---- */

/* Streams one viewer's capture, if it asked for one. Viewer task only. */
static void pump_stream(struct app_web_viewer *viewer, struct stream_slot *slot)
{
    app_adc_state_t st;
    app_adc_snapshot(&st);
    if (st.capture_state == APP_ADC_CAPTURE_IDLE) {
        slot->active = false; /* Never armed, or the window went away: nothing to wait for. */
        return;
    }
    if (st.capture_state != APP_ADC_CAPTURE_DONE) {
        return; /* ARMED/CAPTURING: the stream starts when the window completes. */
    }
    for (;;) {
        if (slot->have_pending) {
            if (!app_web_viewer_push_capture(viewer, slot->seq, slot->pending,
                                             slot->pending_len)) {
                return; /* Batch full; the chunk stays for the next cycle. */
            }
            slot->seq++;
            slot->have_pending = false;
            continue;
        }
        /* The header is its own first chunk (seq 0); the planes follow. */
        uint8_t tmp[WEB_CHUNK_BYTES];
        const size_t want = slot->header_done ? sizeof(tmp) : 8u;
        size_t n = 0;
        const esp_err_t err = app_adc_capture_read(tmp, want, &n);
        if (err == ESP_ERR_NOT_FOUND) {
            /* Streamed to the end: tell the client, then close the stream. */
            char text[48];
            const int len = snprintf(text, sizeof(text), "capture done %llu samples%s",
                                     (unsigned long long)st.capture_captured,
                                     st.capture_partial ? " (partial)" : "");
            (void)app_web_viewer_event(viewer, "adc", len > 0 ? text : NULL);
            slot->active = false;
            return;
        }
        if (err != ESP_OK || n == 0) {
            slot->active = false; /* The window went away mid-stream. */
            return;
        }
        slot->header_done = true;
        slot->have_pending = true;
        slot->pending_len = n;
        memcpy(slot->pending, tmp, n);
    }
}

esp_err_t app_adc_web_pump(struct app_web_viewer *viewer, void *ctx)
{
    (void)ctx;
    for (size_t i = 0; i < WEB_STREAM_SLOTS; i++) {
        if (s_stream[i].active && s_stream[i].viewer == viewer) {
            pump_stream(viewer, &s_stream[i]);
        }
    }
    return ESP_OK;
}

/* ---- Lifecycle and dispatch ---- */

esp_err_t app_adc_web_start(void *ctx)
{
    (void)ctx;
    /* The server granted the {46,47}(+free {48,53}) pins before this call; start()
     * takes the grant itself only when nobody holds it yet (the device scene path). */
    return app_adc_start();
}

esp_err_t app_adc_web_stop(void *ctx)
{
    (void)ctx;
    /* A stopped tool streams nothing: drop the stream table before the grant goes. */
    for (size_t i = 0; i < WEB_STREAM_SLOTS; i++) {
        s_stream[i].active = false;
    }
    return app_adc_stop();
}

esp_err_t app_adc_web_op(const char *cmd, const char *args, void *ctx, char *data, size_t cap,
                         struct app_web_viewer *viewer)
{
    (void)ctx;
    if (cmd == NULL || data == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    data[0] = '\0';
    if (strcmp(cmd, "state") == 0) {
        return web_state(data, cap);
    }
    if (strcmp(cmd, "capture_state") == 0) {
        return web_capture_state(data, cap);
    }
    if (strcmp(cmd, "capture_stop") == 0) {
        return web_capture_stop(data, cap);
    }
    if (strcmp(cmd, "capture_read") == 0) {
        return web_capture_read(viewer, data, cap);
    }
    /* The remaining commands need their args object; start and stop never reach op. */
    cJSON *root = args != NULL && args[0] != '\0' ? cJSON_Parse(args) : NULL;
    if (root == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err;
    if (strcmp(cmd, "set_rate") == 0) {
        err = web_set_rate(root, data, cap);
    } else if (strcmp(cmd, "set_averaging") == 0) {
        err = web_set_averaging(root, data, cap);
    } else if (strcmp(cmd, "enable") == 0) {
        err = web_channel_bool(root, app_adc_set_channel_enabled);
    } else if (strcmp(cmd, "hold") == 0) {
        err = web_channel_bool(root, app_adc_set_hold);
    } else if (strcmp(cmd, "autolog") == 0) {
        err = web_set_autolog(root);
    } else if (strcmp(cmd, "capture_arm") == 0) {
        err = web_capture_arm(root, data, cap);
    } else {
        err = ESP_ERR_NOT_FOUND; /* The viewer answers bad_request. */
    }
    cJSON_Delete(root);
    return err;
}
