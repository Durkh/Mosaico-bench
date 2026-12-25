# app_auth

Guards the web page: the PIN shown on the device screen unlocks a session, so
others on a shared network cannot type into the target board. It depends only on
ESP-IDF error types and builds unchanged on the host (`tests/host`).

## Usage

```c
app_auth_handle_t auth = NULL;
const app_auth_config_t config = { .random = esp_fill_random };
ESP_ERROR_CHECK(app_auth_create(&config, &auth));
/* show app_auth_pin(auth) on the device screen, nowhere else */

/* For each request, before anything else: */
if (!app_auth_host_ok(host, device_ip)) { /* reject */ }
/* For requests that change state or open a socket: */
if (!app_auth_origin_ok(origin, host)) { /* reject */ }

char token[APP_AUTH_TOKEN_LEN + 1];
if (app_auth_login(auth, pin, now_ms, token) == APP_AUTH_OK) { /* give token to the client */ }
/* Later requests: */
if (!app_auth_check(auth, token)) { /* reject */ }
app_auth_destroy(&auth);
```

## Ownership and threading

`create` allocates the handle and draws the PIN; `destroy` wipes the PIN and
tokens, frees the handle and clears the pointer, and must not race other calls.
Supply both `lock` and `unlock` to share the handle between tasks, or neither for
single-task use; the caller owns `lock_ctx`. `random` is called during `create`
and, under the lock, during `login`. It must be cryptographically secure. On the
ESP32-S31, `esp_fill_random` is once the hardware generator is enabled, with or
without Wi-Fi: call `bootloader_random_enable()` before `create`, and never
`bootloader_random_disable()`, which switches the generator off on this chip.

## Rules

- The PIN is 6 digits, fixed for the life of the handle.
- `create` returns `ESP_ERR_INVALID_ARG` for a missing `config`, `out` or `random`, or
  only one of `lock` and `unlock`; `ESP_ERR_NO_MEM` without memory; `ESP_FAIL` if
  `random` never yields a usable value. `*out` is set only on `ESP_OK`.
- 5 consecutive wrong PINs, counted across all clients, lock login for 30000 ms
  from the fifth. A missing PIN or one of another length counts as wrong. Attempts while locked do not count or extend it. The count
  restarts after a lockout and after a successful login.
- `now_ms` must come from a monotonic clock that starts at 0 or above.
- `token` receives an empty string unless the result is `APP_AUTH_OK`.
- At most 8 sessions; a further login evicts the oldest. Sessions do not expire
  and survive lockouts; they end with the handle.
- `host_ok` accepts only the device IP, optionally followed by `:80`, which
  blocks DNS rebinding. An empty device IP matches nothing.
- `origin_ok` accepts only `http://` followed by the request's `Host`. Check the
  host first: `origin_ok` alone does not show that the host is this device.
- Never log the PIN or tokens.
