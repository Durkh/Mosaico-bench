// SPDX-License-Identifier: Apache-2.0
#include <string.h>

#include "app_net_policy.h"
#include "test_util.h"

#define HOUR_MS 3600000

static app_net_action_t step(app_net_policy_t *policy, app_net_event_t event, int64_t now_ms)
{
    return app_net_policy_step(policy, event, now_ms);
}

static void test_without_a_saved_network_the_own_one_starts(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_NONE, 0) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
}

static void test_saved_network_is_joined(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(policy.state == APP_NET_JOINING);
    CHECK(step(&policy, NET_EV_GOT_IP, 3000) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_JOINED);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_JOINED);
}

static void test_failures_while_joining_keep_the_first_deadline(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_LOST, 2000) == NET_DO_JOIN);
    CHECK(policy.state == APP_NET_JOINING);
    CHECK(step(&policy, NET_EV_TICK, 14999) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 15000) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
}

static void join_then_lose(app_net_policy_t *policy, int64_t lost_ms)
{
    CHECK(step(policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(policy, NET_EV_GOT_IP, 3000) == NET_DO_NOTHING);
    CHECK(step(policy, NET_EV_LOST, lost_ms) == NET_DO_JOIN);
    CHECK(policy->state == APP_NET_RETRYING);
}

static void test_lost_network_is_joined_again(void)
{
    app_net_policy_t policy = { 0 };
    join_then_lose(&policy, HOUR_MS);
    CHECK(step(&policy, NET_EV_LOST, HOUR_MS + 1000) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_GOT_IP, HOUR_MS + 29000) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_JOINED);
    CHECK(step(&policy, NET_EV_TICK, 2 * HOUR_MS) == NET_DO_NOTHING);
}

static void test_network_that_stays_lost_gives_way_to_the_own_one(void)
{
    app_net_policy_t policy = { 0 };
    join_then_lose(&policy, HOUR_MS);
    CHECK(step(&policy, NET_EV_LOST, HOUR_MS + 20000) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS + 29999) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS + 30000) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
}

static void test_own_network_stays_until_a_retry(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_TICK, 15000) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_RETRY, HOUR_MS) == NET_DO_JOIN);
    CHECK(policy.state == APP_NET_JOINING);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS + 14999) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS + 15000) == NET_DO_START_OWN);
}

static void test_late_station_events_leave_the_own_network_alone(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_TICK, 15000) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_GOT_IP, 15001) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_OWN);
    CHECK(step(&policy, NET_EV_LOST, 15002) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_OWN);
}

static void test_retry_without_a_saved_network_does_nothing(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_NONE, 0) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_RETRY, 1000) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_OWN);
}

static void test_retry_while_joining_or_joined_does_nothing(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_RETRY, 10000) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 15000) == NET_DO_START_OWN);
    policy = (app_net_policy_t) {
        0
    };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_GOT_IP, 1) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_RETRY, 2) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_JOINED);
}

static void test_own_network_can_be_chosen_while_joined(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_GOT_IP, 3000) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_USE_OWN, 4000) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN && policy.own_chosen);
    CHECK(step(&policy, NET_EV_USE_OWN, 4001) == NET_DO_NOTHING); /* Pressed twice. */
    CHECK(step(&policy, NET_EV_LOST, 4002) == NET_DO_NOTHING);    /* From the switch. */
    CHECK(step(&policy, NET_EV_GOT_IP, 4003) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_OWN && policy.own_chosen);

    CHECK(step(&policy, NET_EV_RETRY, HOUR_MS) == NET_DO_JOIN);
    CHECK(policy.state == APP_NET_JOINING && !policy.own_chosen);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS + 15000) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN && !policy.own_chosen); /* Now for want of the saved one. */
    CHECK(step(&policy, NET_EV_USE_OWN, HOUR_MS + 15001) == NET_DO_NOTHING);
    CHECK(!policy.own_chosen);
}

/* The network was lost just before the press, or a retry goes on. */
static void test_own_network_can_be_chosen_while_joining(void)
{
    app_net_policy_t policy = { 0 };
    join_then_lose(&policy, HOUR_MS);
    CHECK(step(&policy, NET_EV_USE_OWN, HOUR_MS + 1) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN && policy.own_chosen);
    CHECK(step(&policy, NET_EV_RETRY, HOUR_MS + 2) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_USE_OWN, HOUR_MS + 3) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_TICK, 2 * HOUR_MS) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_OWN && policy.own_chosen);
}

/* Its later tries are for the own network too, not for the saved one. */
static void test_chosen_own_network_that_fails_stays_chosen(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_GOT_IP, 1) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_USE_OWN, 2) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_OWN_FAILED, 3) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_FAILED);
    CHECK(step(&policy, NET_EV_LOST, 4) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 30003) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN && policy.own_chosen);
}

static void test_failed_join_action_gives_way_to_the_own_network(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_SAVED, 0) == NET_DO_JOIN);
    CHECK(step(&policy, NET_EV_JOIN_FAILED, 1) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
    CHECK(step(&policy, NET_EV_JOIN_FAILED, 2) == NET_DO_NOTHING);
    policy = (app_net_policy_t) {
        0
    };
    join_then_lose(&policy, HOUR_MS);
    CHECK(step(&policy, NET_EV_JOIN_FAILED, HOUR_MS) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
}

/* Leaves the policy FAILED since now_ms, with a saved network. */
static void fail_both_networks(app_net_policy_t *policy, int64_t now_ms)
{
    CHECK(step(policy, NET_EV_START_SAVED, now_ms) == NET_DO_JOIN);
    CHECK(step(policy, NET_EV_JOIN_FAILED, now_ms) == NET_DO_START_OWN);
    CHECK(step(policy, NET_EV_OWN_FAILED, now_ms) == NET_DO_NOTHING);
    CHECK(policy->state == APP_NET_FAILED);
}

static void test_failed_own_network_is_tried_again_every_30_s(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_START_NONE, 0) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_OWN_FAILED, 100) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_FAILED);
    CHECK(step(&policy, NET_EV_GOT_IP, 200) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_LOST, 300) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 30099) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 30100) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
    CHECK(step(&policy, NET_EV_OWN_FAILED, 30200) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 60199) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 60200) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_TICK, HOUR_MS) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_OWN);
}

static void test_retry_restarts_a_failed_network(void)
{
    app_net_policy_t policy = { 0 };
    fail_both_networks(&policy, 0);
    CHECK(step(&policy, NET_EV_RETRY, 1000) == NET_DO_JOIN);
    CHECK(policy.state == APP_NET_JOINING);
    CHECK(step(&policy, NET_EV_TICK, 15999) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_TICK, 16000) == NET_DO_START_OWN);
    policy = (app_net_policy_t) {
        0
    };
    CHECK(step(&policy, NET_EV_START_NONE, 0) == NET_DO_START_OWN);
    CHECK(step(&policy, NET_EV_OWN_FAILED, 0) == NET_DO_NOTHING);
    CHECK(step(&policy, NET_EV_RETRY, 1000) == NET_DO_START_OWN);
    CHECK(policy.state == APP_NET_OWN);
}

static void test_failed_initialization_is_final(void)
{
    app_net_policy_t policy = { 0 };
    CHECK(step(&policy, NET_EV_INIT_FAILED, 0) == NET_DO_NOTHING);
    CHECK(policy.state == APP_NET_FAILED);
    for (app_net_event_t event = NET_EV_START_SAVED; event <= NET_EV_INIT_FAILED; event++) {
        CHECK(step(&policy, event, HOUR_MS) == NET_DO_NOTHING);
        CHECK(policy.state == APP_NET_FAILED);
    }
}

/* Random source that replays a fixed byte sequence, repeating its last byte. */
static const uint8_t *s_bytes;
static size_t s_bytes_left;

static void replay(void *buf, size_t len)
{
    uint8_t *out = buf;
    for (size_t i = 0; i < len; i++) {
        out[i] = *s_bytes;
        if (s_bytes_left > 1) {
            s_bytes++;
            s_bytes_left--;
        }
    }
}

static esp_err_t generate(const uint8_t *bytes, size_t len,
                          char out[APP_NET_PASSWORD_LEN + 1])
{
    s_bytes = bytes;
    s_bytes_left = len;
    return app_net_password_generate(replay, out);
}

static void test_password_draws_only_from_the_alphabet_without_bias(void)
{
    /* 248..255 would favour the start of the 31-character alphabet. */
    static const uint8_t bytes[] = { 255, 248, 0, 30, 31, 247, 1, 2, 3, 4, 5, 6 };
    char password[APP_NET_PASSWORD_LEN + 1];
    CHECK(generate(bytes, sizeof(bytes), password) == ESP_OK);
    CHECK(strcmp(password, "a9a9bcdefg") == 0);
    CHECK(app_net_password_valid(password));
}

static void test_password_fails_on_a_stuck_source(void)
{
    static const uint8_t bytes[] = { 0, 255 };
    char password[APP_NET_PASSWORD_LEN + 1];
    CHECK(generate(bytes, sizeof(bytes), password) == ESP_FAIL);
    CHECK(password[0] == '\0');
}

static void test_only_exact_passwords_from_the_alphabet_are_valid(void)
{
    CHECK(app_net_password_valid("abcdefghjk"));
    CHECK(app_net_password_valid("mnpqrstuvw"));
    CHECK(app_net_password_valid("xyz2345678"));
    CHECK(!app_net_password_valid(""));
    CHECK(!app_net_password_valid("abcdefghj"));
    CHECK(!app_net_password_valid("abcdefghjkm"));
    const char *bad = "ilo01A- .";
    for (size_t i = 0; bad[i]; i++) {
        char password[] = "abcdefghjk"; /* pragma: allowlist secret */
        password[4] = bad[i];
        CHECK(!app_net_password_valid(password));
    }
    CHECK(!app_net_password_valid(NULL));
}

int main(void)
{
    RUN_TEST(test_without_a_saved_network_the_own_one_starts);
    RUN_TEST(test_saved_network_is_joined);
    RUN_TEST(test_failures_while_joining_keep_the_first_deadline);
    RUN_TEST(test_lost_network_is_joined_again);
    RUN_TEST(test_network_that_stays_lost_gives_way_to_the_own_one);
    RUN_TEST(test_own_network_stays_until_a_retry);
    RUN_TEST(test_late_station_events_leave_the_own_network_alone);
    RUN_TEST(test_retry_without_a_saved_network_does_nothing);
    RUN_TEST(test_retry_while_joining_or_joined_does_nothing);
    RUN_TEST(test_own_network_can_be_chosen_while_joined);
    RUN_TEST(test_own_network_can_be_chosen_while_joining);
    RUN_TEST(test_chosen_own_network_that_fails_stays_chosen);
    RUN_TEST(test_failed_join_action_gives_way_to_the_own_network);
    RUN_TEST(test_failed_own_network_is_tried_again_every_30_s);
    RUN_TEST(test_retry_restarts_a_failed_network);
    RUN_TEST(test_failed_initialization_is_final);
    RUN_TEST(test_password_draws_only_from_the_alphabet_without_bias);
    RUN_TEST(test_password_fails_on_a_stuck_source);
    RUN_TEST(test_only_exact_passwords_from_the_alphabet_are_valid);
    return 0;
}
