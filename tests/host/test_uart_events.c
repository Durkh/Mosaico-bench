// SPDX-License-Identifier: Apache-2.0
#include <stddef.h>

#include "app_uart_events.h"
#include "test_util.h"

#define SECOND_US 1000000

static void test_first_error_reports_at_once(void)
{
    app_uart_error_gate_t gate = { 0 };
    uint32_t count = 0;
    CHECK(app_uart_error_gate(&gate, 0, &count));
    CHECK(count == 1);
}

static void test_errors_within_a_second_are_merged(void)
{
    app_uart_error_gate_t gate = { 0 };
    uint32_t count = 0;
    CHECK(app_uart_error_gate(&gate, 0, &count));
    for (int i = 1; i <= 999; i++) {
        CHECK(!app_uart_error_gate(&gate, i * 1000, &count));
    }
    CHECK(app_uart_error_gate(&gate, SECOND_US, &count));
    CHECK(count == 1000);
}

static void test_window_restarts_after_each_report(void)
{
    app_uart_error_gate_t gate = { 0 };
    uint32_t count = 0;
    CHECK(app_uart_error_gate(&gate, 5 * SECOND_US, &count));
    CHECK(!app_uart_error_gate(&gate, 6 * SECOND_US - 1, &count));
    CHECK(app_uart_error_gate(&gate, 6 * SECOND_US + 500, &count));
    CHECK(count == 2);
    CHECK(!app_uart_error_gate(&gate, 7 * SECOND_US, &count));
    CHECK(app_uart_error_gate(&gate, 9 * SECOND_US, &count));
    CHECK(count == 2);
    CHECK(app_uart_error_gate(&gate, 20 * SECOND_US, &count));
    CHECK(count == 1);
}

int main(void)
{
    RUN_TEST(test_first_error_reports_at_once);
    RUN_TEST(test_errors_within_a_second_are_merged);
    RUN_TEST(test_window_restarts_after_each_report);
    return 0;
}
