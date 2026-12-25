// SPDX-License-Identifier: Apache-2.0
#include "app_net_policy.h"

#include <string.h>

/* No i, l, o, 0 or 1. */
static const char PASSWORD_ALPHABET[] = "abcdefghjkmnpqrstuvwxyz23456789"; /* pragma: allowlist secret */
#define ALPHABET_SIZE       (sizeof(PASSWORD_ALPHABET) - 1)
/* Bytes from here up would favour the first characters, so they are redrawn. */
#define BYTE_DRAW_LIMIT     (256 - 256 % ALPHABET_SIZE)
#define MAX_PASSWORD_DRAWS  256 /* A working source needs about APP_NET_PASSWORD_LEN. */

static app_net_action_t join(app_net_policy_t *policy, app_net_state_t state,
                             int64_t deadline_ms)
{
    policy->state = state;
    policy->deadline_ms = deadline_ms;
    policy->own_chosen = false;
    return NET_DO_JOIN;
}

static app_net_action_t start_own(app_net_policy_t *policy)
{
    policy->state = APP_NET_OWN;
    return NET_DO_START_OWN;
}

app_net_action_t app_net_policy_step(app_net_policy_t *policy, app_net_event_t event,
                                     int64_t now_ms)
{
    const app_net_state_t state = policy->state;
    const bool joining = state == APP_NET_JOINING || state == APP_NET_RETRYING;
    if (policy->final) {
        return NET_DO_NOTHING;
    }
    switch (event) {
    case NET_EV_START_SAVED:
        policy->has_saved = true;
        return join(policy, APP_NET_JOINING, now_ms + APP_NET_JOIN_TIMEOUT_MS);
    case NET_EV_START_NONE:
        policy->has_saved = false;
        return start_own(policy);
    case NET_EV_GOT_IP:
        if (joining) {
            policy->state = APP_NET_JOINED;
        }
        break;
    case NET_EV_LOST:
        if (state == APP_NET_JOINED) {
            return join(policy, APP_NET_RETRYING, now_ms + APP_NET_REJOIN_TIMEOUT_MS);
        }
        if (joining) {
            return NET_DO_JOIN; /* The deadline stands. */
        }
        break;
    case NET_EV_TICK:
        if ((joining || state == APP_NET_FAILED) && now_ms >= policy->deadline_ms) {
            return start_own(policy);
        }
        break;
    case NET_EV_RETRY:
        if ((state == APP_NET_OWN || state == APP_NET_FAILED) && policy->has_saved) {
            return join(policy, APP_NET_JOINING, now_ms + APP_NET_JOIN_TIMEOUT_MS);
        }
        if (state == APP_NET_FAILED) {
            return start_own(policy);
        }
        break;
    case NET_EV_USE_OWN:
        if (joining || state == APP_NET_JOINED) {
            policy->own_chosen = true;
            return start_own(policy);
        }
        break;
    case NET_EV_JOIN_FAILED:
        if (joining) {
            return start_own(policy);
        }
        break;
    case NET_EV_OWN_FAILED:
        if (state == APP_NET_OWN) {
            policy->state = APP_NET_FAILED;
            policy->deadline_ms = now_ms + APP_NET_OWN_RETRY_MS;
        }
        break;
    case NET_EV_INIT_FAILED:
        policy->state = APP_NET_FAILED;
        policy->final = true;
        break;
    }
    return NET_DO_NOTHING;
}

esp_err_t app_net_password_generate(app_net_random_fn random,
                                    char out[APP_NET_PASSWORD_LEN + 1])
{
    size_t length = 0;
    for (int draw = 0; draw < MAX_PASSWORD_DRAWS && length < APP_NET_PASSWORD_LEN; draw++) {
        uint8_t byte;
        random(&byte, sizeof(byte));
        if (byte < BYTE_DRAW_LIMIT) {
            out[length++] = PASSWORD_ALPHABET[byte % ALPHABET_SIZE];
        }
    }
    const bool complete = length == APP_NET_PASSWORD_LEN;
    out[complete ? length : 0] = '\0';
    return complete ? ESP_OK : ESP_FAIL;
}

bool app_net_password_valid(const char *password)
{
    return password && strlen(password) == APP_NET_PASSWORD_LEN &&
           strspn(password, PASSWORD_ALPHABET) == APP_NET_PASSWORD_LEN;
}
