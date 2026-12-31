# app_i2c

The bench I2C instrument: an address scan of 0x03–0x77 and read/write communication
with a found or typed address, for testing EEPROMs, sensors and RTCs on the target
board. It depends on `app_record`, `app_pins`, the ESP-IDF `i2c_master` driver and
the BSP's V1.2 subboard constants.

The bus runs on GPIO0 (SDA, H1/H2 pin 16) and GPIO1 (SCL, H1/H2 pin 14) with the
V1.2 dedicated I2C peripheral (`BSP_SUBBOARD_I2C_PORT_V1_2`). The internal pull-ups
are enabled; a target board without its own pull-ups may still need external ones —
the wiring help says so. 100 kHz is the default rate, 400 kHz the maximum; the rate
lives in the per-transfer device config, so changing it never touches the bus.

## Usage

```c
ESP_ERROR_CHECK(app_i2c_setup(record)); /* once at boot; record may be NULL */

ESP_ERROR_CHECK(app_i2c_start());       /* pins {0,1} + bus up */
app_i2c_scan_hit_t hits[16];
size_t n = 0;
ESP_ERROR_CHECK(app_i2c_scan(hits, 16, &n));   /* web tool task: synchronous */
ESP_ERROR_CHECK(app_i2c_write(0x50, (const uint8_t *)"\x00", 1));
ESP_ERROR_CHECK(app_i2c_read(0x50, buf, 2));   /* or read_reg / write_reg */
ESP_ERROR_CHECK(app_i2c_stop());
```

## Ownership and lifetime

A singleton that lives until reboot. `app_i2c_setup` runs once at boot: it borrows
`record` (NULL records nothing), creates the mutex and the scan worker task, and may
fail only on allocation. `app_i2c_start` and `app_i2c_stop` may be called repeatedly
and from any task; the bus is created and removed once, and a repeated stop is not an
error.

## Pins

The web server grants the pins before it calls the tool's start, so `app_i2c_start`
takes the `{0,1}` grant itself only when nobody holds it yet (the device scene path).
It then owns the grant and releases it on stop; when the server granted first, start
does not own it and stop leaves it alone. I2C owns pins 0/1, which no other tool maps,
so a start can only be refused (never pending) — the device scene never needs a
confirmation. A refused grant or a failed bus creation rolls everything back and
returns `ESP_ERR_INVALID_STATE` or the driver error.

## Scans and transfers

- `app_i2c_scan` probes 0x03..0x77 in ascending order and fills up to `cap` hits;
  a NAK or timeout on one address means no hit there and the scan goes on. It holds
  the bus for the whole scan — tens of milliseconds on a healthy bus, up to about
  0.6 s when the bus is dead (every probe waits its 5 ms timeout). It is the web
  tool path and runs on the requesting viewer's task, which may block.
- `app_i2c_scan_request` queues the same scan on the worker task and returns at once;
  the device scene reads the results (and the `scanning` flag) from
  `app_i2c_snapshot`. A second request while one waits or runs is
  `ESP_ERR_INVALID_STATE`.
- The snapshot keeps the first 16 hits; `nhits` is the total found.
- Transfers validate first: a valid address (0x03..0x77), 1..255 bytes, and a
  register width of 8 or 16 for the `_REG` ops. Invalid arguments return
  `ESP_ERR_INVALID_ARG` and record nothing. A down bus returns
  `ESP_ERR_INVALID_STATE`.
- Register ops send the register address little-endian, then the data, in one
  repeated start (`i2c_master_transmit_receive`). The address spans
  0x00..0xFFFF; an 8-bit width takes the low byte and refuses a register above
  0xFF instead of truncating it.
- Every transfer — scan included — appends one record chunk: the 8-byte op header
  (`app_tool_op_t`: op, addr, len, result, pad) plus the payload (the written bytes,
  the bytes read, the register byte(s) plus data, or the scan's count byte and
  one-byte addresses). A NAK or a timeout is recorded with its result code and
  returned as an error; nothing is thrown. There is no Rec toggle: recording is
  always on when `setup` got a record.

## Threading

One mutex guards the bus, the rate and the state; every call is safe from any task.
A transfer or a synchronous scan holds it for its duration, so a concurrent
`app_i2c_snapshot` (the panel's status port, on the UI loop) may wait tens of
milliseconds — one delayed tick, never a deadlock: the record's own lock is only
ever taken while this mutex is held, never the other way round. The scan worker
task is the only other holder; it gives up when the bus went down meanwhile.
