// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "app_auth.h"
#include "app_panel.h"
#include "app_record.h"
#include "esp_err.h"
#include "esp_gsp.h"

/* Connects the device screen to the services. Call once, after app_uart_start() and
 * app_net_start(), which may have failed. Borrows record, auth and ui until reboot; auth
 * may be NULL. Fills *out only on ESP_OK; otherwise ESP_ERR_NO_MEM. */
esp_err_t panel_ports_create(esp_gsp_handle_t ui, app_record_handle_t record,
                             app_auth_handle_t auth, app_panel_ports_t *out);
