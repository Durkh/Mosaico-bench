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

#define CAPACITY 32768
#define FULL (CAPACITY - APP_UART_RX_STASH_MAX)

static bool loss_check(app_uart_loss_t *loss, size_t buffered, app_uart_loss_event_t event,
                       uint32_t queued)
{
    return app_uart_loss_check(loss, buffered, CAPACITY, event, queued);
}

static void test_nearly_full_ring_is_an_overrun_without_any_event(void)
{
    app_uart_loss_t loss = { 0 };
    CHECK(!loss_check(&loss, FULL - 1, APP_UART_LOSS_NO_EVENT, 0));
    CHECK(loss_check(&loss, FULL, APP_UART_LOSS_NO_EVENT, 0));
    CHECK(loss_check(&loss, CAPACITY, APP_UART_LOSS_OTHER_EVENT, 0));
}

static void test_overrun_event_counts_when_the_ring_has_room(void)
{
    app_uart_loss_t loss = { 0 };
    CHECK(loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 0));
    CHECK(loss_check(&loss, 100, APP_UART_LOSS_OVERRUN_EVENT, 3));
    CHECK(!loss_check(&loss, 100, APP_UART_LOSS_OTHER_EVENT, 2));
}

static void test_full_ring_and_its_own_event_count_once(void)
{
    app_uart_loss_t loss = { 0 };
    CHECK(loss_check(&loss, CAPACITY, APP_UART_LOSS_OVERRUN_EVENT, 0));
    CHECK(loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 0));
}

static void test_events_already_queued_belong_to_the_full_ring(void)
{
    app_uart_loss_t loss = { 0 };
    CHECK(loss_check(&loss, CAPACITY, APP_UART_LOSS_OTHER_EVENT, 3));
    CHECK(!loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 2));
    CHECK(!loss_check(&loss, 0, APP_UART_LOSS_NO_EVENT, 0)); /* Uses up nothing. */
    CHECK(!loss_check(&loss, 0, APP_UART_LOSS_OTHER_EVENT, 1));
    CHECK(!loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 0));
    CHECK(loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 0)); /* Posted later: new. */
}

static void test_ring_filling_again_is_a_new_overrun(void)
{
    app_uart_loss_t loss = { 0 };
    CHECK(loss_check(&loss, CAPACITY, APP_UART_LOSS_OTHER_EVENT, 5));
    CHECK(loss_check(&loss, CAPACITY, APP_UART_LOSS_OVERRUN_EVENT, 1));
    CHECK(!loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 0));
    CHECK(loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 0));
}

static void test_flush_reports_the_rest_of_a_burst_when_the_window_expires(void)
{
    app_uart_error_gate_t gate = { 0 };
    uint32_t count = 0;
    CHECK(!app_uart_error_gate_flush(&gate, 5 * SECOND_US, &count)); /* Never used. */
    CHECK(app_uart_error_gate(&gate, 0, &count));
    CHECK(!app_uart_error_gate_flush(&gate, 2 * SECOND_US, &count)); /* Nothing pending. */
    CHECK(app_uart_error_gate(&gate, 3 * SECOND_US, &count));
    CHECK(!app_uart_error_gate(&gate, 3 * SECOND_US + 1, &count));
    CHECK(!app_uart_error_gate(&gate, 3 * SECOND_US + 2, &count));
    CHECK(!app_uart_error_gate_flush(&gate, 4 * SECOND_US - 1, &count));
    CHECK(app_uart_error_gate_flush(&gate, 4 * SECOND_US, &count));
    CHECK(count == 2);
    CHECK(!app_uart_error_gate_flush(&gate, 9 * SECOND_US, &count)); /* Only once. */
}

static void test_flush_restarts_the_window(void)
{
    app_uart_error_gate_t gate = { 0 };
    uint32_t count = 0;
    CHECK(app_uart_error_gate(&gate, 0, &count));
    CHECK(!app_uart_error_gate(&gate, 1, &count));
    CHECK(app_uart_error_gate_flush(&gate, SECOND_US, &count));
    CHECK(count == 1);
    CHECK(!app_uart_error_gate(&gate, SECOND_US + 1, &count));
}

static void test_ring_filling_between_chunks_is_an_overrun(void)
{
    app_uart_loss_t loss = { 0 };
    CHECK(!loss_check(&loss, 4096, APP_UART_LOSS_OTHER_EVENT, 0));  /* Room at wake-up. */
    CHECK(!loss_check(&loss, 3072, APP_UART_LOSS_NO_EVENT, 0));     /* Before chunk 2. */
    CHECK(loss_check(&loss, CAPACITY, APP_UART_LOSS_NO_EVENT, 2));  /* Filled: chunk 3. */
    CHECK(!loss_check(&loss, FULL - 1, APP_UART_LOSS_NO_EVENT, 2)); /* Room again. */
    CHECK(!loss_check(&loss, 0, APP_UART_LOSS_OVERRUN_EVENT, 1));   /* Its own report. */
}

static void test_queue_counts_as_overflowed_when_it_was_full(void)
{
    CHECK(!app_uart_queue_overflowed(0, 64));
    CHECK(!app_uart_queue_overflowed(62, 64));
    CHECK(app_uart_queue_overflowed(63, 64)); /* Full before one was received. */
    CHECK(app_uart_queue_overflowed(64, 64)); /* Refilled since. */
}

int main(void)
{
    RUN_TEST(test_first_error_reports_at_once);
    RUN_TEST(test_errors_within_a_second_are_merged);
    RUN_TEST(test_window_restarts_after_each_report);
    RUN_TEST(test_nearly_full_ring_is_an_overrun_without_any_event);
    RUN_TEST(test_overrun_event_counts_when_the_ring_has_room);
    RUN_TEST(test_full_ring_and_its_own_event_count_once);
    RUN_TEST(test_events_already_queued_belong_to_the_full_ring);
    RUN_TEST(test_ring_filling_again_is_a_new_overrun);
    RUN_TEST(test_flush_reports_the_rest_of_a_burst_when_the_window_expires);
    RUN_TEST(test_flush_restarts_the_window);
    RUN_TEST(test_ring_filling_between_chunks_is_an_overrun);
    RUN_TEST(test_queue_counts_as_overflowed_when_it_was_full);
    return 0;
}
