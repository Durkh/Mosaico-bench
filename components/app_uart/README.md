# app_uart

The device's one serial port to the target board: it records what the target
sends and is the only path for transmitting to it. It depends on `app_record`,
the ESP-IDF UART and GPIO drivers, `esp_timer` and NVS.

UART1, TX GPIO10 (H1 pin 8), RX GPIO11 (H1 pin 6, pulled up), ground H1 pin 20,
3.3 V levels, no flow control.

## Usage

```c
ESP_ERROR_CHECK(app_uart_start(record)); /* record created with lock callbacks */

const app_uart_settings_t settings = { .baud = 9600, .data_bits = 8, .parity = 'N', .stop_bits = 1 };
ESP_ERROR_CHECK(app_uart_apply(&settings));

if (app_uart_send((const uint8_t *)"ls\r", 3) == ESP_ERR_TIMEOUT) {
    /* nothing was queued; retry later */
}
```

## Ownership and lifetime

A singleton that lives until reboot; there is no stop. It borrows `record`, which
must outlive it and be safe to use from several tasks. Call `app_uart_start` once,
from one task, before sharing the other calls. A failed start releases everything
and may be retried. NVS does not have to be working: settings that cannot be read
or are invalid mean `115200 8N1`. NVS is never erased.

## Calls, timeouts and errors

The calls are safe from any task. Before a successful start, `send`,
`send_break` and `apply` return `ESP_ERR_INVALID_STATE`, the settings are the
default and the counters zero.

- `send` takes 1 to `APP_UART_MAX_SEND` (512) bytes, else `ESP_ERR_INVALID_ARG`.
  It queues all of them or none. `ESP_ERR_TIMEOUT` means a break or settings
  change held the port for 20 ms, or the 4 KiB transmit buffer lacks room for
  twice the request plus 64 bytes (a margin that guarantees the write cannot
  block): retry later. `ESP_OK` means queued, not yet on the wire.
- `send_break` waits up to 1 s for all queued data to leave, holds TX low for 250 ms
  and restores it. `ESP_ERR_TIMEOUT` means no break was sent.
- `apply` returns `ESP_ERR_INVALID_ARG` for values outside `app_uart_settings.h`
  and changes nothing. It first waits up to 1 s for queued data to leave with the old
  settings. After that it applies the new ones all the same, and what is left goes out with
  them: at a rate that is far too low, waiting for the end would take minutes. That and a
  failed save are logged; the result is `ESP_OK`.
- `send_break` and `apply` wait up to 2 s for one another, then return
  `ESP_ERR_TIMEOUT`. With its own second of waiting and the save, `apply` can thus take
  a little over 3 s. Meanwhile `send` returns `ESP_ERR_TIMEOUT`. Reception goes on.

## Keeping up

The FIFO holds 128 bytes, 1.4 ms at 921600 baud. The interrupt comes at 64 bytes, not at
the driver's 120, so 0.7 ms are left to serve it instead of 87 us. The handler and the
buffers it uses are in internal RAM: `CONFIG_UART_ISR_IN_IRAM`, which requires that
`CONFIG_RINGBUF_PLACE_ISR_FUNCTIONS_INTO_FLASH` stays off. The threshold is set once after
the driver is installed. No later call here changes it, and neither does the driver when it
recovers from an overflow. Entries of the record are therefore often 64 bytes long.
This costs 3.4 KiB of internal RAM for code and 0.5 KiB for the longer event queue. The
driver's buffers, 32 KiB and 4 KiB, already came from internal RAM; now they must.

## What is recorded

Received bytes are `APP_RECORD_SRC_UART` / `APP_RECORD_KIND_IN` entries, stamped
when read from the driver. Sent bytes are not recorded. Neither direction is
written to the log. Events are `APP_RECORD_SRC_SYSTEM` /
`APP_RECORD_KIND_EVENT` text:

| Text | When |
| --- | --- |
| `data lost: receiver overrun` | Hardware FIFO overflow, or the driver buffer found full |
| `data may be lost: receiver overloaded` | The driver's event queue was full, at most once a second |
| `N line errors: check baud rate and wiring` | Parity or framing errors, at most once a second |
| `break received` | Line held low, at most once a second |
| `settings: 115200 8N1` | After `apply` |

Data buffered by the driver is appended before the event for a later problem.
Bytes still in the hardware FIFO at that moment can follow it, as can the chunk
(up to 128 bytes) that the driver holds back after finding its buffer full,
which may appear after `data lost`.

Loss is over-reported rather than missed. The driver drops events when its queue
is full, which happens before its receive buffer fills, so two things count as an
overrun without an overflow event:

- a buffer with no room for another chunk, checked at each wake-up and between
  the chunks of a drain (overflow events already queued then are not counted
  again);
- a full event queue, since a dropped report may have been an overflow.

Several overruns found while emptying the buffer once are all counted but recorded as
one `data lost` entry. One stall can be counted more than once, and a flood of line errors
(wrong baud rate) can raise `overruns` although no data was lost.

`overruns` and `line_errors` count occurrences or detections, since the hardware
does not say how many bytes were lost. `line_errors` counts the events received,
so it is low when the queue overflowed. `N` counts the line errors since the
previous report. What a limit of once a second holds back is appended when that
second has passed, even if no further error arrives. A break normally also counts
as a line error.

## Tests

Settings, error merging and the loss decisions are host tested (`tests/host`), as are
starting and changing settings, against a fake driver. The rest needs hardware. Checks to do there:

- After an overflow, stop the sender and confirm that the last bytes still appear.
- With a mismatched baud rate, confirm that line errors appear.
