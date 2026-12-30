/* The portable capture core on the host: the trigger search, the pre/post window
 * maths, the overflow partial semantics, the ring-reserve argument check and the
 * chunked read framing, exactly as pinned in the task-9 brief. No IDF involved. */
#include <string.h>

#include "app_adc_capture.h"
#include "app_record_tools.h"
#include "test_util.h"

/* --- PINNED: trigger_find --- */

/* Rising at level 1800: 1700,1750,1850,1900 -> index 2. */
static void test_trigger_find_rising(void)
{
    const uint16_t samples[] = { 1700, 1750, 1850, 1900 };
    const app_adc_trigger_t t = {
        .channel = 0, .level = 1800, .edge = 0, .pre = 0, .post = 0
    };
    CHECK(app_adc_trigger_find(samples, sizeof(samples) / sizeof(samples[0]), 1, 0, &t) == 2);
}

/* Falling at level 1800: 1900,1850,1750,1700 -> index 2. */
static void test_trigger_find_falling(void)
{
    const uint16_t samples[] = { 1900, 1850, 1750, 1700 };
    const app_adc_trigger_t t = {
        .channel = 0, .level = 1800, .edge = 1, .pre = 0, .post = 0
    };
    CHECK(app_adc_trigger_find(samples, sizeof(samples) / sizeof(samples[0]), 1, 0, &t) == 2);
}

/* No match -> -1, for both edges, and the search reads only its own channel. */
static void test_trigger_find_no_match(void)
{
    const uint16_t low[] = { 1000, 1100, 1200, 1300 };   /* Never reaches 1800. */
    const app_adc_trigger_t up = { .channel = 0, .level = 1800, .edge = 0 };
    const app_adc_trigger_t down = { .channel = 0, .level = 1800, .edge = 1 };
    CHECK(app_adc_trigger_find(low, 4, 1, 0, &up) == -1);
    CHECK(app_adc_trigger_find(low, 4, 1, 0, &down) == -1);
    CHECK(app_adc_trigger_find(low, 1, 1, 0, &up) == -1); /* One sample: no previous. */

    /* Two interleaved channels; the search reads only the channel it is given.
     * Channel 0 (1000,1100,1900,2000) crosses 1800 rising at frame 2; channel 1
     * (500,600,700,800) stays below the level and never crosses. */
    const uint16_t interleaved[] = { 1000, 500, 1100, 600, 1900, 700, 2000, 800 };
    const app_adc_trigger_t up1 = { .channel = 1, .level = 1800, .edge = 0 };
    CHECK(app_adc_trigger_find(interleaved, 8, 2, 0, &up) == 2);
    CHECK(app_adc_trigger_find(interleaved, 8, 2, 1, &up1) == -1);
}

/* --- PINNED: pre/post window --- */

/* Feeds 20 frames on one channel with the trigger crossing at frame 5; with
 * pre 2 and post 3 the window is frames 3..8 and stats.captured is 6. */
static void test_pre_post_window(void)
{
    enum { N = 20 };
    uint16_t samples[N];
    for (size_t i = 0; i < N; i++) {
        /* 1000..1600 below the level, 1850.. above it: the first crossing of
         * level 1800 rising is frame 5 (prev 1600, cur 1850). */
        samples[i] = i < 5 ? (uint16_t)(1000 + 150 * i) : (uint16_t)(1850 + 100 * (i - 5));
    }
    CHECK(samples[4] == 1600 && samples[5] == 1850);

    const app_adc_trigger_t t = { .channel = 0, .level = 1800, .edge = 0, .pre = 2, .post = 3 };
    static app_adc_capture_t c;
    static uint8_t buf[16 * 2]; /* Room for far more than the 6-frame window. */
    CHECK(app_adc_capture_init(&c, buf, sizeof(buf), 1, &t) == ESP_OK);
    app_adc_capture_set_rate(&c, 1000);
    CHECK(c.state == APP_ADC_CAPTURE_ARMED);
    app_adc_capture_feed(&c, samples, N);

    app_adc_capture_stats_t stats;
    app_adc_capture_stats(&c, &stats);
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_DONE);
    CHECK(stats.captured == 6);
    CHECK(stats.dropped == 0);
    CHECK(stats.partial == false);
    CHECK(stats.fed == 9); /* Frames 0..8 consumed; the rest arrives after DONE. */
    CHECK(app_adc_capture_trigger_index(&c) == 2); /* The trigger is frame 5 - 3. */

    /* The window is frames 3..8: 1450 1600 1850 1950 2050 2150. The first read
     * carries the 8-byte header, the second continues with the planes. */
    uint8_t stream[64];
    size_t n = 0;
    CHECK(app_adc_capture_take(&c, stream, 8, &n) == ESP_OK);
    CHECK(n == 8);
    const app_adc_capture_header_t h = {
        .rate_hz = 1000, .channels = 1, .trigger_edge = 0, .trigger_level = 1800
    };
    uint8_t expect[8];
    app_adc_capture_header_encode(&h, expect);
    CHECK(memcmp(stream, expect, 8) == 0);
    CHECK(app_adc_capture_take(&c, stream, sizeof(stream), &n) == ESP_OK);
    CHECK(n == 12);
    const uint16_t window[6] = { 1450, 1600, 1850, 1950, 2050, 2150 };
    for (size_t i = 0; i < 6; i++) {
        CHECK(stream[i * 2] == (window[i] & 0xFF));
        CHECK(stream[i * 2 + 1] == (window[i] >> 8));
    }
    CHECK(app_adc_capture_take(&c, stream, sizeof(stream), &n) == ESP_ERR_NOT_FOUND);

    /* Feeding after DONE changes nothing. */
    const uint16_t more[] = { 9000 };
    app_adc_capture_feed(&c, more, 1);
    app_adc_capture_stats(&c, &stats);
    CHECK(stats.fed == 9 && stats.captured == 6);
}

/* The same window when the frames arrive in several feed calls. */
static void test_pre_post_window_chunked_feed(void)
{
    enum { N = 20 };
    uint16_t samples[N];
    for (size_t i = 0; i < N; i++) {
        samples[i] = i < 5 ? (uint16_t)(1000 + 150 * i) : (uint16_t)(1850 + 100 * (i - 5));
    }
    const app_adc_trigger_t t = { .channel = 0, .level = 1800, .edge = 0, .pre = 2, .post = 3 };
    static app_adc_capture_t c;
    static uint8_t buf[16 * 2];
    CHECK(app_adc_capture_init(&c, buf, sizeof(buf), 1, &t) == ESP_OK);
    for (size_t off = 0; off < N; off += 3) {
        const size_t chunk = N - off < 3 ? N - off : 3;
        app_adc_capture_feed(&c, samples + off, chunk);
    }
    app_adc_capture_stats_t stats;
    app_adc_capture_stats(&c, &stats);
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_DONE);
    CHECK(stats.captured == 6 && stats.dropped == 0 && !stats.partial);
}

/* --- PINNED: overflow --- */

/* The buffer holds exactly the pre+post frames init accepts, one short of the
 * 13-frame window: the window wraps, the oldest frame is lost, and the capture
 * finishes partial and counted, state DONE, never silent. */
static void test_overflow_is_partial_not_silent(void)
{
    enum { N = 15 };
    uint16_t samples[N];
    for (size_t i = 0; i < N; i++) {
        samples[i] = i < 6 ? 1000 : (uint16_t)(1900 + 10 * (i - 6));
    }
    /* Frame 5 is 1000, frame 6 is 1900: the trigger is frame 6. */
    const app_adc_trigger_t t = { .channel = 0, .level = 1800, .edge = 0, .pre = 4, .post = 8 };
    static app_adc_capture_t c;
    static uint8_t buf[12 * 2]; /* Exactly (pre + post) frames: init's minimum. */
    CHECK(app_adc_capture_init(&c, buf, sizeof(buf), 1, &t) == ESP_OK);
    app_adc_capture_set_rate(&c, 1000);
    app_adc_capture_feed(&c, samples, N);

    app_adc_capture_stats_t stats;
    app_adc_capture_stats(&c, &stats);
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_DONE);
    CHECK(stats.partial == true);
    CHECK(stats.dropped == 1);  /* Frame 2 of the wanted window is gone. */
    CHECK(stats.captured == 12); /* The 13-frame window minus the lost frame. */
    CHECK(app_adc_capture_trigger_index(&c) == 3); /* Trigger frame 6 - window start 3. */

    /* The stored window is frames 3..14: three 1000s, then 1900..1980. */
    uint8_t stream[64];
    size_t n = 0;
    CHECK(app_adc_capture_take(&c, stream, sizeof(stream), &n) == ESP_OK);
    CHECK(n == 8 + 24);
    const uint16_t window[12] = { 1000, 1000, 1000, 1900, 1910, 1920, 1930,
                                  1940, 1950, 1960, 1970, 1980
                                };
    for (size_t i = 0; i < 12; i++) {
        CHECK(stream[8 + i * 2] == (window[i] & 0xFF));
        CHECK(stream[8 + i * 2 + 1] == (window[i] >> 8));
    }
}

/* A capture stopped early keeps what the window holds and counts the rest as
 * dropped, partial. */
static void test_finish_during_capture_is_partial(void)
{
    enum { N = 10 };
    uint16_t samples[N];
    for (size_t i = 0; i < N; i++) {
        samples[i] = i < 4 ? 1000 : (uint16_t)(1900 + 10 * (i - 4));
    }
    /* Trigger at frame 4; post 6 would need frames up to 10, only 6 exist. */
    const app_adc_trigger_t t = { .channel = 0, .level = 1800, .edge = 0, .pre = 2, .post = 6 };
    static app_adc_capture_t c;
    static uint8_t buf[16 * 2];
    CHECK(app_adc_capture_init(&c, buf, sizeof(buf), 1, &t) == ESP_OK);
    app_adc_capture_feed(&c, samples, 6); /* Frames 0..5: trigger + two post. */
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_CAPTURING);
    app_adc_capture_finish(&c);
    app_adc_capture_stats_t stats;
    app_adc_capture_stats(&c, &stats);
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_DONE);
    CHECK(stats.partial == true);
    CHECK(stats.captured == 4); /* Frames 2,3,4,5: pre 2 (2,3) + trigger 4 + post 5. */
    CHECK(stats.dropped == 5);  /* The full window is 9 frames; 4 are stored. */
}

/* Armed but never triggered: finish leaves DONE with nothing captured, and the
 * read stream is the bare header. */
static void test_finish_without_trigger_captures_nothing(void)
{
    const uint16_t samples[] = { 1000, 1100, 1200 }; /* Never reaches 1800. */
    const app_adc_trigger_t t = { .channel = 0, .level = 1800, .edge = 0, .pre = 2, .post = 3 };
    static app_adc_capture_t c;
    static uint8_t buf[16 * 2];
    CHECK(app_adc_capture_init(&c, buf, sizeof(buf), 1, &t) == ESP_OK);
    app_adc_capture_set_rate(&c, 2500);
    app_adc_capture_feed(&c, samples, 3);
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_ARMED);
    app_adc_capture_finish(&c);
    app_adc_capture_stats_t stats;
    app_adc_capture_stats(&c, &stats);
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_DONE);
    CHECK(stats.captured == 0 && stats.dropped == 0 && !stats.partial);
    CHECK(app_adc_capture_trigger_index(&c) == 0);

    uint8_t stream[32];
    size_t n = 0;
    CHECK(app_adc_capture_take(&c, stream, sizeof(stream), &n) == ESP_OK);
    CHECK(n == 8); /* The header only. */
    CHECK(app_adc_capture_take(&c, stream, sizeof(stream), &n) == ESP_ERR_NOT_FOUND);
}

/* --- PINNED: ring reserve --- */

static void test_init_rejects_small_buffer(void)
{
    static app_adc_capture_t c;
    static uint8_t buf[64];
    const app_adc_trigger_t t = { .channel = 0, .level = 1800, .edge = 0, .pre = 2, .post = 3 };
    /* (pre + post) * channels * 2 = 10 bytes is the one-channel minimum. */
    CHECK(app_adc_capture_init(&c, buf, 9, 1, &t) == ESP_ERR_INVALID_ARG);
    CHECK(app_adc_capture_init(&c, buf, 10, 1, &t) == ESP_OK); /* The minimum passes. */
    CHECK(app_adc_capture_init(&c, buf, 19, 2, &t) == ESP_ERR_INVALID_ARG); /* 2 channels need 20. */
    CHECK(app_adc_capture_init(&c, NULL, 64, 1, &t) == ESP_ERR_INVALID_ARG);
    CHECK(app_adc_capture_init(&c, buf, 64, 0, &t) == ESP_ERR_INVALID_ARG);
    CHECK(app_adc_capture_init(&c, buf, 64, 256, &t) == ESP_ERR_INVALID_ARG);
    app_adc_trigger_t bad_edge = t;
    bad_edge.edge = 2;
    CHECK(app_adc_capture_init(&c, buf, 64, 1, &bad_edge) == ESP_ERR_INVALID_ARG);
    app_adc_trigger_t bad_channel = t;
    bad_channel.channel = 1; /* Outside 0..channels-1. */
    CHECK(app_adc_capture_init(&c, buf, 64, 1, &bad_channel) == ESP_ERR_INVALID_ARG);
    /* Zero pre and post still need one frame of room. */
    const app_adc_trigger_t single = { .channel = 0, .level = 100, .edge = 0 };
    CHECK(app_adc_capture_init(&c, buf, 1, 1, &single) == ESP_ERR_INVALID_ARG);
    CHECK(app_adc_capture_init(&c, buf, 2, 1, &single) == ESP_OK);
}

/* --- PINNED: chunked read framing --- */

/* Two channels, pre 1 post 2, trigger at frame 3: the window is frames 2..5.
 * The read stream is the 8-byte header, then channel-major u16 LE planes; the
 * second read continues where the first stopped, and the stream ends with
 * ESP_ERR_NOT_FOUND. */
static void test_chunked_read_header_then_planes(void)
{
    enum { FRAMES = 6 };
    /* Channel-major planes, as feed() takes them. */
    const uint16_t planes[2 * FRAMES] = {
        1000, 1200, 1400, 1850, 1950, 2050, /* Channel 0 crosses at frame 3. */
        3000, 3100, 3200, 3300, 3400, 3500  /* Channel 1. */
    };
    const app_adc_trigger_t t = {
        .channel = 0, .level = 1800, .edge = 0, .pre = 1, .post = 2
    };
    static app_adc_capture_t c;
    static uint8_t buf[8 * 2]; /* (1 + 2) * 2 * 2 = 12 bytes minimum; 16 given. */
    CHECK(app_adc_capture_init(&c, buf, sizeof(buf), 2, &t) == ESP_OK);
    app_adc_capture_set_rate(&c, 50000);
    /* Reading before DONE is refused. */
    uint8_t out[64];
    size_t n = 0;
    CHECK(app_adc_capture_take(&c, out, sizeof(out), &n) == ESP_ERR_INVALID_STATE);
    app_adc_capture_feed(&c, planes, sizeof(planes) / sizeof(planes[0]));
    CHECK(app_adc_capture_state(&c) == APP_ADC_CAPTURE_DONE);

    uint8_t stream[64];
    CHECK(app_adc_capture_take(&c, stream, 10, &n) == ESP_OK);
    CHECK(n == 10); /* The header, plus the first u16 of channel 0. */
    const app_adc_capture_header_t h = {
        .rate_hz = 50000, .channels = 2, .trigger_edge = 0, .trigger_level = 1800
    };
    uint8_t expect[8];
    app_adc_capture_header_encode(&h, expect);
    CHECK(memcmp(stream, expect, 8) == 0);
    CHECK(stream[8] == (1400 & 0xFF) && stream[9] == (1400 >> 8));

    CHECK(app_adc_capture_take(&c, stream, 10, &n) == ESP_OK);
    CHECK(n == 10); /* The rest of channel 0, then the first two of channel 1. */
    const uint16_t ch0[4] = { 1850, 1950, 2050 };
    for (size_t i = 0; i < 3; i++) {
        CHECK(stream[i * 2] == (ch0[i] & 0xFF));
        CHECK(stream[i * 2 + 1] == (ch0[i] >> 8));
    }
    CHECK(stream[6] == (3200 & 0xFF) && stream[7] == (3200 >> 8));
    CHECK(stream[8] == (3300 & 0xFF) && stream[9] == (3300 >> 8));

    CHECK(app_adc_capture_take(&c, stream, 10, &n) == ESP_OK);
    CHECK(n == 4); /* The last two of channel 1. */
    CHECK(stream[0] == (3400 & 0xFF) && stream[1] == (3400 >> 8));
    CHECK(stream[2] == (3500 & 0xFF) && stream[3] == (3500 >> 8));

    CHECK(app_adc_capture_take(&c, stream, sizeof(stream), &n) == ESP_ERR_NOT_FOUND);
}

int main(void)
{
    RUN_TEST(test_trigger_find_rising);
    RUN_TEST(test_trigger_find_falling);
    RUN_TEST(test_trigger_find_no_match);
    RUN_TEST(test_pre_post_window);
    RUN_TEST(test_pre_post_window_chunked_feed);
    RUN_TEST(test_overflow_is_partial_not_silent);
    RUN_TEST(test_finish_during_capture_is_partial);
    RUN_TEST(test_finish_without_trigger_captures_nothing);
    RUN_TEST(test_init_rejects_small_buffer);
    RUN_TEST(test_chunked_read_header_then_planes);
    return 0;
}
