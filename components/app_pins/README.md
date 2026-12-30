# app_pins

The pin arbiter: the single owner of the instrument suite's global run state
and the exclusive GPIO grants. Portable core — no IDF headers beyond the
public error type, no allocation — so it builds unchanged on the host
(`tests/host`).

`app_pins_device.c` holds no stateful code yet: the tool components call the
`app_pins_*` API directly, and the remaining device wiring (mapping granted
GPIOs onto driver configurations) lands with Task 11's main composition. The
file exists so that glue has a home; keep it stateless.

## Pin map

| Tool  | Pins                       | Notes                                              |
|-------|----------------------------|----------------------------------------------------|
| uart  | 10, 11                     | runs from static initialization; `stop` refuses     |
| i2c   | 0, 1                       |                                                    |
| spi   | 55, 53, 19, 48             | takes 48/53 from a running ADC after confirmation  |
| adc   | 46, 47 + 48, 53 (optional) | starts degraded while SPI holds the pool           |
| pwm   | 38                         |                                                    |

## Usage

```c
app_pins_create(on_grant_changed, ctx); /* installs the callback only */

app_pins_conflict_t conflicts[APP_PIN_TOOL_COUNT];
size_t n;
switch (app_pins_start(APP_PIN_TOOL_SPI, conflicts, APP_PIN_TOOL_COUNT, &n)) {
case APP_PINS_START_OK:          break;
case APP_PINS_START_NEED_CONFIRM: ask_the_client(conflicts, n); break;
case APP_PINS_START_REFUSED:     break;
}
/* client accepted: */ app_pins_confirm(APP_PIN_TOOL_SPI);
/* client refused:    */ app_pins_cancel(APP_PIN_TOOL_SPI);
```

## Rules

- The state is valid from static initialization (UART runs on {10,11}, all
  other tools idle); `app_pins_create()` installs the `changed` callback and
  resets nothing. `changed` may be NULL.
- `start` on a running tool, or a second `start` for a tool whose confirmation
  is pending, is `REFUSED`. A conflict with other running tools parks one
  pending confirmation for the requesting tool and returns `NEED_CONFIRM`
  with the conflict list (truncated to `cap`, count in `*nconflicts`).
- `confirm` executes the pending start: the conflicting pins are taken from
  their holders, the requester is granted, and the holders are refreshed — an
  ADC that loses an optional pin turns `degraded`. `confirm`/`cancel` without
  a pending confirmation return `ESP_ERR_INVALID_STATE`; if the tool somehow
  started in the meantime, `confirm` drops the stale request and also returns
  `ESP_ERR_INVALID_STATE`. `cancel` changes nothing but the pending flag.
- ADC's optional pins held by SPI are not a conflict for ADC: it starts
  `degraded` on {46,47}. `stop(SPI)` returns the pool and a running degraded
  ADC re-acquires 48/53 automatically in the same call.
- `changed` fires exactly once per state-changing operation, coalescing every
  grant/degrade change the operation makes: a plain `start` or `stop` fires
  once, and `confirm`/`stop(SPI)` that also alter another tool's grant still
  fire once. Refusals, pending requests and cancels fire nothing.
- `stop` on a tool that is not running, or on the UART, returns
  `ESP_ERR_INVALID_STATE` and changes nothing.
- `app_pins_snapshot` fills up to `cap` grants in tool-enum order
  (`out[tool]` is that tool's grant) and returns the number written; pins are
  ascending and empty for idle tools.
- An invalid tool is `REFUSED` from `start`, `ESP_ERR_INVALID_ARG` from
  `confirm`/`cancel`/`stop`, `false` from `app_pins_is_running` and NULL from
  `app_pins_tool_name`.

## Thread safety

The arbiter owns the global run state and is reached from several viewer tasks
at once — each web session runs its tool commands on its own task, so two
sessions can start different tools concurrently. Every mutation
(`start`/`confirm`/`cancel`/`stop`) and every `app_pins_snapshot` is therefore
serialized by a FreeRTOS critical section on the device, which closes the
read-modify-write window where two starts could each pass the conflict scan
and both be granted the same pin.

The `changed` callback always fires *outside* that section, so it may do
arbitrary work (waking viewers) without ever running while the lock is held;
a callback must not re-enter the arbiter in a way that would re-acquire the
(non-recursive) lock. `app_pins_create` installs the callback once at
initialization, before any concurrency.

The host tests are single-threaded and the host shim has no FreeRTOS, so an
`ESP_PLATFORM` seam in `app_pins.c` reduces the critical section to a no-op
there and the grant logic is exercised unchanged.
