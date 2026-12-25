// SPDX-License-Identifier: Apache-2.0
/* Portable decisions: which network to use, and the own network's password. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_net.h"

#define APP_NET_JOIN_TIMEOUT_MS   15000 /* At start and on request. */
#define APP_NET_REJOIN_TIMEOUT_MS 30000 /* After losing a joined network. */
#define APP_NET_OWN_RETRY_MS      30000 /* After the own network failed to start. */
#define APP_NET_PASSWORD_LEN      10

typedef enum {
    NET_EV_START_SAVED,     /* Started, with a saved network. */
    NET_EV_START_NONE,      /* Started, without one. */
    NET_EV_GOT_IP,
    NET_EV_LOST,            /* Disconnected, a join failed or the address was lost. */
    NET_EV_TICK,            /* Time passed. */
    NET_EV_RETRY,           /* app_net_retry(). */
    NET_EV_USE_OWN,         /* app_net_use_own(). */
    NET_EV_JOIN_FAILED,     /* NET_DO_JOIN could not be carried out. */
    NET_EV_OWN_FAILED,      /* NET_DO_START_OWN could not be carried out. */
    NET_EV_INIT_FAILED,     /* Wi-Fi could not be initialized. */
} app_net_event_t;

typedef enum {
    NET_DO_NOTHING,
    NET_DO_JOIN,
    NET_DO_START_OWN,
} app_net_action_t;

/* Zero-initialize before the start event. Single-task use. */
typedef struct {
    app_net_state_t state;
    /* End of the join (JOINING, RETRYING) or next own-network try (FAILED). */
    int64_t deadline_ms;
    bool has_saved;
    bool own_chosen;        /* The user left the saved network; until the next join. */
    bool final;             /* FAILED for good: initialization failed. */
} app_net_policy_t;

app_net_action_t app_net_policy_step(app_net_policy_t *policy, app_net_event_t event,
                                     int64_t now_ms);

/* Fills buf with len random bytes. */
typedef void (*app_net_random_fn)(void *buf, size_t len);

/* APP_NET_PASSWORD_LEN characters that are hard to confuse when typed, each
 * equally likely. ESP_FAIL, with out empty, if the source does not deliver. */
esp_err_t app_net_password_generate(app_net_random_fn random,
                                    char out[APP_NET_PASSWORD_LEN + 1]);
/* Whether a stored password is one app_net_password_generate() could have made. */
bool app_net_password_valid(const char *password);
