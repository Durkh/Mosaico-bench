// SPDX-License-Identifier: Apache-2.0
/* Wi-Fi driver side of the service: one task owns the policy and the radio. */
#include "app_net.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "app_net_policy.h"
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

/* Apart from queue, used by the network task only. */
typedef struct {
    QueueHandle_t queue;
    app_net_policy_t policy;
    esp_netif_t *station_netif;
    esp_netif_t *own_netif;
    bool own_up;                /* The radio runs the own network, not the station. */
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

/* Loads the saved network into the station interface. *found tells whether there
 * is one; false is returned only when the driver refuses it. */
static bool configure_station(app_net_t *net, bool *found)
{
    app_config_wifi_t saved;
    const esp_err_t load_err = app_config_load_wifi(&saved);
    bool ok = true;
    *found = load_err == ESP_OK;
    if (*found) {
        wifi_sta_config_t *sta = &net->wifi_config.sta;
        static_assert(sizeof(sta->ssid) == sizeof(saved.ssid) - 1 &&
                      sizeof(sta->password) == sizeof(saved.password) - 1,
                      "station fields must hold the longest saved values");
        memset(&net->wifi_config, 0, sizeof(net->wifi_config));
        /* Full-length values carry no terminator in these fields. */
        memcpy(sta->ssid, saved.ssid, strlen(saved.ssid));
        memcpy(sta->password, saved.password, strlen(saved.password));
        sta->sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
        strlcpy(net->saved_ssid, saved.ssid, sizeof(net->saved_ssid));
        ok = succeeded(esp_wifi_set_config(WIFI_IF_STA, &net->wifi_config), "station setup");
        mbedtls_platform_zeroize(&net->wifi_config, sizeof(net->wifi_config));
    } else if (load_err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "saved network unusable: %s", esp_err_to_name(load_err));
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

/* The radio must be on: it is what makes esp_fill_random() truly random. */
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
    if (!succeeded(app_net_password_generate(esp_fill_random, net->own_password),
                   "password generation")) {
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
    const wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    return succeeded(esp_wifi_init(&config), "Wi-Fi init") &&
           succeeded(esp_wifi_set_storage(WIFI_STORAGE_RAM), "Wi-Fi storage") &&
           succeeded(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                on_event, net), "disconnect handler") &&
           succeeded(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                on_event, net), "address handler") &&
           succeeded(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                                on_event, net), "address loss handler");
}

static bool start_station(app_net_t *net, bool *found)
{
    net->own_up = false;
    /* No modem sleep: the radio stays on, which the random generator needs. */
    return succeeded(esp_wifi_set_mode(WIFI_MODE_STA), "station mode") &&
           configure_station(net, found) &&
           succeeded(esp_wifi_start(), "station start") &&
           succeeded(esp_wifi_set_ps(WIFI_PS_NONE), "power save setting");
}

static bool start_own_network(app_net_t *net)
{
    /* End the station's attempts so that its scans do not disturb the own network.
     * It may not be associated, so the result does not matter. */
    (void)esp_wifi_disconnect();
    if (!succeeded(esp_wifi_stop(), "station stop") ||
            !succeeded(esp_wifi_set_mode(WIFI_MODE_AP), "own network mode")) {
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
    net->own_up = true;
    return true;
}

static void fail(app_net_t *net)
{
    ESP_LOGW(TAG, "network unavailable until reboot");
    net->policy.state = APP_NET_FAILED;
    net->connect_pending = false;
    publish(net);
}

/* Feeds the policy and carries out what it asks for. */
static void dispatch(app_net_t *net, app_net_event_t event)
{
    const app_net_state_t before = net->policy.state;
    const int64_t now = now_ms();
    bool found;
    switch (app_net_policy_step(&net->policy, event, now)) {
    case NET_DO_JOIN:
        if (net->own_up &&
                (!succeeded(esp_wifi_stop(), "own network stop") || !start_station(net, &found))) {
            fail(net);
            return;
        }
        /* After a loss, wait a moment; several reports of one loss share one attempt. */
        if (!net->connect_pending) {
            net->connect_pending = true;
            net->connect_at_ms = event == NET_EV_LOST ? now + REJOIN_SPACING_MS : now;
        }
        break;
    case NET_DO_START_OWN:
        net->connect_pending = false;
        if (!start_own_network(net)) {
            fail(net);
            return;
        }
        ESP_LOGI(TAG, "own network up at %s", net->own_ip);
        break;
    case NET_DO_NOTHING:
        break;
    }
    if (net->policy.state != before) {
        publish(net);
    }
}

static void handle(app_net_t *net, const message_t *message)
{
    if (net->policy.state == APP_NET_FAILED) {
        return;
    }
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
        net->connect_pending = !succeeded(esp_wifi_connect(), "join attempt");
        net->connect_at_ms = now + REJOIN_SPACING_MS;
    }
}

static void network_task(void *arg)
{
    app_net_t *net = arg;
    bool found = false;
    /* The station starts first even without a saved network, so that the radio is
     * on before the password is drawn. */
    if (init_network_stack(net) && init_wifi(net) && start_station(net, &found) &&
            prepare_own_network(net)) {
        dispatch(net, found ? NET_EV_START_SAVED : NET_EV_START_NONE);
    } else {
        fail(net);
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

esp_err_t app_net_retry(void)
{
    if (!s_net) {
        return ESP_ERR_INVALID_STATE;
    }
    const message_t message = { .event = NET_EV_RETRY };
    return xQueueSend(s_net->queue, &message, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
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
