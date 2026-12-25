// SPDX-License-Identifier: Apache-2.0
/* Wi-Fi driver side of the service: one task owns the policy and the radio. */
#include "app_net.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "app_net_policy.h"
#include "bootloader_random.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"

#define TASK_STACK_SIZE     6144
#define TASK_PRIORITY       5
#define QUEUE_LENGTH        16
#define TICK_MS             100
#define EVENT_POST_MS       100
#define REJOIN_SPACING_MS   1000

#define OWN_SSID_FORMAT     "Mosaico-%02X%02X" /* Last two bytes of the AP MAC. */
#define OWN_SSID_SIZE       sizeof("Mosaico-0000")
#define OWN_CHANNEL         6
#define OWN_MAX_STATIONS    4

#define NVS_NAMESPACE       "bench"
#define NVS_KEY             "ap_pass"

static const char *TAG = "app_net";

typedef struct {
    app_net_event_t event;
    bool address_lost;          /* NET_EV_LOST while still associated. */
    esp_ip4_addr_t ip;          /* NET_EV_GOT_IP only. */
} message_t;

typedef enum {
    RADIO_OFF,                  /* Stopped, or left behind by a failed switch. */
    RADIO_STATION,
    RADIO_OWN,
} radio_t;

/* Apart from queue, used by the network task only. */
typedef struct {
    QueueHandle_t queue;
    app_net_policy_t policy;
    esp_netif_t *station_netif;
    esp_netif_t *own_netif;
    radio_t radio;
    bool refusal_logged;        /* A refused connect, since the state last changed. */
    bool connect_pending;
    int64_t connect_at_ms;
    char saved_ssid[33];
    char own_ssid[OWN_SSID_SIZE];
    char own_password[APP_NET_PASSWORD_LEN + 1];
    char station_ip[16];
    char own_ip[16];
    wifi_config_t wifi_config;  /* Scratch; cleared after each use. */
} app_net_t;

/* The single network service; lives until reboot. */
static app_net_t *s_net;
/* What other tasks see. */
static portMUX_TYPE s_info_lock = portMUX_INITIALIZER_UNLOCKED;
static app_net_info_t s_info;
static bool s_unavailable;      /* Initialization failed; guarded by s_info_lock. */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* Error texts name the failed step only, never a network or a password. */
static bool succeeded(esp_err_t err, const char *step)
{
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "%s failed: %s", step, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

static void publish(const app_net_t *net)
{
    const app_net_state_t state = net->policy.state;
    portENTER_CRITICAL(&s_info_lock);
    memset(&s_info, 0, sizeof(s_info));
    s_info.state = state;
    s_info.own_chosen = net->policy.own_chosen;
    if (state == APP_NET_OWN) {
        strlcpy(s_info.ssid, net->own_ssid, sizeof(s_info.ssid));
        strlcpy(s_info.password, net->own_password, sizeof(s_info.password));
        strlcpy(s_info.ip, net->own_ip, sizeof(s_info.ip));
    } else if (state != APP_NET_FAILED && state != APP_NET_STARTING) {
        strlcpy(s_info.ssid, net->saved_ssid, sizeof(s_info.ssid));
        if (state == APP_NET_JOINED) {
            strlcpy(s_info.ip, net->station_ip, sizeof(s_info.ip));
        }
    }
    portEXIT_CRITICAL(&s_info_lock);
}

static void post(app_net_t *net, const message_t *message)
{
    if (xQueueSend(net->queue, message, pdMS_TO_TICKS(EVENT_POST_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "network event dropped");
    }
}

/* Runs on the default event loop task: only forwards to the network task. */
static void on_event(void *ctx, esp_event_base_t base, int32_t id, void *data)
{
    message_t message = { .event = NET_EV_LOST };
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        message.event = NET_EV_GOT_IP;
        message.ip = ((const ip_event_got_ip_t *)data)->ip_info.ip;
    } else if (base == IP_EVENT) {
        message.address_lost = true;
    }
    post(ctx, &message);
}

static bool has_saved_network(void)
{
    app_config_wifi_t saved;
    const esp_err_t err = app_config_load_wifi(&saved);
    mbedtls_platform_zeroize(&saved, sizeof(saved));
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "saved network unusable: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

/* Loads the saved network into the station interface. */
static bool configure_station(app_net_t *net)
{
    app_config_wifi_t saved;
    bool ok = succeeded(app_config_load_wifi(&saved), "saved network");
    if (ok) {
        wifi_sta_config_t *sta = &net->wifi_config.sta;
        static_assert(sizeof(sta->ssid) == sizeof(saved.ssid) - 1 &&
                      sizeof(sta->password) == sizeof(saved.password) - 1,
                      "station fields must hold the longest saved values");
        memset(&net->wifi_config, 0, sizeof(net->wifi_config));
        /* Full-length values carry no terminator in these fields. */
        memcpy(sta->ssid, saved.ssid, strlen(saved.ssid));
        memcpy(sta->password, saved.password, strlen(saved.password));
        /* Left unset, a password would rule out WPA-only access points. */
        sta->threshold.authmode = saved.password[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
        sta->sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        strlcpy(net->saved_ssid, saved.ssid, sizeof(net->saved_ssid));
        ok = succeeded(esp_wifi_set_config(WIFI_IF_STA, &net->wifi_config), "station setup");
        mbedtls_platform_zeroize(&net->wifi_config, sizeof(net->wifi_config));
    }
    mbedtls_platform_zeroize(&saved, sizeof(saved));
    return ok;
}

static bool load_password(char password[APP_NET_PASSWORD_LEN + 1])
{
    size_t size = APP_NET_PASSWORD_LEN + 1;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_OK) {
        err = nvs_get_str(nvs, NVS_KEY, password, &size);
        nvs_close(nvs);
    }
    return err == ESP_OK && app_net_password_valid(password);
}

static esp_err_t save_password(const char *password)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, NVS_KEY, password);
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t create_password(char password[APP_NET_PASSWORD_LEN + 1])
{
    /* The radio is no dependable entropy source: an idle station may power it
     * down. On the ESP32-S31 this only enables the hardware generator, as startup
     * code already does. ESP-IDF's general advice to disable it again must not be
     * followed here: on this chip that switches the generator itself off. */
    bootloader_random_enable();
    return app_net_password_generate(esp_fill_random, password);
}

static bool prepare_own_network(app_net_t *net)
{
    uint8_t mac[6];
    if (!succeeded(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), "MAC address")) {
        return false;
    }
    snprintf(net->own_ssid, sizeof(net->own_ssid), OWN_SSID_FORMAT, mac[4], mac[5]);
    if (load_password(net->own_password)) {
        return true;
    }
    if (!succeeded(create_password(net->own_password), "password generation")) {
        return false;
    }
    const esp_err_t err = save_password(net->own_password);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "password not saved (%s); it lasts until reboot", esp_err_to_name(err));
    }
    return true;
}

static esp_netif_t *create_netif(const esp_netif_config_t *config,
                                 esp_err_t (*attach)(esp_netif_t *),
                                 esp_err_t (*set_handlers)(void))
{
    /* Unlike esp_netif_create_default_wifi_*(), this cannot abort. */
    esp_netif_t *netif = esp_netif_new(config);
    if (!netif) {
        ESP_LOGW(TAG, "network interface not created");
        return NULL;
    }
    if (!succeeded(attach(netif), "interface attach") ||
            !succeeded(set_handlers(), "interface handlers")) {
        return NULL; /* FAILED is final, so nothing is torn down. */
    }
    return netif;
}

static bool init_network_stack(app_net_t *net)
{
    if (!succeeded(esp_netif_init(), "network stack")) {
        return false;
    }
    const esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_ERR_INVALID_STATE && !succeeded(loop_err, "event loop")) {
        return false;
    }
    const esp_netif_config_t station = ESP_NETIF_DEFAULT_WIFI_STA();
    net->station_netif = create_netif(&station, esp_netif_attach_wifi_station,
                                      esp_wifi_set_default_wifi_sta_handlers);
    const esp_netif_config_t own = ESP_NETIF_DEFAULT_WIFI_AP();
    net->own_netif = create_netif(&own, esp_netif_attach_wifi_ap,
                                  esp_wifi_set_default_wifi_ap_handlers);
    return net->station_netif && net->own_netif;
}

static bool init_wifi(app_net_t *net)
{
    /* Larger than usual for a local; TASK_STACK_SIZE allows for it. */
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    /* The driver would only keep copies of settings that app_net supplies at every
     * start, and without a working NVS partition it would refuse to start at all. */
    config.nvs_enable = false;
    return succeeded(esp_wifi_init(&config), "Wi-Fi init") &&
           succeeded(esp_wifi_set_storage(WIFI_STORAGE_RAM), "Wi-Fi storage") &&
           succeeded(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                on_event, net), "disconnect handler") &&
           succeeded(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                on_event, net), "address handler") &&
           succeeded(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                                on_event, net), "address loss handler");
}

/* Before a change of mode. A driver that was never started may refuse, which must not
 * keep a network from starting. If it matters, a later step fails too. */
static void stop_radio(void)
{
    (void)succeeded(esp_wifi_stop(), "radio stop");
}

static bool start_station(app_net_t *net)
{
    net->radio = RADIO_OFF;
    stop_radio();
    const bool ok = succeeded(esp_wifi_set_mode(WIFI_MODE_STA), "station mode") &&
                    configure_station(net) &&
                    succeeded(esp_wifi_start(), "station start");
    if (ok) {
        net->radio = RADIO_STATION;
        /* For latency, not for entropy: with modem sleep, typed characters can wait
         * for the next beacon. The network works without it, so only warn. */
        (void)succeeded(esp_wifi_set_ps(WIFI_PS_NONE), "disabling modem sleep");
    }
    return ok;
}

static bool start_own_network(app_net_t *net)
{
    /* End the station's attempts so that its scans do not disturb the own network.
     * It may not be associated, so the result does not matter. */
    (void)esp_wifi_disconnect();
    net->radio = RADIO_OFF;
    stop_radio();
    if (!succeeded(esp_wifi_set_mode(WIFI_MODE_AP), "own network mode")) {
        return false;
    }
    wifi_ap_config_t *ap = &net->wifi_config.ap;
    memset(&net->wifi_config, 0, sizeof(net->wifi_config));
    ap->ssid_len = strlen(net->own_ssid);
    memcpy(ap->ssid, net->own_ssid, ap->ssid_len);
    memcpy(ap->password, net->own_password, strlen(net->own_password));
    ap->channel = OWN_CHANNEL;
    ap->max_connection = OWN_MAX_STATIONS;
    ap->authmode = WIFI_AUTH_WPA2_PSK;
    const bool configured = succeeded(esp_wifi_set_config(WIFI_IF_AP, &net->wifi_config),
                                      "own network setup");
    mbedtls_platform_zeroize(&net->wifi_config, sizeof(net->wifi_config));
    esp_netif_ip_info_t ip_info;
    if (!configured || !succeeded(esp_wifi_start(), "own network start") ||
            !succeeded(esp_netif_get_ip_info(net->own_netif, &ip_info), "own address")) {
        return false;
    }
    snprintf(net->own_ip, sizeof(net->own_ip), IPSTR, IP2STR(&ip_info.ip));
    net->radio = RADIO_OWN;
    ESP_LOGI(TAG, "own network up at %s", net->own_ip);
    return true;
}

static bool join(app_net_t *net, app_net_event_t cause)
{
    if (net->radio != RADIO_STATION && !start_station(net)) {
        return false;
    }
    /* After a loss, wait a moment; several reports of one loss share one attempt. */
    if (!net->connect_pending) {
        net->connect_pending = true;
        net->connect_at_ms = now_ms() + (cause == NET_EV_LOST ? REJOIN_SPACING_MS : 0);
    }
    return true;
}

/* Feeds the policy and carries out what it asks for. An action that fails is fed
 * back to the policy, which then asks for the next best thing or nothing. */
static void dispatch(app_net_t *net, app_net_event_t event)
{
    const app_net_state_t before = net->policy.state;
    bool done = false;
    while (!done) {
        switch (app_net_policy_step(&net->policy, event, now_ms())) {
        case NET_DO_JOIN:
            done = join(net, event);
            event = NET_EV_JOIN_FAILED;
            break;
        case NET_DO_START_OWN:
            net->connect_pending = false;
            done = start_own_network(net);
            event = NET_EV_OWN_FAILED;
            break;
        case NET_DO_NOTHING:
            done = true;
            break;
        }
    }
    if (net->policy.state != before) {
        net->refusal_logged = false;
        publish(net);
    }
}

static void give_up(app_net_t *net)
{
    ESP_LOGW(TAG, "network unavailable until reboot");
    portENTER_CRITICAL(&s_info_lock);
    s_unavailable = true;
    portEXIT_CRITICAL(&s_info_lock);
    dispatch(net, NET_EV_INIT_FAILED);
}

static void handle(app_net_t *net, const message_t *message)
{
    if (message->address_lost) {
        /* Without an address while joining or in the own network is no news.
         * When joined, leave the network too, so that joining starts afresh. */
        if (net->policy.state != APP_NET_JOINED) {
            return;
        }
        (void)esp_wifi_disconnect();
    }
    if (message->event == NET_EV_GOT_IP) {
        /* Stored first: JOINED must never be published without its address. */
        snprintf(net->station_ip, sizeof(net->station_ip), IPSTR, IP2STR(&message->ip));
    }
    dispatch(net, message->event);
    if (message->event == NET_EV_GOT_IP && net->policy.state == APP_NET_JOINED) {
        net->connect_pending = false;
        publish(net); /* A changed address leaves the state as it was. */
        ESP_LOGI(TAG, "joined the saved network at %s", net->station_ip);
    }
}

static void connect_when_due(app_net_t *net)
{
    const int64_t now = now_ms();
    if (net->connect_pending && now >= net->connect_at_ms) {
        /* A refused attempt brings no event, so try again until the deadline. */
        const esp_err_t err = esp_wifi_connect();
        net->connect_pending = err != ESP_OK;
        net->connect_at_ms = now + REJOIN_SPACING_MS;
        if (err != ESP_OK && !net->refusal_logged) {
            net->refusal_logged = true;
            (void)succeeded(err, "join attempt");
        }
    }
}

static void network_task(void *arg)
{
    app_net_t *net = arg;
    if (init_network_stack(net) && init_wifi(net) && prepare_own_network(net)) {
        dispatch(net, has_saved_network() ? NET_EV_START_SAVED : NET_EV_START_NONE);
    } else {
        give_up(net);
    }
    while (true) {
        message_t message;
        if (xQueueReceive(net->queue, &message, pdMS_TO_TICKS(TICK_MS)) == pdTRUE) {
            handle(net, &message);
        }
        dispatch(net, NET_EV_TICK);
        connect_when_due(net);
    }
}

esp_err_t app_net_start(void)
{
    if (s_net) {
        return ESP_ERR_INVALID_STATE;
    }
    app_net_t *net = calloc(1, sizeof(*net));
    if (!net) {
        return ESP_ERR_NO_MEM;
    }
    net->queue = xQueueCreate(QUEUE_LENGTH, sizeof(message_t));
    if (!net->queue ||
            xTaskCreate(network_task, "app_net", TASK_STACK_SIZE, net, TASK_PRIORITY,
                        NULL) != pdPASS) {
        if (net->queue) {
            vQueueDelete(net->queue);
        }
        free(net);
        return ESP_ERR_NO_MEM;
    }
    s_net = net;
    return ESP_OK;
}

static esp_err_t request(app_net_event_t event)
{
    portENTER_CRITICAL(&s_info_lock);
    const bool unavailable = s_unavailable;
    portEXIT_CRITICAL(&s_info_lock);
    if (!s_net || unavailable) {
        return ESP_ERR_INVALID_STATE;
    }
    const message_t message = { .event = event };
    return xQueueSend(s_net->queue, &message, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t app_net_retry(void)
{
    return request(NET_EV_RETRY);
}

esp_err_t app_net_use_own(void)
{
    return request(NET_EV_USE_OWN);
}

void app_net_get_info(app_net_info_t *out)
{
    if (!out) {
        return;
    }
    portENTER_CRITICAL(&s_info_lock);
    *out = s_info;
    portEXIT_CRITICAL(&s_info_lock);
}
