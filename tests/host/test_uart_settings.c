// SPDX-License-Identifier: Apache-2.0
#include <string.h>

#include "app_uart_settings.h"
#include "test_util.h"

static bool valid(uint32_t baud, uint8_t data_bits, char parity, uint8_t stop_bits)
{
    const app_uart_settings_t settings = { baud, data_bits, parity, stop_bits };
    return app_uart_settings_valid(&settings);
}

static void test_default_is_115200_8n1(void)
{
    const app_uart_settings_t settings = APP_UART_SETTINGS_DEFAULT;
    CHECK(settings.baud == 115200 && settings.data_bits == 8);
    CHECK(settings.parity == 'N' && settings.stop_bits == 1);
    CHECK(app_uart_settings_valid(&settings));
}

static void test_baud_range(void)
{
    CHECK(valid(300, 8, 'N', 1));
    CHECK(valid(5000000, 8, 'N', 1));
    CHECK(!valid(299, 8, 'N', 1));
    CHECK(!valid(5000001, 8, 'N', 1));
}

static void test_frame_format(void)
{
    CHECK(valid(9600, 7, 'N', 1));
    CHECK(valid(9600, 8, 'N', 1));
    CHECK(!valid(9600, 6, 'N', 1));
    CHECK(!valid(9600, 9, 'N', 1));
    CHECK(valid(9600, 8, 'E', 1));
    CHECK(valid(9600, 8, 'O', 1));
    CHECK(!valid(9600, 8, 'n', 1));
    CHECK(!valid(9600, 8, 0, 1));
    CHECK(valid(9600, 8, 'N', 2));
    CHECK(!valid(9600, 8, 'N', 0));
    CHECK(!valid(9600, 8, 'N', 3));
}

static void test_null_is_invalid(void)
{
    CHECK(!app_uart_settings_valid(NULL));
}

static void test_format(void)
{
    char text[20];
    const app_uart_settings_t defaults = APP_UART_SETTINGS_DEFAULT;
    app_uart_settings_format(&defaults, text);
    CHECK(strcmp(text, "115200 8N1") == 0);
    const app_uart_settings_t fast = { 5000000, 7, 'E', 2 };
    app_uart_settings_format(&fast, text);
    CHECK(strcmp(text, "5000000 7E2") == 0);
}

int main(void)
{
    RUN_TEST(test_default_is_115200_8n1);
    RUN_TEST(test_baud_range);
    RUN_TEST(test_frame_format);
    RUN_TEST(test_null_is_invalid);
    RUN_TEST(test_format);
    return 0;
}
