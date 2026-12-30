// SPDX-License-Identifier: Apache-2.0
/* Device-side glue for the pin arbiter — nothing stateful lives here.
 *
 * The core in app_pins.c is fully portable and the tool components call the
 * app_pins_* API directly. The device wiring that remains — mapping the
 * granted GPIOs onto driver configurations — belongs to Task 11's main
 * composition. This file gives that glue a home; keep it stateless.
 */
typedef int app_pins_device_glue_t; /* placeholder: keeps the TU non-empty */
