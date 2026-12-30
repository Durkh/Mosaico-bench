// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <string.h>

#include "app_pins.h"
#include "test_util.h"

static int s_changed;

static void on_changed(void *ctx)
{
    (void)ctx;
    s_changed++;
}

/* Bring the arbiter back to its power-on state: UART holds {10,11}, every
 * other tool idle, no pending confirmation. The state survives create(), so
 * each test normalises before it runs. */
static void reset_state(void)
{
    for (int t = APP_PIN_TOOL_COUNT - 1; t >= 0; t--) {
        const app_pin_tool_t tool = (app_pin_tool_t)t;
        app_pins_cancel(tool); /* no-op without a pending start */
        if (tool != APP_PIN_TOOL_UART && app_pins_is_running(tool)) {
            CHECK(app_pins_stop(tool) == ESP_OK);
        }
    }
    CHECK(app_pins_is_running(APP_PIN_TOOL_UART));
    s_changed = 0;
}

static void setup(void)
{
    reset_state();
    CHECK(app_pins_create(on_changed, NULL) == ESP_OK);
    s_changed = 0;
}

static void snapshot_all(app_pins_grant_t out[APP_PIN_TOOL_COUNT])
{
    /* The snapshot is in tool-enum order: out[tool] is that tool's grant. */
    CHECK(app_pins_snapshot(out, APP_PIN_TOOL_COUNT) == APP_PIN_TOOL_COUNT);
}

static void check_pins(const app_pins_grant_t *grant, const uint8_t *pins, uint8_t count)
{
    CHECK(grant->npins == count);
    CHECK(memcmp(grant->pins, pins, count) == 0);
}

static bool same_grant(const app_pins_grant_t *a, const app_pins_grant_t *b)
{
    return a->tool == b->tool && a->running == b->running && a->degraded == b->degraded &&
           a->npins == b->npins && memcmp(a->pins, b->pins, a->npins) == 0;
}

static void test_uart_granted_at_create(void)
{
    /* The state is valid from static initialization: this runs before any
     * create() call in the process. */
    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    CHECK(app_pins_snapshot(all, APP_PIN_TOOL_COUNT) == APP_PIN_TOOL_COUNT);
    CHECK(all[APP_PIN_TOOL_UART].tool == APP_PIN_TOOL_UART);
    CHECK(all[APP_PIN_TOOL_UART].running);
    CHECK(!all[APP_PIN_TOOL_UART].degraded);
    check_pins(&all[APP_PIN_TOOL_UART], (const uint8_t[]) {
        10, 11
    }, 2);
    for (int t = APP_PIN_TOOL_I2C; t < APP_PIN_TOOL_COUNT; t++) {
        CHECK(!all[t].running);
        CHECK(!all[t].degraded);
        CHECK(all[t].npins == 0);
    }

    /* create() only installs the changed callback; it resets nothing. */
    CHECK(app_pins_create(on_changed, NULL) == ESP_OK);
    snapshot_all(all);
    CHECK(all[APP_PIN_TOOL_UART].running);
    check_pins(&all[APP_PIN_TOOL_UART], (const uint8_t[]) {
        10, 11
    }, 2);
    CHECK(s_changed == 0);
}

static void test_stop_uart_refused(void)
{
    setup();
    CHECK(app_pins_stop(APP_PIN_TOOL_UART) == ESP_ERR_INVALID_STATE);
    CHECK(app_pins_is_running(APP_PIN_TOOL_UART));
    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    check_pins(&all[APP_PIN_TOOL_UART], (const uint8_t[]) {
        10, 11
    }, 2);
    CHECK(s_changed == 0); /* a refused stop changes nothing */
}

static void test_start_i2c_pwm_concurrent(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_I2C, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(n == 0);
    CHECK(app_pins_start(APP_PIN_TOOL_PWM, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(n == 0);

    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    CHECK(all[APP_PIN_TOOL_I2C].running);
    CHECK(!all[APP_PIN_TOOL_I2C].degraded);
    check_pins(&all[APP_PIN_TOOL_I2C], (const uint8_t[]) {
        0, 1
    }, 2);
    CHECK(all[APP_PIN_TOOL_PWM].running);
    CHECK(!all[APP_PIN_TOOL_PWM].degraded);
    check_pins(&all[APP_PIN_TOOL_PWM], (const uint8_t[]) {
        38
    }, 1);
    CHECK(all[APP_PIN_TOOL_UART].running); /* UART untouched */
    CHECK(s_changed == 2);                 /* one grant change each */
}

static void test_start_twice_refused(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_I2C, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(app_pins_start(APP_PIN_TOOL_I2C, conflicts, 4, &n) == APP_PINS_START_REFUSED);
    CHECK(n == 0);
    CHECK(app_pins_is_running(APP_PIN_TOOL_I2C));
}

static void test_spi_over_running_adc(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    /* ADC takes its optional pins: nothing else runs on 48/53 yet. */
    CHECK(app_pins_start(APP_PIN_TOOL_ADC, conflicts, 4, &n) == APP_PINS_START_OK);
    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    CHECK(!all[APP_PIN_TOOL_ADC].degraded);
    check_pins(&all[APP_PIN_TOOL_ADC], (const uint8_t[]) {
        46, 47, 48, 53
    }, 4);

    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_NEED_CONFIRM);
    CHECK(n == 1);
    CHECK(conflicts[0].tool == APP_PIN_TOOL_ADC);
    CHECK(conflicts[0].npins == 2);
    CHECK(memcmp(conflicts[0].pins, (const uint8_t[]) {
        48, 53
    }, 2) == 0);

    /* Nothing is granted until the confirmation. */
    snapshot_all(all);
    CHECK(!all[APP_PIN_TOOL_SPI].running);
    CHECK(all[APP_PIN_TOOL_SPI].npins == 0);
    CHECK(s_changed == 1); /* only the ADC start so far */
}

static void test_confirm_takes_pool(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_ADC, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_NEED_CONFIRM);
    CHECK(app_pins_confirm(APP_PIN_TOOL_SPI) == ESP_OK);

    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    CHECK(all[APP_PIN_TOOL_SPI].running);
    CHECK(!all[APP_PIN_TOOL_SPI].degraded);
    check_pins(&all[APP_PIN_TOOL_SPI], (const uint8_t[]) {
        19, 48, 53, 55
    }, 4);
    CHECK(all[APP_PIN_TOOL_ADC].running);
    CHECK(all[APP_PIN_TOOL_ADC].degraded);
    check_pins(&all[APP_PIN_TOOL_ADC], (const uint8_t[]) {
        46, 47
    }, 2);
    CHECK(s_changed == 2); /* SPI granted, ADC degraded */

    /* The pending confirmation is consumed. */
    CHECK(app_pins_confirm(APP_PIN_TOOL_SPI) == ESP_ERR_INVALID_STATE);
}

static void test_stop_spi_returns_pool(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_ADC, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_NEED_CONFIRM);
    CHECK(app_pins_confirm(APP_PIN_TOOL_SPI) == ESP_OK);
    s_changed = 0;

    CHECK(app_pins_stop(APP_PIN_TOOL_SPI) == ESP_OK);
    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    CHECK(!all[APP_PIN_TOOL_SPI].running);
    CHECK(all[APP_PIN_TOOL_SPI].npins == 0);
    /* The running degraded ADC re-acquires the pool in the same call. */
    CHECK(all[APP_PIN_TOOL_ADC].running);
    CHECK(!all[APP_PIN_TOOL_ADC].degraded);
    check_pins(&all[APP_PIN_TOOL_ADC], (const uint8_t[]) {
        46, 47, 48, 53
    }, 4);
    CHECK(s_changed == 1); /* the stop fires changed once for the whole
                             * operation: SPI grant dropped, ADC re-acquired */
}

static void test_adc_starts_degraded(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_OK);
    /* ADC's optional pins held by SPI are not a conflict: it starts degraded. */
    CHECK(app_pins_start(APP_PIN_TOOL_ADC, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(n == 0);

    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    CHECK(all[APP_PIN_TOOL_ADC].running);
    CHECK(all[APP_PIN_TOOL_ADC].degraded);
    check_pins(&all[APP_PIN_TOOL_ADC], (const uint8_t[]) {
        46, 47
    }, 2);
    CHECK(all[APP_PIN_TOOL_SPI].running);
    check_pins(&all[APP_PIN_TOOL_SPI], (const uint8_t[]) {
        19, 48, 53, 55
    }, 4);
    CHECK(s_changed == 2);
}

static void test_cancel_changes_nothing(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_ADC, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_NEED_CONFIRM);
    s_changed = 0;

    app_pins_grant_t before[APP_PIN_TOOL_COUNT];
    app_pins_grant_t after[APP_PIN_TOOL_COUNT];
    snapshot_all(before);
    CHECK(app_pins_cancel(APP_PIN_TOOL_SPI) == ESP_OK);
    snapshot_all(after);
    for (int t = 0; t < APP_PIN_TOOL_COUNT; t++) {
        CHECK(same_grant(&before[t], &after[t]));
    }
    CHECK(s_changed == 0);

    /* The pending start is gone: a fresh request needs a fresh confirmation. */
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_NEED_CONFIRM);
}

static void test_second_request_refused(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(app_pins_start(APP_PIN_TOOL_ADC, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_NEED_CONFIRM);
    /* A second request for the same tool while pending is refused... */
    CHECK(app_pins_start(APP_PIN_TOOL_SPI, conflicts, 4, &n) == APP_PINS_START_REFUSED);
    CHECK(n == 0);
    /* ...and the pending confirmation is kept: confirm still executes it. */
    CHECK(app_pins_confirm(APP_PIN_TOOL_SPI) == ESP_OK);
    app_pins_grant_t all[APP_PIN_TOOL_COUNT];
    snapshot_all(all);
    CHECK(all[APP_PIN_TOOL_SPI].running);
}

static void test_confirm_without_pending(void)
{
    setup();
    CHECK(app_pins_confirm(APP_PIN_TOOL_I2C) == ESP_ERR_INVALID_STATE);
    CHECK(app_pins_cancel(APP_PIN_TOOL_I2C) == ESP_ERR_INVALID_STATE);
    CHECK(!app_pins_is_running(APP_PIN_TOOL_I2C));
}

static void test_changed_count(void)
{
    setup();
    app_pins_conflict_t conflicts[4];
    size_t n = 99;
    CHECK(s_changed == 0);
    CHECK(app_pins_start(APP_PIN_TOOL_I2C, conflicts, 4, &n) == APP_PINS_START_OK);
    CHECK(s_changed == 1); /* one OK start fires changed exactly once */
    CHECK(app_pins_stop(APP_PIN_TOOL_I2C) == ESP_OK);
    CHECK(s_changed == 2); /* and one plain stop, likewise once */
}

int main(void)
{
    RUN_TEST(test_uart_granted_at_create);
    RUN_TEST(test_stop_uart_refused);
    RUN_TEST(test_start_i2c_pwm_concurrent);
    RUN_TEST(test_start_twice_refused);
    RUN_TEST(test_spi_over_running_adc);
    RUN_TEST(test_confirm_takes_pool);
    RUN_TEST(test_stop_spi_returns_pool);
    RUN_TEST(test_adc_starts_degraded);
    RUN_TEST(test_cancel_changes_nothing);
    RUN_TEST(test_second_request_refused);
    RUN_TEST(test_confirm_without_pending);
    RUN_TEST(test_changed_count);
    return 0;
}
