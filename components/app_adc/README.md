# app_adc

The bench ADC voltmeter: the on-chip SAR as a live multi-channel voltmeter plus a
triggered time-series capture whose window is recorded into the ring and streamable
to a web viewer as type-3 chunks. It depends on `app_record`, `app_pins`, `app_web`
(the streaming pump), the ESP-IDF `esp_adc` driver, `esp_timer` and cJSON.

Logical channels 0..3 map to GPIO 46/47/48/53 (ADC1_CH4/CH5/CH6 and ADC2_CH3).
Channels 0 and 1 are the required pins `{46, 47}` and are enabled by default;
channels 2 and 3 are the optional `{48, 53}`. **GPIO53 is ADC2 and interferes with
the always-on Wi-Fi**, so it is optional, never enabled by default, and the wiring
help says so.

## Pins and the degraded start (R15)

SPI is the primary claimant of GPIO48/53. `app_pins` therefore treats the ADC's
optional pins held by a running SPI as *degraded*, not a conflict, and
`app_adc_start()` against a running SPI **succeeds** with the grant `{46, 47}`
only — never a confirm-refuse, and no arbiter change. The reverse (SPI start
while the ADC runs) still comes back `APP_PINS_START_NEED_CONFIRM` for SPI.

The web server grants the pins before it calls the tool's start, so
`app_adc_start()` takes the grant itself only when nobody holds it yet (the device
scene path). A refused grant or a failed driver creation rolls everything back.

## Driver split and rates

The SAR cannot serve two owners, so the tool splits drivers:

- **Live**: `adc_oneshot`. The continuous engine's minimum conversion rate (~611 Hz)
  is far above the ~10 S/s default the display wants, so live sampling reads oneshot
  at 1..200 S/s per channel (default 10).
- **Capture**: `adc_continuous` DMA, a combined conversion ceiling (default 10 kHz;
  the UI caps at `APP_ADC_CAPTURE_RATE_MAX_HZ` = 80 kS/s against the DMA's ~83.3 kS/s
  theoretical maximum). Arming a capture tears the oneshot unit down; the live task
  recreates it when the capture ends.

**The rates above are software-side; hardware verification of the actual sample
rate is deferred to Task 11**, and until then the UI cap is what is justifiable,
not what is measured.

Averaging is software on the live path only (1/4/16/64 conversions per sample);
capture stores raw samples. Attenuation is 0 dB — the S31 has a single
attenuation setting (`SOC_ADC_ATTEN_NUM` 1).

## Calibration reality (deviation from the brief)

The brief calls for calibration through the pinned IDF's `adc_cali` API. On the
ESP32-S31 there is no scheme to create: `adc_cali_check_scheme()` reports an empty
mask and the `create_scheme` symbols do not exist (calling them is a link error).
The service therefore probes the scheme at runtime and, finding none — always, on
this target — converts under the model the pinned IDF itself documents, with
`calibrated = false` in the snapshot, surfaced on both the device scene and the
page.

**The documented model (not measured silicon).** The pinned IDF documents the S31
SAR as a differential input spanning **-2 V..+2 V**, with the **0 V mid-scale code
2196** and the **full-scale weighted sum 4393**:

- The `adc_oneshot.h` / `adc_continuous.h` read notes state the input range and
  that "the N-side raw code is 4393 to 0".
- The IDF's own S31 ADC test app (`test_apps/adc/main/test_common_adc.h`) uses
  `ADC_TEST_LOW_VAL 2196` (the 0 V mid-scale code) and `ADC_TEST_HIGH_VAL 4393`
  (the full-scale weighted sum).
- `hal/adc_types.h` documents the DMA's 17-bit format with the 4393 maximum
  weighted sum.
- The same test app inverts even SAR channels: with `SOC_ADC_DIFF_SUPPORTED`, even
  channels are N-side and their raw data is polarity-inverted (high level -> 0,
  low level -> 2196). For this tool's pins
  (`soc/esp32s31/include/soc/adc_channel.h`) logical ch0 (GPIO46 -> ADC1_CH4) and
  ch2 (GPIO48 -> ADC1_CH6) are even/N-side; ch1 (ADC1_CH5) and ch3 (ADC2_CH3) are
  odd/P-side.

The driver (`app_adc_raw_to_mv`, mirrored by the page's `adcRawToMv`) therefore
converts against the full-scale weighted sum, truncated toward zero and clamped to
+-2000, so the millivolts are signed end to end:

```
P-side (odd SAR channel):  mv =  (2*raw - 4393) * 2000 / 4393
N-side (even SAR channel): mv = -(2*raw - 4393) * 2000 / 4393
```

0 V reads 0 on both polarities (2*2196 = 4392 ~= 4393, so the integer formula
truncates to 0 there). Displayed millivolts are indicative under this documented
model. **The recorded capture data stays raw counts** (exact); note that an
even-channel plane carries the N-side inverted raw data as the SAR reports it —
the plot negates those planes through the capture's plane -> logical-channel map.
Characterizing the real transfer function on hardware — the atten-0 full scale,
the weighted-sum linearity and the N-side polarity — is **Task 11**, which
replaces this model if the silicon disagrees.

## Capture

The window is reserved in PSRAM at arm time (`APP_ADC_CAPTURE_MAX_BYTES` = 256 KiB)
or the arm fails `ESP_ERR_NO_MEM` — it is never started under ring pressure and
never dropped mid-capture. The trigger is per-channel edge + level + pre/post in
raw sample units; on overflow the window goes `partial` with the lost frames
counted as `dropped`, and the state still reaches `DONE` — never silent.

On completion the window reaches the record as `APP_RECORD_SRC_ADC` entries:
each `KIND_IN` entry is self-contained (the 8-byte capture header then row-aligned
channel-major u16 LE planes — the layout `app_record_render_csv` expects, so the
CSV download needs no new code), followed by one `KIND_EVENT`
`capture done N samples` (with ` (partial)` when frames were lost).

**Buffer lifetime:** the window buffer survives a completed capture and a stop
(with no capture in flight, stop releases it); the next arm replaces it. A stop
during a capture lets the capture task finish and record it, and the buffer then
waits for the next arm.

## Web streaming

`capture_read` starts the finished window streaming to the requesting viewer:
the pump hook sends type-3 binary chunks — `seq 0` is the 8-byte capture header,
then the channel-major planes in slices of at most 512 bytes — and a `tool_event`
`capture done ...` once the stream is exhausted. One stream runs at a time; a
`capture_read` from another viewer takes the stream over. The record entries keep
flowing to every viewer as well (archive and CSV path); the type-3 stream exists
so the plot does not depend on the ring.

## Usage

```c
ESP_ERROR_CHECK(app_adc_setup(record)); /* once at boot; record may be NULL */

ESP_ERROR_CHECK(app_adc_start());        /* pins {46,47}(+free {48,53}) + SAR up */
app_adc_state_t st;
app_adc_snapshot(&st);                   /* live mV, min/max/mean, capture state */
app_adc_set_rate(50);
app_adc_set_averaging(16);

const app_adc_trigger_t trig = { .channel = 0, .level = 2000, .edge = 0,
                                 .pre = 100, .post = 1000 };
ESP_ERROR_CHECK(app_adc_capture_arm(&trig));   /* ESP_ERR_NO_MEM without PSRAM */
/* ... the capture task records the window when it completes ... */
ESP_ERROR_CHECK(app_adc_capture_stop());        /* early finish; partial is honest */
uint8_t buf[512];
size_t n;
ESP_ERROR_CHECK(app_adc_capture_read(buf, sizeof(buf), &n)); /* header, then planes */
ESP_ERROR_CHECK(app_adc_stop());
```

## Wiring help (shown on the device scene and the page)

- Keep the source impedance low; the SAR wants a stiff drive.
- Never exceed 3.3 V on any ADC pin — the inputs are not 5 V tolerant.
- A floating pin reads noise; connect it to a known level when unused.
- GPIO53 is ADC2 and interferes with Wi-Fi; prefer 46/47/48.
