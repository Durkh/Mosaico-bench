# app_net

Keeps the device reachable over Wi-Fi: it joins the network saved by Vibe Mode
when it can and otherwise starts its own. It owns the Wi-Fi driver and its two
network interfaces. It depends on `app_config` (saved network), ESP-IDF's Wi-Fi,
event and netif components, `esp_timer`, Mbed TLS zeroization and NVS.

## Usage

```c
ESP_ERROR_CHECK(nvs_flash_init());      /* required before app_net_start */
ESP_ERROR_CHECK(app_net_start());

app_net_info_t info;
app_net_get_info(&info);                /* poll; there is no callback */
if (info.state == APP_NET_OWN) {
    char qr[128];
    ESP_ERROR_CHECK(app_net_wifi_qr(info.ssid, info.password, qr, sizeof(qr)));
}
```

## Behaviour

| Situation | Result |
| --- | --- |
| No usable saved network | Own network at once |
| Saved network, address within 15 s | `JOINED` |
| Saved network, no address in 15 s | Own network |
| Joined network or address lost | `RETRYING`; own network after 30 s |
| `app_net_retry()` in the own network | `JOINING` again for 15 s |

`app_net_retry()` does nothing in other states or without a saved network. Join
attempts after a failure are 1 s apart. The own network is never left by itself.
In it the station is off, so nothing scans.

The own network is WPA2-PSK on channel 6 for up to 4 stations, at
`192.168.4.1`. Its name is `Mosaico-` and the last two bytes of the access point
MAC. Its password is 10 characters of `abcdefghjkmnpqrstuvwxyz23456789`, kept in
NVS (`bench` / `ap_pass`). A missing or invalid value is replaced; if it cannot
be saved it lasts until reboot. NVS is never erased.

## Lifetime, threading and errors

A singleton that lives until reboot; there is no stop. Call `app_net_start` once,
from one task, before sharing the other calls. It only creates the service task,
which initializes `esp_netif` and the default event loop (either may already
exist) and owns all Wi-Fi calls. It returns `ESP_ERR_NO_MEM`, or
`ESP_ERR_INVALID_STATE` if already started.

`app_net_get_info` is safe from any task and returns a consistent copy, all empty
and `APP_NET_STARTING` before the start. `password` is filled only in
`APP_NET_OWN`; callers should clear their copy after use.

`app_net_retry` is safe from any task and only posts a request: `ESP_OK` does not
say what follows. `ESP_ERR_INVALID_STATE` before the start, `ESP_ERR_TIMEOUT` if
the request queue is full. Retrying drops the clients of the own network at once,
so a reply to one of them may not arrive.

A Wi-Fi setup error, at start or while switching networks, leads to
`APP_NET_FAILED` with a warning naming the step. It never aborts and lasts until
reboot. Passwords are not logged by this component.

Saved credentials are applied with `WIFI_STORAGE_RAM` and are not copied to
another store. Modem sleep is disabled (`WIFI_PS_NONE`).

## Random numbers

The hardware generator is truly random only while an entropy source runs; here
that is the radio. `app_net` draws the password after `esp_wifi_start()`
succeeded, and keeps the radio out of modem sleep.

Other components may rely on `esp_fill_random()` for secrets once
`app_net_get_info()` has reported `JOINING`, `JOINED`, `RETRYING` or `OWN`, not
while it reports `STARTING` or `FAILED`. The radio stays on from then, except for
a moment while switching between station and own network, when no client is
connected. So draw at start-up after that first report, or while serving a
network client. Do not call `bootloader_random_enable()` once `app_net` has
started.

## QR texts

`app_net_wifi_qr` writes `WIFI:T:WPA;S:<ssid>;P:<password>;;`, escaping
`\ ; , : "`. `app_net_page_qr` writes `http://<ip>/#pin=<pin>`. Both are pure and
safe from any task. They return `ESP_ERR_INVALID_ARG` for NULL or zero size and
`ESP_ERR_INVALID_SIZE`, with a cleared buffer, when the text does not fit.

## Tests

The policy, password and QR texts are host tested (`tests/host`). The driver
code needs hardware. Checks to do there:

- With a saved network in reach, out of reach and absent, confirm the states.
- Switch the access point off and on within and beyond 30 s.
- From the own network, retry with the saved network in reach.
- Join the own network with the shown password and open the page address.
