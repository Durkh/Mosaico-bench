# main: device composition root

Creates the services, connects them and returns. It has no behaviour of its own and
exports no headers. ESP-IDF calls `app_main()` once.

## Startup

| Step | If it fails |
| --- | --- |
| Iris boot probe | Logged |
| `nvs_flash_init()` | Defaults apply, nothing is saved; never erased |
| Record, 4 MiB of PSRAM or else 2 MiB | No serial port, page or screen controller |
| `app_uart` | An event in the record says so |
| Iris and Vibe Mode entry (`iris_ota_support_start()`) | Handled by that component; some errors restart the device |
| `app_auth` | No page |
| Network stack, `app_net`, `app_web` | No page |
| Display, GSP, screen mirror, `app_panel` | No screen, or no mirror |

Every failure returned to `main` is logged, and startup goes on with what does not depend
on it. Recording comes first and is not stopped by such a failure. The exception is
`iris_ota_support_start()`: it uses `ESP_ERROR_CHECK`, for example when `sysmeta` cannot be
opened, and then restarts the device, which empties the recording. It belongs to the shared
tools and is not changed here. Two steps are less obvious:

- `bootloader_random_enable()` comes before `app_auth`, so the PIN is random without
  Wi-Fi. The matching disable call must not be used: on the ESP32-S31 it switches the
  random generator off.
- `esp_netif_init()` is called here although `app_net` does it too. `app_net` does so on
  its own task, perhaps after the web server has opened its first socket.

The record, `app_auth` and the panel are created with everything they borrow, and live
until reboot. The record and `app_auth` each have a mutex.

## The screen's ports

`panel_ports.c` implements the ports of [`app_panel`](../components/app_panel/README.md).
They run on the UI loop and return promptly. `app_uart_apply()` can take a little over 3 s,
so the task `panel_apply` calls it; if several changes are requested meanwhile, the last
one wins.

QR codes are made with the generator inside `espressif/qrcode`, not with its public
`esp_qrcode_generate()`, which logs the encoded text: here a password or PIN. The header
is private to that component, so check it when changing the pinned version. The buffers
are cleared after each use.

Nothing here logs a PIN, password or serial data.
