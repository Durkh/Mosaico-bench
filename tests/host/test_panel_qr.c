// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <string.h>

#include "app_panel_qr.h"
#include "test_util.h"

#define PIXELS      APP_PANEL_QR_PIXELS
#define MAX_MODULES APP_PANEL_QR_MAX_MODULES
#define HEADER_SIZE 14
#define END_SIZE    8

static uint8_t modules[MAX_MODULES * MAX_MODULES];
static bool black[PIXELS][PIXELS];

/* Decodes the parts of QOI that change all channels alike, and checks the rest. */
static void decode(const uint8_t *image, size_t len)
{
    static const uint8_t header[HEADER_SIZE] = {
        'q', 'o', 'i', 'f', 0, 0, PIXELS >> 8, PIXELS & 0xFF, 0, 0, PIXELS >> 8, PIXELS & 0xFF, 3, 0
    };
    static const uint8_t end[END_SIZE] = { 0, 0, 0, 0, 0, 0, 0, 1 };
    CHECK(len > HEADER_SIZE + END_SIZE);
    CHECK(memcmp(image, header, HEADER_SIZE) == 0);
    CHECK(memcmp(image + len - END_SIZE, end, END_SIZE) == 0);

    uint8_t level = 0;
    size_t count = 0;
    for (size_t i = HEADER_SIZE; i < len - END_SIZE; i++) {
        size_t run = 1;
        if (image[i] >= 0xC0) {
            run = (image[i] & 0x3F) + 1u;
            CHECK(run <= 62);
        } else {
            const int red = (image[i] >> 4 & 3) - 2;
            CHECK(image[i] >> 6 == 1);
            CHECK((image[i] >> 2 & 3) - 2 == red && (image[i] & 3) - 2 == red);
            level = (uint8_t)(level + red);
        }
        CHECK(level == 0 || level == 255);
        CHECK(count + run <= PIXELS * PIXELS);
        while (run-- > 0) {
            black[count / PIXELS][count % PIXELS] = level == 0;
            count++;
        }
    }
    CHECK(count == PIXELS * PIXELS);
}

/* The buffer has exactly the promised room, so the sanitizer sees any overrun. */
static void encode_and_decode(int size)
{
    uint8_t *image = malloc(app_panel_qr_bound(size));
    CHECK(image != NULL);
    const size_t len = app_panel_qr_encode(size > 0 ? modules : NULL, size, image);
    CHECK(len <= app_panel_qr_bound(size));
    decode(image, len);
    free(image);
}

static void check_code(int size, int scale)
{
    const int first = (PIXELS - size * scale) / 2;
    CHECK(first >= APP_PANEL_QR_MARGIN * scale);
    encode_and_decode(size);
    for (int y = 0; y < PIXELS; y++) {
        for (int x = 0; x < PIXELS; x++) {
            const bool inside = y >= first && y < first + size * scale &&
                                x >= first && x < first + size * scale;
            const bool expected = inside &&
                                  modules[(y - first) / scale * size + (x - first) / scale] != 0;
            CHECK(black[y][x] == expected);
        }
    }
}

static void test_blank(void)
{
    encode_and_decode(0);
    for (int i = 0; i < PIXELS * PIXELS; i++) {
        CHECK(!black[i / PIXELS][i % PIXELS]);
    }
}

/* A checkerboard changes color most often, which makes the longest image. */
static void test_checkerboards(void)
{
    static const struct {
        int size, scale;
    } codes[] = {
        { 21, 8 }, { 29, 7 }, { 33, 6 }, { 41, 5 }, { 53, 4 }, { 57, 3 },
    };
    for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        for (int phase = 0; phase < 2; phase++) {
            for (int m = 0; m < codes[i].size * codes[i].size; m++) {
                modules[m] = (uint8_t)((m / codes[i].size + m % codes[i].size + phase) % 2);
            }
            check_code(codes[i].size, codes[i].scale);
        }
    }
}

/* Any nonzero byte is black, and rows and columns are not mixed up. */
static void test_largest_code(void)
{
    for (int m = 0; m < MAX_MODULES * MAX_MODULES; m++) {
        modules[m] = (uint8_t)(m * m % 7 < 3 ? m % 255 + 1 : 0);
    }
    check_code(MAX_MODULES, 3);
    memset(modules, 1, sizeof(modules));
    check_code(MAX_MODULES, 3);
}

int main(void)
{
    RUN_TEST(test_blank);
    RUN_TEST(test_checkerboards);
    RUN_TEST(test_largest_code);
    return 0;
}
