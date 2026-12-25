// SPDX-License-Identifier: Apache-2.0
#include "app_uart_settings.h"

#include <inttypes.h>
#include <stdio.h>

bool app_uart_settings_valid(const app_uart_settings_t *settings)
{
    return settings &&
           settings->baud >= APP_UART_BAUD_MIN && settings->baud <= APP_UART_BAUD_MAX &&
           (settings->data_bits == 7 || settings->data_bits == 8) &&
           (settings->parity == 'N' || settings->parity == 'E' || settings->parity == 'O') &&
           (settings->stop_bits == 1 || settings->stop_bits == 2);
}

void app_uart_settings_format(const app_uart_settings_t *settings,
                              char out[APP_UART_SETTINGS_TEXT_SIZE])
{
    snprintf(out, APP_UART_SETTINGS_TEXT_SIZE, "%" PRIu32 " %u%c%u", settings->baud,
             (unsigned)settings->data_bits, settings->parity, (unsigned)settings->stop_bits);
}
