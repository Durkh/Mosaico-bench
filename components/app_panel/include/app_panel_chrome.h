// SPDX-License-Identifier: Apache-2.0
/* The AI button's two chrome states and the events it can produce. Portable: no GSP,
 * no FreeRTOS, so the host tests exercise the same mapping the device uses. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* The iot_button button_event_t values app_panel_chrome_map() recognises, mirrored
 * here so this module stays portable. The device wiring static-asserts that they
 * still match the component's enum. */
#define APP_CHROME_SHORT_PRESS  4 /* button_event_t::BUTTON_SINGLE_CLICK */
#define APP_CHROME_DOUBLE_PRESS 5 /* button_event_t::BUTTON_DOUBLE_CLICK */
#define APP_CHROME_LONG_PRESS   7 /* button_event_t::BUTTON_LONG_PRESS_START */

/* The two confirmed chrome states, and the boot default (R12): the strip is visible
 * and the soft keys stay hidden until a short press. APP_CHROME_STRIP must stay the
 * enum's first value, because a zero-initialized panel boots in it. */
typedef enum {
    APP_CHROME_STRIP, /* Status strip visible, soft-key row hidden. */
    APP_CHROME_KEYS,  /* Status strip hidden, soft-key row visible. */
} app_chrome_state_t;

/* What a button press asks for. Double press is unused. */
typedef enum {
    APP_CHROME_NONE,
    APP_CHROME_TOGGLE,    /* Short press: flip between the two states. */
    APP_CHROME_UART_HOME, /* Long press: go to the UART scene. */
} app_chrome_event_t;

/* Maps an iot_button event (a button_event_t value) to its action. Every event that
 * is not a short or long press, double press included, maps to APP_CHROME_NONE. */
app_chrome_event_t app_panel_chrome_map(int button_event);

/* Applies an event to the chrome state. TOGGLE flips between the two states only;
 * UART_HOME and NONE never change it, and a state holding neither of the two is
 * normalised by the next toggle. */
void app_panel_chrome_apply(app_chrome_state_t *state, app_chrome_event_t event);

#ifdef __cplusplus
}
#endif
