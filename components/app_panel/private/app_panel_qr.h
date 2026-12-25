// SPDX-License-Identifier: Apache-2.0
/* Draws a QR code as a QOI image, black on white, for the image in the scene. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define APP_PANEL_QR_PIXELS      259 /* Side of the image in the scene. */
#define APP_PANEL_QR_MARGIN      4   /* At least; in modules. */
#define APP_PANEL_QR_MAX_MODULES 57  /* Version 10: over 200 characters, 3 pixels per module. */

/* Room that app_panel_qr_encode() needs for a code of this size. */
size_t app_panel_qr_bound(int size);

/* Draws size * size modules (row by row, nonzero = black) as large as whole pixels
 * allow, centered. Size 0, with modules NULL, gives an all-white image. The size must
 * be within 0..APP_PANEL_QR_MAX_MODULES. Returns the length written. */
size_t app_panel_qr_encode(const uint8_t *modules, int size, uint8_t *out);
