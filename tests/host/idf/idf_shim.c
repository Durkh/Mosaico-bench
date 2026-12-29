// SPDX-License-Identifier: Apache-2.0
#include "idf_shim.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "test_util.h"

#define MAX_TASKS 4

struct idf_queue {
    size_t length, item_size, count;
    uint8_t items[];
};

struct idf_task {
    TaskFunction_t function;
    const char *name;
    void *arg;
};

int64_t idf_time_us;
bool (*idf_on_idle)(void);
bool idf_heap_caps_fail;

static struct idf_task s_tasks[MAX_TASKS];
static size_t s_task_count;
static jmp_buf s_task_end;

static void wait_ticks(TickType_t ticks)
{
    idf_time_us += (int64_t)ticks * portTICK_PERIOD_MS * 1000;
}

const char *esp_err_to_name(esp_err_t err)
{
    return err == ESP_OK ? "ESP_OK" : "error";
}

int64_t esp_timer_get_time(void)
{
    return idf_time_us;
}

void *heap_caps_malloc(size_t size, uint32_t caps)
{
    (void)caps;
    if (idf_heap_caps_fail) {
        return NULL;
    }
    return malloc(size);
}

void heap_caps_free(void *data)
{
    free(data);
}

void mbedtls_platform_zeroize(void *data, size_t len)
{
    memset(data, 0, len);
}

QueueHandle_t xQueueCreate(UBaseType_t length, UBaseType_t item_size)
{
    struct idf_queue *queue = calloc(1, sizeof(*queue) + (size_t)length * item_size);
    CHECK(queue != NULL);
    queue->length = length;
    queue->item_size = item_size;
    return queue;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    if (queue->count == queue->length) {
        CHECK(wait != portMAX_DELAY); /* Nothing else runs that could make room. */
        wait_ticks(wait);
        return pdFALSE;
    }
    if (queue->item_size) {
        memcpy(queue->items + queue->count * queue->item_size, item, queue->item_size);
    }
    queue->count++;
    return pdTRUE;
}

BaseType_t xQueueOverwrite(QueueHandle_t queue, const void *item)
{
    if (queue->count == queue->length) { /* Drop the oldest item to make room. */
        memmove(queue->items, queue->items + queue->item_size,
                (queue->count - 1) * queue->item_size);
        queue->count--;
    }
    if (queue->item_size) {
        memcpy(queue->items + queue->count * queue->item_size, item, queue->item_size);
    }
    queue->count++;
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait)
{
    if (!queue->count && (wait == portMAX_DELAY || (idf_on_idle && !idf_on_idle()))) {
        longjmp(s_task_end, 1);
    }
    if (!queue->count) {
        wait_ticks(wait);
        return pdFALSE;
    }
    queue->count--;
    memcpy(item, queue->items, queue->item_size);
    memmove(queue->items, queue->items + queue->item_size, queue->count * queue->item_size);
    return pdTRUE;
}

UBaseType_t uxQueueMessagesWaiting(QueueHandle_t queue)
{
    return (UBaseType_t)queue->count;
}

void vQueueDelete(QueueHandle_t queue)
{
    free(queue);
}

SemaphoreHandle_t xSemaphoreCreateBinary(void)
{
    return xQueueCreate(1, 0);
}

SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    const SemaphoreHandle_t mutex = xSemaphoreCreateBinary();
    xSemaphoreGive(mutex);
    return mutex;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait)
{
    if (!semaphore->count) {
        CHECK(wait != portMAX_DELAY); /* A deadlock. */
        wait_ticks(wait);
        return pdFALSE;
    }
    semaphore->count = 0;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    return xQueueSend(semaphore, NULL, 0);
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t semaphore, BaseType_t *higher_priority_woken)
{
    if (higher_priority_woken != NULL) {
        *higher_priority_woken = pdFALSE; /* One thread: no task can be woken. */
    }
    return xSemaphoreGive(semaphore);
}

void vSemaphoreDelete(SemaphoreHandle_t semaphore)
{
    vQueueDelete(semaphore);
}

BaseType_t xTaskCreate(TaskFunction_t function, const char *name, uint32_t stack, void *arg,
                       UBaseType_t priority, TaskHandle_t *out)
{
    CHECK(stack > 0 && priority > 0 && s_task_count < MAX_TASKS);
    struct idf_task *task = &s_tasks[s_task_count++];
    *task = (struct idf_task) {
        .function = function, .name = name, .arg = arg
    };
    if (out) {
        *out = task;
    }
    return pdPASS;
}

void vTaskDelete(TaskHandle_t task)
{
    CHECK(task == &s_tasks[s_task_count - 1]);
    s_task_count--;
}

void vTaskDelay(TickType_t ticks)
{
    wait_ticks(ticks);
}

TickType_t xTaskGetTickCount(void)
{
    return (TickType_t)(idf_time_us / 1000 / portTICK_PERIOD_MS);
}

void idf_run_task(const char *name)
{
    for (size_t i = 0; i < s_task_count; i++) {
        if (strcmp(s_tasks[i].name, name) == 0) {
            if (setjmp(s_task_end) == 0) {
                s_tasks[i].function(s_tasks[i].arg);
            }
            return;
        }
    }
    CHECK(!"no such task");
}

esp_err_t nvs_open(const char *name, int mode, nvs_handle_t *out)
{
    (void)name;
    *out = 1;
    return mode == NVS_READWRITE ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_get_blob(nvs_handle_t nvs, const char *key, void *out, size_t *size)
{
    (void)nvs, (void)key, (void)out, (void)size;
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_set_blob(nvs_handle_t nvs, const char *key, const void *data, size_t size)
{
    (void)nvs, (void)key, (void)data, (void)size;
    return ESP_OK;
}

esp_err_t nvs_get_str(nvs_handle_t nvs, const char *key, char *out, size_t *size)
{
    return nvs_get_blob(nvs, key, out, size);
}

esp_err_t nvs_set_str(nvs_handle_t nvs, const char *key, const char *text)
{
    return nvs_set_blob(nvs, key, text, strlen(text) + 1);
}

esp_err_t nvs_commit(nvs_handle_t nvs)
{
    (void)nvs;
    return ESP_OK;
}

void nvs_close(nvs_handle_t nvs)
{
    (void)nvs;
}
