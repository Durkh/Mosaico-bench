// SPDX-License-Identifier: Apache-2.0
#include "app_panel_chrome.h"

app_chrome_event_t app_panel_chrome_map(int button_event)
{
    switch (button_event) {
    case APP_CHROME_SHORT_PRESS:
        return APP_CHROME_TOGGLE;
    case APP_CHROME_LONG_PRESS:
        return APP_CHROME_UART_HOME;
    case APP_CHROME_DOUBLE_PRESS:
    default:
        return APP_CHROME_NONE; /* Double press is unused; every other event too. */
    }
}

void app_panel_chrome_apply(app_chrome_state_t *state, app_chrome_event_t event)
{
    switch (event) {
    case APP_CHROME_TOGGLE:
        /* The two confirmed states, and nothing else: a state holding neither is
         * normalised back into the pair. */
        *state = *state == APP_CHROME_STRIP ? APP_CHROME_KEYS : APP_CHROME_STRIP;
        break;
    case APP_CHROME_UART_HOME:
    case APP_CHROME_NONE:
    default:
        break; /* The chrome state survives every other event. */
    }
}
