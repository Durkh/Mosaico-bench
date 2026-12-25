# app_net

Keeps the device reachable over Wi-Fi: it joins the network saved by Vibe Mode
when it can and otherwise starts its own. It owns the Wi-Fi driver and its two
network interfaces. It depends on `app_config` (saved network), ESP-IDF's Wi-Fi,
event and netif components, `bootloader_support` (random source), `esp_timer`,
Mbed TLS zeroization and NVS.

## Usage

```c
(void)nvs_flash_init();                 /* before app_net_start; may fail, see below */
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
| `app_net_use_own()` while joining or joined | Own network until `app_net_retry()` or a restart |
| Station cannot be started for a join | Own network |
| Own network cannot be started | `FAILED`; tried again every 30 s |
| `app_net_retry()` in `FAILED` | `JOINING`, or the own network if none is saved |

`app_net_retry()` does nothing while joining or joined, or in the own network
without a saved one. Join attempts after a failure are 1 s apart. The own network is
never left by itself. In it the station is off, so nothing scans.

`app_net_use_own()` is for a saved network that can be joined but not used, such as a guest
network that keeps its clients apart. It does nothing in the own network or in `FAILED`.
`own_chosen` then tells that the own network is up by choice, until `app_net_retry()`. The
choice is not saved. If the own network fails to start, the later attempts are for the own
network too.

An address lost while the station stays associated (a failed DHCP renewal) is
noticed only when ESP-IDF's lost-IP timer expires, after
`CONFIG_ESP_NETIF_IP_LOST_TIMER_INTERVAL` seconds (5 in this application);
until then the state stays `JOINED`.

Modem sleep is turned off on the saved network, so that typed characters are not
held until the next beacon. If that fails, a warning is logged and joining goes on.

Saved networks may be open, WPA, WPA2 or WPA3 personal. With a password, open
and WEP access points are refused.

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

`app_net_retry` and `app_net_use_own` are safe from any task and only post a request:
`ESP_OK` does not say what follows. `ESP_ERR_INVALID_STATE` before the start or when
initialization has failed, `ESP_ERR_TIMEOUT` if the request queue is full. Both drop the
clients of the network in use at once, so a reply to one of them may not arrive.

Errors are logged with the step that failed and never abort. A failure to
initialize (network stack, interfaces, Wi-Fi driver or own credentials) is final:
`APP_NET_FAILED` until reboot. Later driver errors are recovered from as listed
above. Passwords are not logged by this component.

Saved credentials are applied with `WIFI_STORAGE_RAM` and are not copied to
another store. The Wi-Fi driver's own use of NVS is off, so networking also works if
`nvs_flash_init` failed: the own network then gets a new password at every start.

## Random numbers

The own network's password is drawn right after `bootloader_random_enable()`,
because the radio may be powered down while the station is idle. On the ESP32-S31
that call only enables the hardware generator, which startup code has already
done. `app_net` never calls `bootloader_random_disable()`: on this chip it
switches the generator off.

## QR texts

`app_net_wifi_qr` writes `WIFI:T:WPA;S:<ssid>;P:<password>;;`, escaping
`\ ; , : "`. `app_net_page_qr` writes `http://<ip>/#pin=<pin>`. Both are pure and
safe from any task. They return `ESP_ERR_INVALID_ARG` for NULL or zero size and
`ESP_ERR_INVALID_SIZE`, with a cleared buffer, when the text does not fit.

## Tests

The policy, password and QR texts are host tested (`tests/host`), and the network task
runs there against a fake Wi-Fi driver. The real driver needs hardware. Checks to do there:

- With a saved network in reach, out of reach and absent, confirm the states.
- Switch the access point off and on within and beyond 30 s.
- From the saved network, change to the own one, then retry.
- From the own network, retry with the saved network in reach.
- Join the own network with the shown password and open the page address.
- Join a WPA-only access point.
