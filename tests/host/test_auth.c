// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <string.h>

#include "app_auth.h"
#include "test_util.h"

#define DEVICE_IP "192.168.4.1"
#define LOCKOUT_MS 30000
#define SESSIONS 8
#define PIN_SPACE 1000000u
#define PIN_LIMIT 4294000000u /* Largest multiple of PIN_SPACE that fits a uint32_t. */

/* 4-byte requests draw the PIN from a script; longer ones yield a distinct token each time. */
static uint32_t s_pin_values[2];
static unsigned s_pin_draws;
static uint8_t s_token_seed;
static int s_lock_depth;
static unsigned s_lock_count;

static void fake_random(void *buf, size_t len)
{
    uint8_t *bytes = buf;
    if (len == sizeof(uint32_t)) {
        const uint32_t value = s_pin_values[s_pin_draws == 0 ? 0 : 1];
        s_pin_draws++;
        for (size_t i = 0; i < len; i++) {
            bytes[i] = (uint8_t)(value >> (8 * i)); /* little-endian */
        }
        return;
    }
    s_token_seed++;
    for (size_t i = 0; i < len; i++) {
        bytes[i] = (uint8_t)(s_token_seed + 0xa0 + i);
    }
}

static void fake_lock(void *ctx)
{
    CHECK(ctx == &s_lock_depth);
    CHECK(s_lock_depth == 0);
    s_lock_depth++;
    s_lock_count++;
}

static void fake_unlock(void *ctx)
{
    CHECK(ctx == &s_lock_depth);
    CHECK(s_lock_depth == 1);
    s_lock_depth--;
}

static void script_pin(uint32_t first, uint32_t later)
{
    s_pin_values[0] = first;
    s_pin_values[1] = later;
    s_pin_draws = 0;
    s_token_seed = 0;
}

static app_auth_handle_t create_auth(void)
{
    script_pin(42, 42);
    const app_auth_config_t config = { .random = fake_random };
    app_auth_handle_t auth = NULL;
    CHECK(app_auth_create(&config, &auth) == ESP_OK);
    CHECK(auth != NULL);
    return auth;
}

static app_auth_result_t login(app_auth_handle_t auth, const char *pin, int64_t now_ms)
{
    char token[APP_AUTH_TOKEN_LEN + 1];
    return app_auth_login(auth, pin, now_ms, token);
}

static void test_create_rejects_bad_config(void)
{
    app_auth_handle_t auth = NULL;
    app_auth_config_t config = { .random = fake_random };
    CHECK(app_auth_create(NULL, &auth) == ESP_ERR_INVALID_ARG);
    CHECK(app_auth_create(&config, NULL) == ESP_ERR_INVALID_ARG);
    config.lock = fake_lock;
    CHECK(app_auth_create(&config, &auth) == ESP_ERR_INVALID_ARG);
    config.lock = NULL;
    config.unlock = fake_unlock;
    CHECK(app_auth_create(&config, &auth) == ESP_ERR_INVALID_ARG);
    config.unlock = NULL;
    config.random = NULL;
    CHECK(app_auth_create(&config, &auth) == ESP_ERR_INVALID_ARG);
    CHECK(auth == NULL);
}

static void test_pin_is_six_digits(void)
{
    app_auth_handle_t auth = create_auth();
    CHECK(strcmp(app_auth_pin(auth), "000042") == 0);
    app_auth_destroy(&auth);
    CHECK(auth == NULL);
    app_auth_destroy(&auth);
    app_auth_destroy(NULL);
}

static void test_pin_rejects_biased_values(void)
{
    const app_auth_config_t config = { .random = fake_random };
    app_auth_handle_t auth = NULL;

    script_pin(PIN_LIMIT, 7);
    CHECK(app_auth_create(&config, &auth) == ESP_OK);
    CHECK(strcmp(app_auth_pin(auth), "000007") == 0);
    CHECK(s_pin_draws == 2);
    app_auth_destroy(&auth);

    script_pin(PIN_LIMIT - 1, 7);
    CHECK(app_auth_create(&config, &auth) == ESP_OK);
    CHECK(strcmp(app_auth_pin(auth), "999999") == 0);
    app_auth_destroy(&auth);
}

static void test_broken_random_fails_create(void)
{
    const app_auth_config_t config = { .random = fake_random };
    app_auth_handle_t auth = NULL;
    script_pin(UINT32_MAX, UINT32_MAX);
    CHECK(app_auth_create(&config, &auth) == ESP_FAIL);
    CHECK(auth == NULL);
    CHECK(s_pin_draws > 1 && s_pin_draws <= 64);
}

static void test_login_issues_token(void)
{
    app_auth_handle_t auth = create_auth();
    char token[APP_AUTH_TOKEN_LEN + 1];
    CHECK(app_auth_login(auth, "000042", 0, token) == APP_AUTH_OK);
    CHECK(strlen(token) == APP_AUTH_TOKEN_LEN);
    CHECK(strcmp(token, "a1a2a3a4a5a6a7a8a9aaabacadaeafb0") == 0);
    CHECK(app_auth_check(auth, token));
    app_auth_destroy(&auth);
}

static void test_check_rejects_other_tokens(void)
{
    app_auth_handle_t auth = create_auth();
    char token[APP_AUTH_TOKEN_LEN + 1];
    CHECK(!app_auth_check(auth, "")); /* No session yet. */
    CHECK(app_auth_login(auth, "000042", 0, token) == APP_AUTH_OK);

    CHECK(!app_auth_check(auth, ""));
    CHECK(!app_auth_check(auth, NULL));
    CHECK(!app_auth_check(NULL, token));

    char other[APP_AUTH_TOKEN_LEN + 2];
    memcpy(other, token, APP_AUTH_TOKEN_LEN);
    other[APP_AUTH_TOKEN_LEN - 1] = '\0';
    CHECK(!app_auth_check(auth, other));

    memcpy(other, token, APP_AUTH_TOKEN_LEN);
    other[APP_AUTH_TOKEN_LEN] = '0';
    other[APP_AUTH_TOKEN_LEN + 1] = '\0';
    CHECK(!app_auth_check(auth, other));

    memcpy(other, token, APP_AUTH_TOKEN_LEN + 1);
    other[0] ^= 1;
    CHECK(!app_auth_check(auth, other));
    memcpy(other, token, APP_AUTH_TOKEN_LEN + 1);
    other[APP_AUTH_TOKEN_LEN - 1] ^= 1;
    CHECK(!app_auth_check(auth, other));
    app_auth_destroy(&auth);
}

static void test_wrong_pins_give_no_token(void)
{
    app_auth_handle_t auth = create_auth();
    const char *const wrong[] = { "000043", "", NULL, "00004", "0000420" };
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        char token[APP_AUTH_TOKEN_LEN + 1] = "stale";
        CHECK(app_auth_login(auth, wrong[i], 0, token) == APP_AUTH_WRONG_PIN);
        CHECK(token[0] == '\0');
    }
    app_auth_destroy(&auth);
}

static void test_lockout_after_five_wrong_pins(void)
{
    app_auth_handle_t auth = create_auth();
    const int64_t start = 1000;
    for (int i = 0; i < 5; i++) {
        CHECK(login(auth, "111111", start) == APP_AUTH_WRONG_PIN);
    }
    char token[APP_AUTH_TOKEN_LEN + 1] = "stale";
    CHECK(app_auth_login(auth, "000042", start, token) == APP_AUTH_LOCKED);
    CHECK(token[0] == '\0');
    /* Attempts while locked neither extend the lockout nor count. */
    CHECK(login(auth, "111111", start + LOCKOUT_MS - 1) == APP_AUTH_LOCKED);
    CHECK(login(auth, "000042", start + LOCKOUT_MS - 1) == APP_AUTH_LOCKED);
    CHECK(login(auth, "000042", start + LOCKOUT_MS) == APP_AUTH_OK);
    app_auth_destroy(&auth);
}

static void test_lockout_runs_from_the_fifth_wrong_pin(void)
{
    app_auth_handle_t auth = create_auth();
    const int64_t fifth = 20000;
    for (int i = 0; i < 4; i++) {
        CHECK(login(auth, "111111", i * 1000) == APP_AUTH_WRONG_PIN);
    }
    CHECK(login(auth, "111111", fifth) == APP_AUTH_WRONG_PIN);
    CHECK(login(auth, "000042", fifth + LOCKOUT_MS - 1) == APP_AUTH_LOCKED);
    CHECK(login(auth, "000042", fifth + LOCKOUT_MS) == APP_AUTH_OK);
    app_auth_destroy(&auth);
}

static void test_malformed_pins_count_as_wrong(void)
{
    app_auth_handle_t auth = create_auth();
    const char *const malformed[] = { "", NULL, "00004", "0000420", "abcdef" };
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        CHECK(login(auth, malformed[i], 0) == APP_AUTH_WRONG_PIN);
    }
    CHECK(login(auth, "000042", 0) == APP_AUTH_LOCKED);
    app_auth_destroy(&auth);
}

static void test_count_restarts_after_lockout(void)
{
    app_auth_handle_t auth = create_auth();
    for (int i = 0; i < 5; i++) {
        CHECK(login(auth, "111111", 0) == APP_AUTH_WRONG_PIN);
    }
    for (int i = 0; i < 5; i++) {
        CHECK(login(auth, "111111", LOCKOUT_MS) == APP_AUTH_WRONG_PIN);
    }
    CHECK(login(auth, "000042", LOCKOUT_MS) == APP_AUTH_LOCKED);
    app_auth_destroy(&auth);
}

static void test_success_resets_count_and_sessions_survive_lockout(void)
{
    app_auth_handle_t auth = create_auth();
    char token[APP_AUTH_TOKEN_LEN + 1];
    for (int i = 0; i < 4; i++) {
        CHECK(login(auth, "111111", 0) == APP_AUTH_WRONG_PIN);
    }
    CHECK(app_auth_login(auth, "000042", 0, token) == APP_AUTH_OK);
    for (int i = 0; i < 5; i++) {
        CHECK(login(auth, "111111", 0) == APP_AUTH_WRONG_PIN);
    }
    CHECK(login(auth, "000042", 0) == APP_AUTH_LOCKED);
    CHECK(app_auth_check(auth, token));
    app_auth_destroy(&auth);
}

static void test_ninth_login_evicts_oldest(void)
{
    app_auth_handle_t auth = create_auth();
    char tokens[SESSIONS + 2][APP_AUTH_TOKEN_LEN + 1];
    for (int i = 0; i < SESSIONS; i++) {
        CHECK(app_auth_login(auth, "000042", 0, tokens[i]) == APP_AUTH_OK);
    }
    for (int i = 0; i < SESSIONS; i++) {
        CHECK(app_auth_check(auth, tokens[i]));
    }
    CHECK(app_auth_login(auth, "000042", 0, tokens[SESSIONS]) == APP_AUTH_OK);
    CHECK(!app_auth_check(auth, tokens[0]));
    for (int i = 1; i <= SESSIONS; i++) {
        CHECK(app_auth_check(auth, tokens[i]));
    }
    CHECK(app_auth_login(auth, "000042", 0, tokens[SESSIONS + 1]) == APP_AUTH_OK);
    CHECK(!app_auth_check(auth, tokens[1]));
    CHECK(app_auth_check(auth, tokens[2]));
    app_auth_destroy(&auth);
}

static void test_lock_is_balanced(void)
{
    script_pin(42, 42);
    const app_auth_config_t config = {
        .random = fake_random, .lock = fake_lock, .unlock = fake_unlock, .lock_ctx = &s_lock_depth,
    };
    app_auth_handle_t auth = NULL;
    CHECK(app_auth_create(&config, &auth) == ESP_OK);
    char token[APP_AUTH_TOKEN_LEN + 1];
    CHECK(app_auth_login(auth, "111111", 0, token) == APP_AUTH_WRONG_PIN);
    CHECK(app_auth_login(auth, "000042", 0, token) == APP_AUTH_OK);
    CHECK(app_auth_check(auth, token));
    CHECK(s_lock_count == 3);
    CHECK(s_lock_depth == 0);
    app_auth_destroy(&auth);
}

static void test_host_ok(void)
{
    CHECK(app_auth_host_ok(DEVICE_IP, DEVICE_IP));
    CHECK(app_auth_host_ok(DEVICE_IP ":80", DEVICE_IP));
    CHECK(!app_auth_host_ok("evil.example", DEVICE_IP));
    CHECK(!app_auth_host_ok(NULL, DEVICE_IP));
    CHECK(!app_auth_host_ok("", DEVICE_IP));
    CHECK(!app_auth_host_ok(DEVICE_IP ":8080", DEVICE_IP));
    CHECK(!app_auth_host_ok(DEVICE_IP ":", DEVICE_IP));
    CHECK(!app_auth_host_ok(DEVICE_IP ".evil.example", DEVICE_IP));
    CHECK(!app_auth_host_ok("192.168.4.10", DEVICE_IP));
    CHECK(!app_auth_host_ok("192.168.4.", DEVICE_IP));
    CHECK(!app_auth_host_ok(DEVICE_IP, ""));
    CHECK(!app_auth_host_ok("", ""));
    CHECK(!app_auth_host_ok(":80", ""));
    CHECK(!app_auth_host_ok(DEVICE_IP, NULL));
}

static void test_origin_ok(void)
{
    CHECK(app_auth_origin_ok("http://" DEVICE_IP, DEVICE_IP));
    CHECK(app_auth_origin_ok("http://" DEVICE_IP ":80", DEVICE_IP ":80"));
    CHECK(!app_auth_origin_ok("https://" DEVICE_IP, DEVICE_IP));
    CHECK(!app_auth_origin_ok("http://evil", DEVICE_IP));
    CHECK(!app_auth_origin_ok("http://" DEVICE_IP ".evil.example", DEVICE_IP));
    CHECK(!app_auth_origin_ok("null", DEVICE_IP));
    CHECK(!app_auth_origin_ok("", DEVICE_IP));
    CHECK(!app_auth_origin_ok(NULL, DEVICE_IP));
    CHECK(!app_auth_origin_ok("http://" DEVICE_IP, NULL));
    CHECK(!app_auth_origin_ok("http://", ""));
}

int main(void)
{
    RUN_TEST(test_create_rejects_bad_config);
    RUN_TEST(test_pin_is_six_digits);
    RUN_TEST(test_pin_rejects_biased_values);
    RUN_TEST(test_broken_random_fails_create);
    RUN_TEST(test_login_issues_token);
    RUN_TEST(test_check_rejects_other_tokens);
    RUN_TEST(test_wrong_pins_give_no_token);
    RUN_TEST(test_lockout_after_five_wrong_pins);
    RUN_TEST(test_lockout_runs_from_the_fifth_wrong_pin);
    RUN_TEST(test_malformed_pins_count_as_wrong);
    RUN_TEST(test_count_restarts_after_lockout);
    RUN_TEST(test_success_resets_count_and_sessions_survive_lockout);
    RUN_TEST(test_ninth_login_evicts_oldest);
    RUN_TEST(test_lock_is_balanced);
    RUN_TEST(test_host_ok);
    RUN_TEST(test_origin_ok);
    return 0;
}
