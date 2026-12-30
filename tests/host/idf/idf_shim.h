// SPDX-License-Identifier: Apache-2.0
/* The part of ESP-IDF and FreeRTOS that the hardware side of the components uses, for
 * running those files on a PC. CMakeLists.txt generates the headers that they include;
 * each only includes this file. The shared fakes are in idf_shim.c; the drivers and the
 * servers are faked by the test that needs them.
 *
 * There is one thread. A test runs the task it is interested in with idf_run_task(),
 * which returns once that task would wait for ever. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "esp_err.h"

/* --- What tests control --- */

extern int64_t idf_time_us;                 /* Advanced by waiting. */
/* Called by a task that has nothing to do before its wait times out; may queue
 * something. Return false to end the task. */
extern bool (*idf_on_idle)(void);
/* When set, heap_caps_malloc() returns NULL so a test can drive an allocation-failure
 * path (for example the ADC capture window's PSRAM reservation). */
extern bool idf_heap_caps_fail;
/* Runs the task created with this name. */
void idf_run_task(const char *name);

/* --- Errors and logging --- */

#define ESP_ERR_NVS_NOT_FOUND   0x1102
const char *esp_err_to_name(esp_err_t err);

/* Checks the format and its arguments, and prints nothing. */
#define ESP_LOG_SHIM(tag, ...)  ((void)(tag), (void)snprintf(NULL, 0, __VA_ARGS__))
#define ESP_LOGE ESP_LOG_SHIM
#define ESP_LOGW ESP_LOG_SHIM
#define ESP_LOGI ESP_LOG_SHIM

/* --- System --- */

int64_t esp_timer_get_time(void);
#define MALLOC_CAP_SPIRAM       (1 << 10)
#define MALLOC_CAP_8BIT         (1 << 2)
void *heap_caps_malloc(size_t size, uint32_t caps);
void heap_caps_free(void *data);
void mbedtls_platform_zeroize(void *data, size_t len);

/* --- FreeRTOS --- */

typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef struct idf_queue *QueueHandle_t;
typedef struct idf_queue *SemaphoreHandle_t;
typedef struct idf_task *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef int portMUX_TYPE;

#define pdTRUE                  1
#define pdFALSE                 0
#define pdPASS                  pdTRUE
#define portTICK_PERIOD_MS      10
#define portMAX_DELAY           UINT32_MAX
#define pdMS_TO_TICKS(ms)       ((TickType_t)(ms) / portTICK_PERIOD_MS)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(mux) ((void)(mux))
#define portEXIT_CRITICAL(mux)  ((void)(mux))

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size);
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait);
/* Replaces the oldest item when the queue is full; always succeeds. */
BaseType_t xQueueOverwrite(QueueHandle_t queue, const void *item);
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait);
UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue);
void vQueueDelete(QueueHandle_t queue);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore);
/* The ISR form: there is one thread, so it just gives and never wakes anyone. */
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t semaphore, BaseType_t *higher_priority_woken);
void vSemaphoreDelete(SemaphoreHandle_t semaphore);
BaseType_t xTaskCreate(TaskFunction_t function, const char *name, uint32_t stack, void *arg,
                       UBaseType_t priority, TaskHandle_t *out);
void vTaskDelete(TaskHandle_t task);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount(void);

/* --- NVS: nothing is stored and everything is accepted --- */

typedef int nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };
esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *out);
esp_err_t nvs_get_blob(nvs_handle_t nvs, const char *key, void *out, size_t *size);
esp_err_t nvs_set_blob(nvs_handle_t nvs, const char *key, const void *data, size_t size);
esp_err_t nvs_get_str(nvs_handle_t nvs, const char *key, char *out, size_t *size);
esp_err_t nvs_set_str(nvs_handle_t nvs, const char *key, const char *text);
esp_err_t nvs_commit(nvs_handle_t nvs);
void nvs_close(nvs_handle_t nvs);

/* --- UART and GPIO drivers: faked in test_uart.c --- */

typedef int uart_port_t;
enum { UART_NUM_1 = 1 };
enum { UART_PIN_NO_CHANGE = -1 };
enum { UART_HW_FLOWCTRL_DISABLE };
enum { UART_SCLK_DEFAULT };
typedef enum { UART_DATA_7_BITS = 2, UART_DATA_8_BITS } uart_word_length_t;
typedef enum { UART_PARITY_DISABLE, UART_PARITY_EVEN = 2, UART_PARITY_ODD } uart_parity_t;
typedef enum { UART_STOP_BITS_1 = 1, UART_STOP_BITS_2 = 3 } uart_stop_bits_t;
typedef struct {
    int baud_rate;
    uart_word_length_t data_bits;
    uart_parity_t parity;
    uart_stop_bits_t stop_bits;
    int flow_ctrl;
    int source_clk;
} uart_config_t;
typedef enum {
    UART_DATA, UART_BREAK, UART_BUFFER_FULL, UART_FIFO_OVF, UART_FRAME_ERR, UART_PARITY_ERR,
} uart_event_type_t;
typedef struct {
    uart_event_type_t type;
    size_t size;
} uart_event_t;
#define UART_INTR_FRAM_ERR      (1 << 3)
#define UART_SIGNAL_INV_DISABLE 0
#define UART_SIGNAL_TXD_INV     (1 << 22)
#define ESP_INTR_FLAG_IRAM      (1 << 10)
#define SOC_UART_FIFO_LEN       128
esp_err_t uart_driver_install(uart_port_t port, int rx_size, int tx_size, int queue_length,
                              QueueHandle_t *queue, int intr_flags);
esp_err_t uart_driver_delete(uart_port_t port);
esp_err_t uart_param_config(uart_port_t port, const uart_config_t *config);
esp_err_t uart_set_pin(uart_port_t port, int tx, int rx, int rts, int cts);
esp_err_t uart_enable_intr_mask(uart_port_t port, uint32_t mask);
esp_err_t uart_set_rx_full_threshold(uart_port_t port, int threshold);
esp_err_t uart_set_baudrate(uart_port_t port, uint32_t baud);
esp_err_t uart_set_word_length(uart_port_t port, uart_word_length_t bits);
esp_err_t uart_set_parity(uart_port_t port, uart_parity_t parity);
esp_err_t uart_set_stop_bits(uart_port_t port, uart_stop_bits_t bits);
esp_err_t uart_set_line_inverse(uart_port_t port, uint32_t mask);
esp_err_t uart_get_buffered_data_len(uart_port_t port, size_t *size);
esp_err_t uart_get_tx_buffer_free_size(uart_port_t port, size_t *size);
esp_err_t uart_wait_tx_done(uart_port_t port, TickType_t wait);
int uart_read_bytes(uart_port_t port, void *out, uint32_t len, TickType_t wait);
int uart_write_bytes(uart_port_t port, const void *data, size_t len);
enum { GPIO_PULLUP_ONLY };
esp_err_t gpio_set_pull_mode(int gpio, int mode);

/* --- I2C master driver: faked in test_i2c.c --- */

typedef int gpio_num_t;
typedef int i2c_port_num_t;
typedef enum { I2C_CLK_SRC_DEFAULT = 0 } i2c_clock_source_t;
typedef enum { I2C_ADDR_BIT_LEN_7 = 0, I2C_ADDR_BIT_LEN_10 = 1 } i2c_addr_bit_len_t;

typedef struct {
    i2c_port_num_t i2c_port;
    gpio_num_t sda_io_num;
    gpio_num_t scl_io_num;
    i2c_clock_source_t clk_source;
    uint8_t glitch_ignore_cnt;
    struct {
        uint32_t enable_internal_pullup: 1;
    } flags;
} i2c_master_bus_config_t;

typedef struct {
    i2c_addr_bit_len_t dev_addr_length;
    uint16_t device_address;
    uint32_t scl_speed_hz;
    uint32_t scl_wait_us;
} i2c_device_config_t;

typedef struct idf_i2c_bus *i2c_master_bus_handle_t;
typedef struct idf_i2c_dev *i2c_master_dev_handle_t;

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *bus_config,
                             i2c_master_bus_handle_t *out);
esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus);
esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t address, int timeout_ms);
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus,
                                    const i2c_device_config_t *config,
                                    i2c_master_dev_handle_t *out);
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev);
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buffer,
                              size_t size, int timeout_ms);
esp_err_t i2c_master_receive(i2c_master_dev_handle_t dev, uint8_t *buffer,
                             size_t size, int timeout_ms);
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *write_buffer,
                                      size_t write_size, uint8_t *read_buffer,
                                      size_t read_size, int timeout_ms);

/* --- GPIO output: faked in test_spi_flash.c --- */

typedef enum { GPIO_MODE_INPUT = 0, GPIO_MODE_OUTPUT, GPIO_MODE_INPUT_OUTPUT } gpio_mode_t;
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    int pull_up_en;
    int pull_down_en;
    int intr_type;
} gpio_config_t;
esp_err_t gpio_config(const gpio_config_t *config);
esp_err_t gpio_set_level(gpio_num_t gpio_num, uint32_t level);

/* --- SPI master driver: faked in test_spi_flash.c --- */

typedef enum { SPI1_HOST = 0, SPI2_HOST = 1, SPI3_HOST = 2 } spi_host_device_t;
typedef enum {
    SPI_DMA_DISABLED = 0, SPI_DMA_CH1 = 1, SPI_DMA_CH2 = 2, SPI_DMA_CH_AUTO = 3
} spi_dma_chan_t;

typedef struct {
    int mosi_io_num;
    int miso_io_num;
    int sclk_io_num;
    int quadwp_io_num;
    int quadhd_io_num;
    int data4_io_num;
    int data5_io_num;
    int data6_io_num;
    int data7_io_num;
    uint32_t max_transfer_sz;
    uint32_t flags;
    int intr_flags;
} spi_bus_config_t;

typedef struct {
    int clock_speed_hz;
    uint8_t mode;
    uint8_t duty_cycle_pos;
    int cs_ena_pretrans;
    int cs_ena_posttrans;
    int input_delay_ns;
    int spics_io_num;
    int flags;
    int queue_size;
} spi_device_interface_config_t;

/* length and rxlength are in bits, as in the driver. tx NULL sends no bytes (the
 * read phase); rx NULL receives nothing. */
typedef struct {
    uint32_t flags;
    uint16_t cmd;
    uint64_t addr;
    size_t length;
    size_t rxlength;
    const void *tx_buffer;
    void *rx_buffer;
    void *user;
} spi_transaction_t;

typedef struct idf_spi_dev *spi_device_handle_t;

esp_err_t spi_bus_initialize(spi_host_device_t host, const spi_bus_config_t *bus_config,
                             spi_dma_chan_t dma_chan);
esp_err_t spi_bus_free(spi_host_device_t host);
esp_err_t spi_bus_add_device(spi_host_device_t host,
                             const spi_device_interface_config_t *device_config,
                             spi_device_handle_t *out);
esp_err_t spi_bus_remove_device(spi_device_handle_t dev);
esp_err_t spi_device_transmit(spi_device_handle_t handle, spi_transaction_t *trans);

/* --- ADC (esp_adc oneshot + continuous DMA + cali): faked in test_adc.c ---
 * Shapes follow the pinned ESP-IDF for the ESP32-S31: one attenuation, a 22-bit DMA
 * word whose low 17 bits are the weighted-sum sample, and no calibration scheme. */

typedef enum { ADC_UNIT_1 = 0, ADC_UNIT_2 = 1 } adc_unit_t;
typedef int adc_channel_t;
typedef enum { ADC_ATTEN_DB_0 = 0 } adc_atten_t;
typedef enum { ADC_BITWIDTH_DEFAULT = 0 } adc_bitwidth_t;
typedef enum {
    ADC_CONV_SINGLE_UNIT_1 = 1, ADC_CONV_SINGLE_UNIT_2 = 2,
    ADC_CONV_BOTH_UNIT = 3, ADC_CONV_ALTER_UNIT = 7
} adc_digi_convert_mode_t;
#define ADC_DIGI_CLK_SRC_DEFAULT 0
#define ADC_ULP_MODE_DISABLE 0
#define SOC_ADC_DIGI_DATA_BYTES_PER_CONV 4

typedef struct {
    adc_unit_t unit_id;
    int clk_src;
    int ulp_mode;
} adc_oneshot_unit_init_cfg_t;

typedef struct {
    adc_atten_t atten;
    adc_bitwidth_t bitwidth;
} adc_oneshot_chan_cfg_t;

typedef struct {
    uint8_t atten;
    uint8_t channel;
    uint8_t unit;
} adc_digi_pattern_config_t;

typedef struct {
    uint32_t max_store_buf_size;
    uint32_t conv_frame_size;
    struct {
        uint32_t flush_pool: 1;
    } flags;
} adc_continuous_handle_cfg_t;

typedef struct {
    uint32_t pattern_num;
    adc_digi_pattern_config_t *adc_pattern;
    uint32_t sample_freq_hz;
    adc_digi_convert_mode_t conv_mode;
} adc_continuous_config_t;

typedef uint32_t adc_cali_scheme_ver_t;

typedef struct idf_adc_oneshot *adc_oneshot_unit_handle_t;
typedef struct idf_adc_continuous *adc_continuous_handle_t;
typedef struct idf_adc_cali *adc_cali_handle_t;

esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *cfg,
                               adc_oneshot_unit_handle_t *out);
esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t handle, adc_channel_t channel,
                                     const adc_oneshot_chan_cfg_t *cfg);
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t handle, adc_channel_t channel, int *out_raw);
esp_err_t adc_oneshot_del_unit(adc_oneshot_unit_handle_t handle);
esp_err_t adc_oneshot_io_to_channel(int gpio, adc_unit_t *unit, adc_channel_t *channel);
esp_err_t adc_continuous_new_handle(const adc_continuous_handle_cfg_t *cfg,
                                    adc_continuous_handle_t *out);
esp_err_t adc_continuous_config(adc_continuous_handle_t handle,
                                const adc_continuous_config_t *cfg);
esp_err_t adc_continuous_start(adc_continuous_handle_t handle);
esp_err_t adc_continuous_read(adc_continuous_handle_t handle, uint8_t *buf, uint32_t length_max,
                              uint32_t *out_length, uint32_t timeout_ms);
esp_err_t adc_continuous_stop(adc_continuous_handle_t handle);
esp_err_t adc_continuous_deinit(adc_continuous_handle_t handle);
esp_err_t adc_cali_check_scheme(adc_cali_scheme_ver_t *mask);
esp_err_t adc_cali_raw_to_voltage(adc_cali_handle_t handle, int raw, int *out_mv);

/* --- LEDC (legacy driver): faked in test_signal.c ---
 * Shapes follow the pinned ESP-IDF: no high-speed mode on the ESP32-S31, a 20-bit
 * timer width, and LEDC_USE_PLL_DIV_CLK selecting the 80 MHz REF_F80M. */

typedef enum { LEDC_LOW_SPEED_MODE = 0, LEDC_SPEED_MODE_MAX } ledc_mode_t;
typedef enum {
    LEDC_TIMER_0 = 0, LEDC_TIMER_1, LEDC_TIMER_2, LEDC_TIMER_3, LEDC_TIMER_MAX
} ledc_timer_t;
typedef enum {
    LEDC_CHANNEL_0 = 0, LEDC_CHANNEL_1, LEDC_CHANNEL_2, LEDC_CHANNEL_3
} ledc_channel_t;
typedef enum {
    LEDC_TIMER_1_BIT = 1, LEDC_TIMER_2_BIT, LEDC_TIMER_3_BIT, LEDC_TIMER_4_BIT,
    LEDC_TIMER_5_BIT, LEDC_TIMER_6_BIT, LEDC_TIMER_7_BIT, LEDC_TIMER_8_BIT,
    LEDC_TIMER_9_BIT, LEDC_TIMER_10_BIT, LEDC_TIMER_11_BIT, LEDC_TIMER_12_BIT,
    LEDC_TIMER_13_BIT, LEDC_TIMER_14_BIT, LEDC_TIMER_15_BIT, LEDC_TIMER_16_BIT,
    LEDC_TIMER_17_BIT, LEDC_TIMER_18_BIT, LEDC_TIMER_19_BIT, LEDC_TIMER_20_BIT,
} ledc_timer_bit_t;
typedef enum { LEDC_SLEEP_MODE_NO_ALIVE_NO_PD = 0 } ledc_sleep_mode_t;
/* The 80 MHz REF_F80M source; the value is opaque on the host. */
typedef enum { LEDC_USE_PLL_DIV_CLK } ledc_clk_cfg_t;

typedef struct {
    int gpio_num;
    ledc_mode_t speed_mode;
    ledc_channel_t channel;
    ledc_timer_t timer_sel;
    uint32_t duty;
    int hpoint;
    ledc_sleep_mode_t sleep_mode;
    struct {
        unsigned int output_invert: 1;
    } flags;
    bool deconfigure;
} ledc_channel_config_t;

typedef struct {
    ledc_mode_t speed_mode;
    ledc_timer_bit_t duty_resolution;
    ledc_timer_t timer_num;
    uint32_t freq_hz;
    ledc_clk_cfg_t clk_cfg;
    bool deconfigure;
} ledc_timer_config_t;

esp_err_t ledc_timer_config(const ledc_timer_config_t *timer_conf);
esp_err_t ledc_channel_config(const ledc_channel_config_t *ledc_conf);
esp_err_t ledc_set_freq(ledc_mode_t speed_mode, ledc_timer_t timer_num, uint32_t freq_hz);
esp_err_t ledc_set_duty(ledc_mode_t speed_mode, ledc_channel_t channel, uint32_t duty);
esp_err_t ledc_update_duty(ledc_mode_t speed_mode, ledc_channel_t channel);
esp_err_t ledc_stop(ledc_mode_t speed_mode, ledc_channel_t channel, uint32_t idle_level);

/* --- RMT (TX + RX + copy encoder, the new driver API): faked in test_signal.c --- */

typedef struct idf_rmt_channel *rmt_channel_handle_t;
typedef struct idf_rmt_encoder *rmt_encoder_handle_t;
typedef enum { RMT_CLK_SRC_DEFAULT = 0 } rmt_clock_source_t;

/* The hardware symbol layout: two 15-bit duration / 1-bit level parts per word. */
typedef union {
    struct {
        uint16_t duration0: 15;
        uint16_t level0: 1;
        uint16_t duration1: 15;
        uint16_t level1: 1;
    };
    uint32_t val;
} rmt_symbol_word_t;

typedef struct {
    gpio_num_t gpio_num;
    rmt_clock_source_t clk_src;
    uint32_t resolution_hz;
    size_t mem_block_symbols;
    size_t trans_queue_depth;
    int intr_priority;
    struct {
        uint32_t invert_out: 1;
        uint32_t with_dma: 1;
        uint32_t allow_pd: 1;
        uint32_t init_level: 1;
    } flags;
} rmt_tx_channel_config_t;

typedef struct {
    gpio_num_t gpio_num;
    rmt_clock_source_t clk_src;
    uint32_t resolution_hz;
    size_t mem_block_symbols;
    int intr_priority;
    struct {
        uint32_t invert_in: 1;
        uint32_t with_dma: 1;
        uint32_t allow_pd: 1;
    } flags;
} rmt_rx_channel_config_t;

typedef struct {
    int loop_count;
    struct {
        uint32_t eot_level: 1;
        uint32_t queue_nonblocking: 1;
    } flags;
} rmt_transmit_config_t;

typedef struct {
    uint32_t signal_range_min_ns;
    uint32_t signal_range_max_ns;
    struct {
        uint32_t en_partial_rx: 1;
    } flags;
} rmt_receive_config_t;

typedef struct {} rmt_copy_encoder_config_t;

typedef struct {
    rmt_symbol_word_t *received_symbols;
    size_t num_symbols;
} rmt_rx_done_event_data_t;

typedef bool (*rmt_rx_done_callback_t)(rmt_channel_handle_t rx_chan,
                                       const rmt_rx_done_event_data_t *edata, void *user_ctx);
typedef struct {
    rmt_rx_done_callback_t on_recv_done;
} rmt_rx_event_callbacks_t;

esp_err_t rmt_new_tx_channel(const rmt_tx_channel_config_t *config,
                             rmt_channel_handle_t *ret_chan);
esp_err_t rmt_new_rx_channel(const rmt_rx_channel_config_t *config,
                             rmt_channel_handle_t *ret_chan);
esp_err_t rmt_new_copy_encoder(const rmt_copy_encoder_config_t *config,
                               rmt_encoder_handle_t *ret_encoder);
esp_err_t rmt_del_encoder(rmt_encoder_handle_t encoder);
esp_err_t rmt_enable(rmt_channel_handle_t channel);
esp_err_t rmt_disable(rmt_channel_handle_t channel);
esp_err_t rmt_del_channel(rmt_channel_handle_t channel);
esp_err_t rmt_transmit(rmt_channel_handle_t tx_channel, rmt_encoder_handle_t encoder,
                       const void *payload, size_t payload_bytes,
                       const rmt_transmit_config_t *config);
esp_err_t rmt_receive(rmt_channel_handle_t rx_channel, void *buffer, size_t buffer_size,
                      const rmt_receive_config_t *config);
esp_err_t rmt_rx_register_event_callbacks(rmt_channel_handle_t rx_channel,
                                          const rmt_rx_event_callbacks_t *cbs,
                                          void *user_data);

/* --- GPTIMER: faked in test_signal.c --- */

typedef struct idf_gptimer *gptimer_handle_t;
typedef enum { GPTIMER_COUNT_DOWN = 0, GPTIMER_COUNT_UP } gptimer_count_direction_t;
typedef enum { GPTIMER_CLK_SRC_DEFAULT = 0 } gptimer_clock_source_t;

typedef struct {
    gptimer_clock_source_t clk_src;
    gptimer_count_direction_t direction;
    uint32_t resolution_hz;
    int intr_priority;
    struct {
        uint32_t intr_shared: 1;
        uint32_t allow_pd: 1;
    } flags;
} gptimer_config_t;

typedef struct {
    uint64_t alarm_count;
    uint64_t reload_count;
    struct {
        uint32_t auto_reload_on_alarm: 1;
    } flags;
} gptimer_alarm_config_t;

typedef struct {
    uint64_t count_value;
    uint64_t alarm_value;
} gptimer_alarm_event_data_t;

typedef bool (*gptimer_alarm_cb_t)(gptimer_handle_t timer,
                                   const gptimer_alarm_event_data_t *edata, void *user_ctx);
typedef struct {
    gptimer_alarm_cb_t on_alarm;
} gptimer_event_callbacks_t;

esp_err_t gptimer_new_timer(const gptimer_config_t *config, gptimer_handle_t *ret_timer);
esp_err_t gptimer_del_timer(gptimer_handle_t timer);
esp_err_t gptimer_register_event_callbacks(gptimer_handle_t timer,
                                           const gptimer_event_callbacks_t *cbs,
                                           void *user_data);
esp_err_t gptimer_set_alarm_action(gptimer_handle_t timer,
                                   const gptimer_alarm_config_t *config);
esp_err_t gptimer_enable(gptimer_handle_t timer);
esp_err_t gptimer_disable(gptimer_handle_t timer);
esp_err_t gptimer_start(gptimer_handle_t timer);
esp_err_t gptimer_stop(gptimer_handle_t timer);

/* --- HTTP server: faked in test_web_download.c --- */

typedef struct {
    int fd;
} httpd_req_t;
int httpd_req_to_sockfd(httpd_req_t *req);
esp_err_t httpd_req_async_handler_begin(httpd_req_t *req, httpd_req_t **out);
esp_err_t httpd_req_async_handler_complete(httpd_req_t *req);
esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type);
esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *name, const char *value);
esp_err_t httpd_resp_send_chunk(httpd_req_t *req, const char *data, ssize_t len);

/* --- Wi-Fi and network interfaces: faked in test_net.c --- */

typedef const char *esp_event_base_t;
typedef void (*esp_event_handler_t)(void *ctx, esp_event_base_t base, int32_t id, void *data);
extern esp_event_base_t const WIFI_EVENT, IP_EVENT;
enum { WIFI_EVENT_STA_DISCONNECTED = 5 };
enum { IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP };
esp_err_t esp_event_loop_create_default(void);
esp_err_t esp_event_handler_register(esp_event_base_t base, int32_t id,
                                     esp_event_handler_t handler, void *ctx);

typedef struct {
    uint32_t addr; /* The first number is the lowest byte. */
} esp_ip4_addr_t;
#define IPSTR "%d.%d.%d.%d"
#define IP2STR(ip) \
    (int)((ip)->addr & 0xFF), (int)((ip)->addr >> 8 & 0xFF), \
    (int)((ip)->addr >> 16 & 0xFF), (int)((ip)->addr >> 24 & 0xFF)
typedef struct {
    esp_ip4_addr_t ip;
} esp_netif_ip_info_t;
typedef struct {
    esp_netif_ip_info_t ip_info;
} ip_event_got_ip_t;
typedef struct idf_netif esp_netif_t;
typedef struct {
    bool own;
} esp_netif_config_t;
#define ESP_NETIF_DEFAULT_WIFI_STA() { .own = false }
#define ESP_NETIF_DEFAULT_WIFI_AP() { .own = true }
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_new(const esp_netif_config_t *config);
esp_err_t esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *out);
esp_err_t esp_netif_attach_wifi_station(esp_netif_t *netif);
esp_err_t esp_netif_attach_wifi_ap(esp_netif_t *netif);
esp_err_t esp_wifi_set_default_wifi_sta_handlers(void);
esp_err_t esp_wifi_set_default_wifi_ap_handlers(void);

typedef enum { WIFI_MODE_STA = 1, WIFI_MODE_AP } wifi_mode_t;
typedef enum { WIFI_IF_STA, WIFI_IF_AP } wifi_interface_t;
typedef enum { WIFI_AUTH_OPEN, WIFI_AUTH_WPA_PSK = 2, WIFI_AUTH_WPA2_PSK } wifi_auth_mode_t;
enum { WPA3_SAE_PWE_BOTH = 3 };
enum { WIFI_STORAGE_RAM = 1 };
enum { WIFI_PS_NONE };
typedef struct {
    uint8_t ssid[32], password[64];
    struct {
        wifi_auth_mode_t authmode;
    } threshold;
    int sae_pwe_h2e;
} wifi_sta_config_t;
typedef struct {
    uint8_t ssid[32], password[64];
    uint8_t ssid_len, channel, max_connection;
    wifi_auth_mode_t authmode;
} wifi_ap_config_t;
typedef union {
    wifi_ap_config_t ap;
    wifi_sta_config_t sta;
} wifi_config_t;
typedef struct {
    bool nvs_enable;
} wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() { .nvs_enable = true }
esp_err_t esp_wifi_init(const wifi_init_config_t *config);
esp_err_t esp_wifi_set_storage(int storage);
esp_err_t esp_wifi_set_mode(wifi_mode_t mode);
esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *config);
esp_err_t esp_wifi_set_ps(int mode);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_connect(void);
esp_err_t esp_wifi_disconnect(void);

enum { ESP_MAC_WIFI_SOFTAP = 1 };
esp_err_t esp_read_mac(uint8_t *mac, int type);
void esp_fill_random(void *data, size_t len);
void bootloader_random_enable(void);
