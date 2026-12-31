# app_spi

The bench SPI flash instrument: JEDEC ID reads, reads, explicit page programs,
sector and chip erases with busy polling, a verify and a raw escape hatch against a
NOR flash on the target board's SPI header. It depends on `app_record`, `app_pins`,
the ESP-IDF `spi_master` and `gpio` drivers, and cJSON for the web commands.

The bus runs on the bench SPI header the `app_pins` map grants as `{55, 53, 19, 48}`:
SCLK GPIO55, MOSI GPIO53, MISO GPIO19, and CS GPIO48. The flash is SPI mode 0, the
default clock is 10 MHz, and 40 MHz is allowed with a wiring warning (the bench
wiring is rated to 10 MHz); the warning rides in the snapshot and the web view.

**CS is a manual GPIO, not the driver's.** A read is a command transaction plus a
data phase, and only a manually held CS keeps the flash from seeing the address
transaction end early; the device config therefore sets `spics_io_num = -1` and this
service drives GPIO48 (deselected high at idle, low across every transaction, and
across both phases of a read).

**The bus is SPI2_HOST, a documented deviation from the task brief's SPI3_HOST.**
On this board the LCD's QSPI panel (`display.c`) claims SPI3_HOST unconditionally
and SPI1_HOST is the flash cache, so SPI2 — free at bench runtime — is the only
general-purpose host left. The pin map is unchanged.

## Usage

```c
ESP_ERROR_CHECK(app_spi_setup(record)); /* once at boot; record may be NULL */

ESP_ERROR_CHECK(app_spi_start());       /* pins {55,53,19,48} + bus up */
uint8_t id[3];
ESP_ERROR_CHECK(app_spi_jedec(id));                 /* EF 40 18 on a W25Qxx */
ESP_ERROR_CHECK(app_spi_read(0x0000, buf, 256));
ESP_ERROR_CHECK(app_spi_program(0x0000, data, len)); /* explicit; no implicit erase */
ESP_ERROR_CHECK(app_spi_erase_sector(0x1000));
ESP_ERROR_CHECK(app_spi_erase_chip(true));          /* false refuses */
ESP_ERROR_CHECK(app_spi_verify(0x0000, data, len, &first_bad));
ESP_ERROR_CHECK(app_spi_stop());
```

## Ownership and lifetime

A singleton that lives until reboot. `app_spi_setup` runs once at boot: it borrows
`record` (NULL records nothing) and creates the mutex; it may fail only on
allocation. `app_spi_start` and `app_spi_stop` may be called repeatedly and from
any task; the bus is created and removed once, and a repeated stop is not an error.

## Pins

The web server grants the pins before it calls the tool's start, so `app_spi_start`
takes the `{55,53,19,48}` grant itself only when nobody holds it yet (the device
scene path). It then owns the grant and releases it on stop; when the server granted
first, start does not own it and stop leaves it alone. SPI shares GPIO53 and GPIO48
with the ADC's optional pins: an ADC start against a running SPI is not a conflict
(the ADC runs degraded without them), but an SPI start while the ADC runs comes back
`APP_PINS_START_NEED_CONFIRM` — `app_spi_start` answers `ESP_ERR_INVALID_STATE` and
the web viewer shows the pending confirmation. A refused grant or a failed bus
creation rolls everything back.

## Operations

- `app_spi_jedec` sends one full-duplex 9F transaction and keeps the ID in the
  snapshot for the views.
- `app_spi_read` sends the 0x03 command and its address with CS held low, then the
  data phase in a second transaction on the same CS assertion.
- `app_spi_program` splits at 256-byte page boundaries (`app_spi_program_split`)
  and sends one 0x02 transaction per page. It never erases first: writing over set
  bits needs an `app_spi_erase_sector` before it.
- The erases are asynchronous on a real NOR: after the 0x20/0x60 command the
  service polls the status register (0x05, 16-bit transactions) until the
  write-in-progress bit clears, up to five minutes. A sector takes milliseconds
  and holds the mutex for its whole duration. A chip erase can take minutes: it
  holds the bus but drops the mutex between status polls, so a concurrent
  snapshot never waits for it; the snapshot reports `erasing` while it runs and
  `erase_result` once it finishes (`APP_SPI_ERASE_RESULT_NONE` until one has
  finished, and when a queued erase never started). Every other op refuses while
  `erasing` is set, and `stop` and `set_clock` answer `ESP_ERR_INVALID_STATE`.
  `app_spi_erase_chip(false)` refuses with `ESP_ERR_INVALID_ARG`; the UI layer
  passes the confirmation flag.
- `app_spi_verify` reads and compares; a mismatch returns
  `ESP_ERR_INVALID_RESPONSE` with the first differing offset, and the record
  carries the bytes read either way.
- `app_spi_raw` sends one frame verbatim (1..APP_SPI_MAX_LEN bytes, no read phase —
  a raw read goes through `app_spi_read`, whose signature has an output buffer).
- Validation first: a 24-bit address, 1..APP_SPI_MAX_LEN data bytes. Invalid
  arguments return `ESP_ERR_INVALID_ARG` and record nothing. A down bus returns
  `ESP_ERR_INVALID_STATE`.
- Every op appends one record chunk: the 8-byte op header (`app_tool_op_t`) plus a
  3-byte little-endian full address (the header's addr is only 16 bits) plus the
  moved data; the JEDEC op carries just the ID bytes. A driver error or a verify
  mismatch is recorded with its result code and returned as an error; nothing is
  thrown. Recording is always on when `setup` got a record.

## Threading

One mutex guards the bus, the clock and the state; every call is safe from any
task. An op holds it for its duration, so a concurrent `app_spi_snapshot` (the
panel's status port, on the UI loop) may wait for a sector erase — but a chip
erase drops it between status polls, so the snapshot never waits for the minutes
a chip erase can take. `set_clock` re-adds the device when the bus is up (the
clock lives in the device config); a failure there brings the bus down and the
next start rebuilds it.
