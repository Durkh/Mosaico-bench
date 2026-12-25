// SPDX-License-Identifier: Apache-2.0
#include "app_panel_qr.h"

#include <stdbool.h>
#include <string.h>

/* QOI stream of pure black and white pixels: runs, and steps of one that wrap
 * between 0 and 255 in all channels. The decoder starts from black. */
typedef struct {
    uint8_t *out;
    size_t len;
    uint8_t run;
    bool black;
} qoi_writer_t;

#define QOI_HEADER_SIZE 14
#define QOI_END_SIZE    8
#define QOI_MAX_RUN     62
#define QOI_RUN         0xC0
#define QOI_TO_BLACK    0x7F
#define QOI_TO_WHITE    0x55

static void qoi_end_run(qoi_writer_t *writer)
{
    if (writer->run > 0) {
        writer->out[writer->len++] = (uint8_t)(QOI_RUN | (writer->run - 1));
        writer->run = 0;
    }
}

static void qoi_pixel(qoi_writer_t *writer, bool black)
{
    if (black != writer->black) {
        qoi_end_run(writer);
        writer->out[writer->len++] = black ? QOI_TO_BLACK : QOI_TO_WHITE;
        writer->black = black;
    } else if (++writer->run == QOI_MAX_RUN) {
        qoi_end_run(writer);
    }
}

/* Largest result of app_panel_qr_encode(): per line, every module may change color
 * (one byte) and start a run (another), and long runs are split. */
size_t app_panel_qr_bound(int size)
{
    return QOI_HEADER_SIZE + QOI_END_SIZE +
           APP_PANEL_QR_PIXELS * (2 * ((size_t)size + 2) + APP_PANEL_QR_PIXELS / QOI_MAX_RUN + 1);
}

size_t app_panel_qr_encode(const uint8_t *modules, int size, uint8_t *out)
{
    static const uint8_t header[QOI_HEADER_SIZE] = {
        'q', 'o', 'i', 'f',
        0, 0, APP_PANEL_QR_PIXELS >> 8, APP_PANEL_QR_PIXELS & 0xFF, /* Width. */
                                  0, 0, APP_PANEL_QR_PIXELS >> 8, APP_PANEL_QR_PIXELS & 0xFF, /* Height. */
                                  3, 0
    };
    static const uint8_t end[QOI_END_SIZE] = { 0, 0, 0, 0, 0, 0, 0, 1 };
    const int scale = APP_PANEL_QR_PIXELS / (size + 2 * APP_PANEL_QR_MARGIN);
    const int first = (APP_PANEL_QR_PIXELS - size * scale) / 2;
    const int last = first + size * scale;
    qoi_writer_t writer = { .out = out, .len = sizeof(header), .black = true };
    memcpy(out, header, sizeof(header));
    for (int y = 0; y < APP_PANEL_QR_PIXELS; y++) {
        const uint8_t *line = y >= first && y < last ? modules + (y - first) / scale * size
                              : NULL;
        for (int x = 0; x < APP_PANEL_QR_PIXELS; x++) {
            qoi_pixel(&writer, line && x >= first && x < last && line[(x - first) / scale]);
        }
    }
    qoi_end_run(&writer);
    memcpy(out + writer.len, end, sizeof(end));
    return writer.len + sizeof(end);
}
