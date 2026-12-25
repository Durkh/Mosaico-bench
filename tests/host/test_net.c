// SPDX-License-Identifier: Apache-2.0
/* Runs the real network task against a fake Wi-Fi driver. The service is started once
 * and never ends, so this is one story: each step sees what the task made of the one
 * before it. The stop call fails throughout: that must never keep a network from
 * starting. */
#include <string.h>

#include "app_config.h"
#include "app_net.h"
#include "idf_shim.h"
#include "test_util.h"

#define MINUTE_MS   60000
#define SAVED_SSID  "Workshop"

esp_event_base_t const WIFI_EVENT = "wifi", IP_EVENT = "ip";

struct idf_netif {
    bool own;
};

static struct {
    esp_event_handler_t handler;
    void *handler_ctx;
    wifi_mode_t mode;
    bool started, associated;
    esp_err_t own_start_result;
    int stops, connects, own_starts;
    char own_ssid[33];
} wifi;

/* --- The fake driver --- */

static void raise_event(esp_event_base_t base, int32_t id, void *data)
{
    wifi.handler(wifi.handler_ctx, base, id, data);
}

esp_err_t esp_event_loop_create_default(void)
{
    return ESP_OK;
}

esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
                                     esp_event_handler_t handler, void *ctx)
{
    (void)base, (void)id;
    wifi.handler = handler;
    wifi.handler_ctx = ctx;
    return ESP_OK;
}

esp_err_t esp_netif_init(void)
{
    return ESP_OK;
}

esp_netif_t *esp_netif_new(const esp_netif_config_t *config)
{
    static struct idf_netif netifs[2];
    netifs[config->own].own = config->own;
    return &netifs[config->own];
}

esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *out)
{
    CHECK(netif->own);
    out->ip.addr = 192 | 168 << 8 | 4 << 16 | 1 << 24;
    return ESP_OK;
}

esp_err_t esp_netif_attach_wifi_station(esp_netif_t *netif)
{
    CHECK(!netif->own);
    return ESP_OK;
}

esp_err_t esp_netif_attach_wifi_ap(esp_netif_t *netif)
{
    CHECK(netif->own);
    return ESP_OK;
}

esp_err_t esp_wifi_set_default_wifi_sta_handlers(void)
{
    return ESP_OK;
}

esp_err_t esp_wifi_set_default_wifi_ap_handlers(void)
{
    return ESP_OK;
}

esp_err_t esp_wifi_init(const wifi_init_config_t *config)
{
    CHECK(!config->nvs_enable);
    return ESP_OK;
}

esp_err_t esp_wifi_set_storage(int storage)
{
    CHECK(storage == WIFI_STORAGE_RAM);
    return ESP_OK;
}

esp_err_t esp_wifi_set_mode(wifi_mode_t mode)
{
    wifi.mode = mode;
    return ESP_OK;
}

esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *config)
{
    if (interface == WIFI_IF_AP) {
        CHECK(wifi.mode == WIFI_MODE_AP && config->ap.authmode == WIFI_AUTH_WPA2_PSK);
        memcpy(wifi.own_ssid, config->ap.ssid, config->ap.ssid_len);
    } else {
        CHECK(wifi.mode == WIFI_MODE_STA);
        CHECK(strcmp((const char *)config->sta.ssid, SAVED_SSID) == 0);
    }
    return ESP_OK;
}

esp_err_t esp_wifi_set_ps(int mode)
{
    CHECK(mode == WIFI_PS_NONE);
    return ESP_OK;
}

esp_err_t esp_wifi_start(void)
{
    if (wifi.mode == WIFI_MODE_AP) {
        wifi.own_starts++;
        wifi.started = wifi.own_start_result == ESP_OK;
        return wifi.own_start_result;
    }
    wifi.started = true;
    return ESP_OK;
}

esp_err_t esp_wifi_stop(void)
{
    wifi.stops++;
    wifi.started = false;
    return ESP_FAIL;
}

esp_err_t esp_wifi_connect(void)
{
    CHECK(wifi.started && wifi.mode == WIFI_MODE_STA);
    wifi.connects++;
    return ESP_OK;
}

esp_err_t esp_wifi_disconnect(void)
{
    if (!wifi.associated) {
        return ESP_FAIL;
    }
    wifi.associated = false;
    raise_event(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
    return ESP_OK;
}

esp_err_t esp_read_mac(uint8_t *mac, int type)
{
    CHECK(type == ESP_MAC_WIFI_SOFTAP);
    memcpy(mac, "\x02\x00\x00\x00\xAB\x12", 6);
    return ESP_OK;
}

void esp_fill_random(void *data, size_t len)
{
    memset(data, 0, len);
}

void bootloader_random_enable(void)
{
}

esp_err_t app_config_load_wifi(app_config_wifi_t *out)
{
    memset(out, 0, sizeof(*out));
    strcpy(out->ssid, SAVED_SSID);
    return ESP_OK;
}

/* --- The story --- */

static void get_address(void)
{
    ip_event_got_ip_t event = { .ip_info.ip.addr = 10 | 7 << 24 };
    wifi.associated = true;
    raise_event(IP_EVENT, IP_EVENT_STA_GOT_IP, &event);
}

static app_net_info_t check_state(app_net_state_t state)
{
    app_net_info_t info;
    app_net_get_info(&info);
    CHECK(info.state == state);
    return info;
}

static app_net_info_t check_own(bool chosen)
{
    const app_net_info_t info = check_state(APP_NET_OWN);
    CHECK(info.own_chosen == chosen);
    CHECK(strcmp(info.ssid, "Mosaico-AB12") == 0 && strcmp(info.ip, "192.168.4.1") == 0);
    CHECK(strcmp(wifi.own_ssid, info.ssid) == 0 && strlen(info.password) == 10);
    CHECK(wifi.started && wifi.mode == WIFI_MODE_AP);
    return info;
}

static void joins_although_stop_failed(void)
{
    CHECK(wifi.stops == 1 && wifi.connects == 1);
    CHECK(!check_state(APP_NET_JOINING).own_chosen);
    get_address();
}

static void joined_then_own_network_pressed_twice(void)
{
    const app_net_info_t info = check_state(APP_NET_JOINED);
    CHECK(strcmp(info.ip, "10.0.0.7") == 0 && info.password[0] == '\0' && !info.own_chosen);
    CHECK(app_net_use_own() == ESP_OK);
    CHECK(app_net_use_own() == ESP_OK);
}

/* Leaving the saved network raised a disconnect event, which came after the switch. */
static void own_network_is_up(void)
{
    (void)check_own(true);
    CHECK(!wifi.associated && wifi.own_starts == 1);
    ip_event_got_ip_t late = { .ip_info.ip.addr = 10 | 9 << 24 };
    raise_event(IP_EVENT, IP_EVENT_STA_GOT_IP, &late);
    raise_event(IP_EVENT, IP_EVENT_STA_LOST_IP, NULL);
}

static void own_network_stayed_until_retry(void)
{
    (void)check_own(true);
    CHECK(wifi.connects == 1 && wifi.own_starts == 1);
    CHECK(app_net_retry() == ESP_OK);
}

static void retry_joins_again(void)
{
    CHECK(!check_state(APP_NET_JOINING).own_chosen);
    CHECK(wifi.connects == 2);
    get_address();
}

static void joined_again_and_own_network_will_not_start(void)
{
    (void)check_state(APP_NET_JOINED);
    wifi.own_start_result = ESP_FAIL;
    CHECK(app_net_use_own() == ESP_OK);
}

static void chosen_network_failed(void)
{
    CHECK(check_state(APP_NET_FAILED).ssid[0] == '\0');
    CHECK(wifi.own_starts == 2);
    wifi.own_start_result = ESP_OK;
}

static void chosen_network_started_later(void)
{
    (void)check_own(true);
    CHECK(wifi.own_starts == 3 && wifi.connects == 2);
    CHECK(app_net_retry() == ESP_OK);
}

static void own_network_after_a_failed_join_is_not_chosen(void)
{
    (void)check_own(false);
}

static const struct {
    int after_ms;
    void (*step)(void);
} STORY[] = {
    { 200, joins_although_stop_failed },
    { 200, joined_then_own_network_pressed_twice },
    { 200, own_network_is_up },
    { 60 * MINUTE_MS, own_network_stayed_until_retry },
    { 200, retry_joins_again },
    { 200, joined_again_and_own_network_will_not_start },
    { 200, chosen_network_failed },
    { 31000, chosen_network_started_later },
    { 16000, own_network_after_a_failed_join_is_not_chosen },
};
#define STORY_STEPS (sizeof(STORY) / sizeof(STORY[0]))

static size_t s_step;
static int64_t s_step_us;

static bool continue_story(void)
{
    if (idf_time_us - s_step_us >= STORY[s_step].after_ms * INT64_C(1000)) {
        STORY[s_step].step();
        s_step++;
        s_step_us = idf_time_us;
    }
    return s_step < STORY_STEPS;
}

static void test_networks_as_the_user_chooses(void)
{
    CHECK(app_net_retry() == ESP_ERR_INVALID_STATE);
    CHECK(app_net_use_own() == ESP_ERR_INVALID_STATE);
    CHECK(app_net_start() == ESP_OK);
    idf_on_idle = continue_story;
    idf_run_task("app_net");
    CHECK(s_step == STORY_STEPS);
}

int main(void)
{
    RUN_TEST(test_networks_as_the_user_chooses);
    return 0;
}
