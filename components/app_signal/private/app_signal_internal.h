#pragma once

/* Internal seam between the service and its host test. The measurement cycle runs
 * from the frequency task on the device; tests/host/test_signal_config.c calls it
 * directly with the fake LEDC/RMT/GPTIMER drivers in place. Not a public API. */
void app_signal_freq_measure(void);
