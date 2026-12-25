// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_NET_STARTING,   /* Wi-Fi is not up yet. */
    APP_NET_JOINING,    /* Joining the saved network for the first time. */
    APP_NET_JOINED,     /* On the saved network, with an address. */
    APP_NET_RETRYING,   /* The saved network was lost; joining it again. */
    APP_NET_OWN,        /* The device's own network is up. */
    APP_NET_FAILED,     /* No network is up; see the component README. */
} app_net_state_t;

typedef struct {
    app_net_state_t state;
    char ssid[33];      /* Saved or own network; empty in STARTING and FAILED. */
    char password[65];  /* Own network only, else empty. */
    char ip[16];        /* The device's address in JOINED and OWN, else empty. */
    bool own_chosen;    /* The own network was asked for with app_net_use_own(). */
} app_net_info_t;

/* One network service per device. Lifecycle, threading and errors are in the
 * component README. */
esp_err_t app_net_start(void);  /* Returns at once; Wi-Fi comes up in the background. */
esp_err_t app_net_retry(void);  /* Asks to try the saved network again. */
esp_err_t app_net_use_own(void); /* Asks to leave the saved network for the own one. */
void app_net_get_info(app_net_info_t *out);

/* Texts for QR codes. ESP_ERR_INVALID_SIZE leaves out empty. */
esp_err_t app_net_wifi_qr(const char *ssid, const char *password, char *out, size_t cap);
esp_err_t app_net_page_qr(const char *ip, const char *pin, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
