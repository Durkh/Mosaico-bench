// SPDX-License-Identifier: Apache-2.0
/* The pin arbiter's portable core: the grant logic is pure C with no
 * allocation, so it builds and runs unchanged on the host (tests/host). Its
 * only device dependency is a FreeRTOS critical section that serializes
 * mutations; a compile-time seam (ESP_PLATFORM) makes that a no-op in the
 * single-threaded host tests, which have no FreeRTOS. Rules and the pin map
 * are in the component README. */
#include "app_pins.h"

#include <string.h>

#ifdef ESP_PLATFORM /* ESP-IDF target build: a real critical section. */
#include "freertos/FreeRTOS.h"

/* Serializes the read-modify-write of s_state across the viewer tasks that can
 * start/stop/confirm tools concurrently. A critical section, not a mutex: the
 * sections are short pure computation and notify() is always called outside
 * them, so no callback or blocking call ever runs while it is held. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
#define PINS_LOCK()   portENTER_CRITICAL(&s_lock)
#define PINS_UNLOCK() portEXIT_CRITICAL(&s_lock)
#else /* Host tests: single-threaded and the host shim has no FreeRTOS, so
       * locking is a no-op and the grant logic is exercised unchanged. */
#define PINS_LOCK()   ((void)0)
#define PINS_UNLOCK() ((void)0)
#endif

#define APP_PINS_GRANT_MAX 6 /* Width of app_pins_grant_t.pins. */

typedef struct {
    const uint8_t *required; uint8_t nrequired; /* held by every running grant */
    const uint8_t *optional; uint8_t noptional; /* held only while free */
} app_pins_map_t;

static const uint8_t s_uart_pins[] = {10, 11};
static const uint8_t s_i2c_pins[] = {0, 1};
static const uint8_t s_spi_pins[] = {55, 53, 19, 48};
static const uint8_t s_adc_required[] = {46, 47};
static const uint8_t s_adc_optional[] = {48, 53};
static const uint8_t s_pwm_pins[] = {38};

static const app_pins_map_t s_map[APP_PIN_TOOL_COUNT] = {
    [APP_PIN_TOOL_UART] = {s_uart_pins, 2, NULL, 0},
    [APP_PIN_TOOL_I2C] = {s_i2c_pins, 2, NULL, 0},
    [APP_PIN_TOOL_SPI] = {s_spi_pins, 4, NULL, 0},
    [APP_PIN_TOOL_ADC] = {s_adc_required, 2, s_adc_optional, 2},
    [APP_PIN_TOOL_PWM] = {s_pwm_pins, 1, NULL, 0},
};

static const char *const s_names[APP_PIN_TOOL_COUNT] = {"uart", "i2c", "spi", "adc", "pwm"};

typedef struct {
    bool running;
    bool degraded;   /* an optional pin is held by another running tool */
    bool pending;    /* a start is waiting for confirm/cancel */
    uint8_t pins[APP_PINS_GRANT_MAX]; /* granted GPIOs, ascending; empty when idle */
    uint8_t npins;
} tool_state_t;

/* Valid from static initialization: UART holds {10,11} and runs; every other
 * tool is idle. app_pins_create() installs the callback and resets nothing. */
static tool_state_t s_state[APP_PIN_TOOL_COUNT] = {
    [APP_PIN_TOOL_UART] = {.running = true, .pins = {10, 11}, .npins = 2},
};

static void (*s_changed)(void *);
static void *s_changed_ctx;

/* Fires once per state-changing operation, coalescing every grant/degrade
 * change the operation makes; operations that change nothing do not fire. */
static void notify(void)
{
    if (s_changed != NULL) {
        s_changed(s_changed_ctx);
    }
}

static bool tool_valid(app_pin_tool_t tool)
{
    return (int)tool >= 0 && (int)tool < APP_PIN_TOOL_COUNT;
}

static bool map_is_optional(const app_pins_map_t *map, uint8_t pin)
{
    for (uint8_t i = 0; i < map->noptional; i++) {
        if (map->optional[i] == pin) {
            return true;
        }
    }
    return false;
}

/* True while no tool other than `except` holds the pin. */
static bool pin_free(uint8_t pin, app_pin_tool_t except)
{
    for (int t = 0; t < APP_PIN_TOOL_COUNT; t++) {
        if ((app_pin_tool_t)t == except) {
            continue;
        }
        const tool_state_t *st = &s_state[t];
        for (uint8_t i = 0; i < st->npins; i++) {
            if (st->pins[i] == pin) {
                return false;
            }
        }
    }
    return true;
}

static void remove_pin(app_pin_tool_t tool, uint8_t pin)
{
    tool_state_t *st = &s_state[tool];
    for (uint8_t i = 0; i < st->npins; i++) {
        if (st->pins[i] == pin) {
            memmove(&st->pins[i], &st->pins[i + 1], st->npins - i - 1);
            st->npins--;
            return;
        }
    }
}

/* Rebuilds a running tool's grant from its map: required pins are always
 * taken (grants are gated by the conflict scan, so they are free), an
 * optional pin only while free. Returns true when the grant changed. */
static bool refresh_grant(app_pin_tool_t tool)
{
    const app_pins_map_t *map = &s_map[tool];
    tool_state_t *st = &s_state[tool];
    uint8_t pins[APP_PINS_GRANT_MAX];
    uint8_t n = 0;
    bool degraded = false;

    for (uint8_t i = 0; i < map->nrequired; i++) {
        pins[n++] = map->required[i];
    }
    for (uint8_t i = 0; i < map->noptional; i++) {
        const uint8_t pin = map->optional[i];
        if (pin_free(pin, tool)) {
            pins[n++] = pin;
        } else {
            degraded = true;
        }
    }
    for (uint8_t i = 1; i < n; i++) { /* insertion sort keeps them ascending */
        const uint8_t pin = pins[i];
        uint8_t j = i;
        while (j > 0 && pins[j - 1] > pin) {
            pins[j] = pins[j - 1];
            j--;
        }
        pins[j] = pin;
    }

    const bool changed = st->degraded != degraded || st->npins != n ||
                         (st->npins == n && memcmp(st->pins, pins, n) != 0);
    if (changed) {
        st->degraded = degraded;
        st->npins = n;
        memcpy(st->pins, pins, n);
        if (n < APP_PINS_GRANT_MAX) {
            memset(&st->pins[n], 0, APP_PINS_GRANT_MAX - n);
        }
    }
    return changed;
}

static void sort_conflict_pins(app_pins_conflict_t *slots, uint8_t nfound)
{
    for (uint8_t i = 0; i < nfound; i++) { /* sort each holder's pins ascending */
        app_pins_conflict_t *slot = &slots[i];
        for (uint8_t p = 1; p < slot->npins; p++) {
            const uint8_t pin = slot->pins[p];
            uint8_t j = p;
            while (j > 0 && slot->pins[j - 1] > pin) {
                slot->pins[j] = slot->pins[j - 1];
                j--;
            }
            slot->pins[j] = pin;
        }
    }
}

/* The pins of tool's full set held by other running tools, one entry per
 * holder with its pins ascending. ADC's optional pins held by SPI are not a
 * conflict: ADC starts degraded instead. Returns the number of holders; the
 * result never exceeds cap. */
static uint8_t scan_conflicts(app_pin_tool_t tool, app_pins_conflict_t *out, uint8_t cap)
{
    const app_pins_map_t *map = &s_map[tool];
    uint8_t nfound = 0;
    for (int t = 0; t < APP_PIN_TOOL_COUNT; t++) {
        const app_pin_tool_t other = (app_pin_tool_t)t;
        if (other == tool || !s_state[other].running) {
            continue;
        }
        app_pins_conflict_t *slot = NULL;
        for (uint8_t i = 0; i < map->nrequired + map->noptional; i++) {
            const uint8_t pin = i < map->nrequired ? map->required[i] : map->optional[i - map->nrequired];
            bool held = false;
            const tool_state_t *st = &s_state[other];
            for (uint8_t p = 0; p < st->npins; p++) {
                held = held || st->pins[p] == pin;
            }
            if (!held) {
                continue;
            }
            if (tool == APP_PIN_TOOL_ADC && other == APP_PIN_TOOL_SPI && map_is_optional(map, pin)) {
                continue; /* a degraded start, not a conflict */
            }
            if (slot == NULL) {
                if (nfound >= cap) {
                    sort_conflict_pins(out, nfound);
                    return nfound;
                }
                slot = &out[nfound++];
                slot->tool = other;
                slot->npins = 0;
            }
            if (slot->npins < sizeof(slot->pins)) {
                slot->pins[slot->npins++] = pin;
            }
        }
    }
    sort_conflict_pins(out, nfound);
    return nfound;
}

static void clear_grant(app_pin_tool_t tool)
{
    tool_state_t *st = &s_state[tool];
    st->running = false;
    st->degraded = false;
    st->npins = 0;
    memset(st->pins, 0, sizeof(st->pins));
}

esp_err_t app_pins_create(void (*changed)(void *), void *ctx)
{
    s_changed = changed;
    s_changed_ctx = ctx;
    return ESP_OK;
}

app_pins_start_t app_pins_start(app_pin_tool_t tool, app_pins_conflict_t *conflicts, size_t cap, size_t *nconflicts)
{
    if (nconflicts != NULL) {
        *nconflicts = 0;
    }
    if (!tool_valid(tool)) {
        return APP_PINS_START_REFUSED;
    }
    bool fire = false;
    app_pins_start_t result;
    PINS_LOCK();
    tool_state_t *st = &s_state[tool];
    if (st->running || st->pending) {
        result = APP_PINS_START_REFUSED;
    } else {
        app_pins_conflict_t found[APP_PIN_TOOL_COUNT];
        const uint8_t nfound = scan_conflicts(tool, found, APP_PIN_TOOL_COUNT);
        if (nfound > 0) {
            st->pending = true;
            const size_t written = nfound < cap ? nfound : cap;
            if (conflicts != NULL) {
                for (size_t i = 0; i < written; i++) {
                    conflicts[i] = found[i];
                }
            }
            if (nconflicts != NULL) {
                *nconflicts = written;
            }
            result = APP_PINS_START_NEED_CONFIRM;
        } else {
            st->running = true;
            st->pending = false;
            refresh_grant(tool);
            fire = true;
            result = APP_PINS_START_OK;
        }
    }
    PINS_UNLOCK();
    if (fire) {
        notify();
    }
    return result;
}

esp_err_t app_pins_confirm(app_pin_tool_t tool)
{
    if (!tool_valid(tool)) {
        return ESP_ERR_INVALID_ARG;
    }
    bool fire = false;
    esp_err_t result;
    PINS_LOCK();
    tool_state_t *st = &s_state[tool];
    if (!st->pending) {
        result = ESP_ERR_INVALID_STATE;
    } else if (st->running) {
        /* Stale request: the tool started another way in the meantime. */
        st->pending = false;
        result = ESP_ERR_INVALID_STATE;
    } else {
        /* Take the conflicting pins from their holders, grant the requester so
         * the holders see the pins as taken, then refresh the holders (an ADC
         * loses its optional pins and turns degraded). One coalesced changed
         * firing covers the whole operation. */
        app_pins_conflict_t found[APP_PIN_TOOL_COUNT];
        const uint8_t nfound = scan_conflicts(tool, found, APP_PIN_TOOL_COUNT);
        for (uint8_t i = 0; i < nfound; i++) {
            for (uint8_t p = 0; p < found[i].npins; p++) {
                remove_pin(found[i].tool, found[i].pins[p]);
            }
        }
        st->running = true;
        st->pending = false;
        bool changed = refresh_grant(tool);
        for (uint8_t i = 0; i < nfound; i++) {
            changed = refresh_grant(found[i].tool) || changed;
        }
        fire = changed;
        result = ESP_OK;
    }
    PINS_UNLOCK();
    if (fire) {
        notify();
    }
    return result;
}

esp_err_t app_pins_cancel(app_pin_tool_t tool)
{
    if (!tool_valid(tool)) {
        return ESP_ERR_INVALID_ARG;
    }
    PINS_LOCK();
    tool_state_t *st = &s_state[tool];
    esp_err_t result;
    if (!st->pending) {
        result = ESP_ERR_INVALID_STATE;
    } else {
        st->pending = false;
        result = ESP_OK;
    }
    PINS_UNLOCK();
    return result;
}

esp_err_t app_pins_stop(app_pin_tool_t tool)
{
    if (!tool_valid(tool)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tool == APP_PIN_TOOL_UART) {
        return ESP_ERR_INVALID_STATE; /* the UART always runs */
    }
    PINS_LOCK();
    tool_state_t *st = &s_state[tool];
    const esp_err_t result = st->running ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (st->running) {
        clear_grant(tool); /* the grant drop always changes state */

        /* Re-acquisition: a running tool picks up any optional pin that just
         * became free (a degraded ADC takes the pool back when SPI stops). One
         * coalesced changed firing covers the whole operation. */
        for (int t = 0; t < APP_PIN_TOOL_COUNT; t++) {
            const app_pin_tool_t other = (app_pin_tool_t)t;
            if (s_state[other].running) {
                refresh_grant(other);
            }
        }
    }
    PINS_UNLOCK();
    if (result == ESP_OK) {
        notify();
    }
    return result;
}

size_t app_pins_snapshot(app_pins_grant_t *out, size_t cap)
{
    if (out == NULL) {
        return 0;
    }
    const size_t n = cap < APP_PIN_TOOL_COUNT ? cap : APP_PIN_TOOL_COUNT;
    PINS_LOCK(); /* a consistent view of every grant */
    for (size_t i = 0; i < n; i++) {
        const tool_state_t *st = &s_state[i];
        out[i].tool = (app_pin_tool_t)i;
        out[i].running = st->running;
        out[i].degraded = st->degraded;
        out[i].npins = st->npins;
        memcpy(out[i].pins, st->pins, st->npins);
        if (st->npins < APP_PINS_GRANT_MAX) {
            memset(&out[i].pins[st->npins], 0, APP_PINS_GRANT_MAX - st->npins);
        }
    }
    PINS_UNLOCK();
    return n;
}

bool app_pins_is_running(app_pin_tool_t tool)
{
    return tool_valid(tool) && s_state[tool].running;
}

const char *app_pins_tool_name(app_pin_tool_t tool)
{
    return tool_valid(tool) ? s_names[tool] : NULL;
}
