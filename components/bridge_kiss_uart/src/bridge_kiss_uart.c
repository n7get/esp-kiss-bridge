/**
 * @file bridge_kiss_uart.c
 * @brief UART KISS physical-layer driver — raw KISS frame passthrough
 */

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ax25_kiss.h"
#include "ax25_uart.h"
#include "bridge_kiss_uart.h"

static const char *TAG = "BRIDGE_KISS_UART";

#define UART_TX_QUEUE_DEPTH  8
#define UART_RX_TASK_STACK   4096
#define UART_TX_TASK_STACK   3072
#define UART_TASK_PRIORITY   5
#define UART_WRITE_RETRIES   3
#define UART_WRITE_BACKOFF_MS 10

/* -------------------------------------------------------------------------
 * Internal helpers
 * ---------------------------------------------------------------------- */

static esp_err_t uart_write_with_retry(bridge_kiss_uart_t *ctx,
                                        const uint8_t *data, size_t len)
{
    size_t offset  = 0;
    int    retries = 0;

    while (offset < len) {
        int written = uart_write_bytes(ctx->uart_num,
                                        (const char *)data + offset,
                                        len - offset);
        if (written > 0) {
            offset += (size_t)written;
            retries = 0;
            continue;
        }

        retries++;
        if (retries > UART_WRITE_RETRIES) {
            ESP_LOGE(TAG, "UART write failed after %d retries", UART_WRITE_RETRIES);
            return ESP_FAIL;
        }
        vTaskDelay(pdMS_TO_TICKS(UART_WRITE_BACKOFF_MS));
    }

    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * KISS decoder callback (fires inside the RX task)
 * ---------------------------------------------------------------------- */

static void uart_kiss_frame_cb(uint8_t port, uint8_t command,
                                const uint8_t *data, size_t len, void *user_data)
{
    bridge_kiss_uart_t *ctx = (bridge_kiss_uart_t *)user_data;
    if (ctx == NULL || ctx->on_rx_frame == NULL) {
        return;
    }
    ctx->on_rx_frame(port, command, data, len, ctx->user_data);
}

/* -------------------------------------------------------------------------
 * RX task: reads UART bytes → feeds KISS decoder
 * ---------------------------------------------------------------------- */

static void uart_rx_task(void *arg)
{
    bridge_kiss_uart_t *ctx = (bridge_kiss_uart_t *)arg;
    uint8_t rx_buf[256];

    while (ctx->running) {
        int len = uart_read_bytes(ctx->uart_num, rx_buf, sizeof(rx_buf),
                                   pdMS_TO_TICKS(100));
        if (len > 0) {
            ax25_kiss_decoder_process_bytes(&ctx->kiss_decoder,
                                             rx_buf, (size_t)len);
        }
    }

    ctx->rx_task_handle = NULL;
    vTaskDelete(NULL);
}

/* -------------------------------------------------------------------------
 * TX task: dequeues KISS-encoded items → writes to UART
 * ---------------------------------------------------------------------- */

static void uart_tx_task(void *arg)
{
    bridge_kiss_uart_t       *ctx = (bridge_kiss_uart_t *)arg;
    bridge_kiss_uart_tx_item_t item;

    while (ctx->running) {
        if (xQueueReceive(ctx->tx_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }

        if (!ctx->running) {
            break;
        }

        xSemaphoreTake(ctx->tx_mutex, portMAX_DELAY);
        esp_err_t err = uart_write_with_retry(ctx, item.data, item.len);
        xSemaphoreGive(ctx->tx_mutex);

        if (err != ESP_OK) {
            ESP_LOGW(TAG, "queued UART write failed: %s", esp_err_to_name(err));
        }
    }

    ctx->tx_task_handle = NULL;
    vTaskDelete(NULL);
}

/* -------------------------------------------------------------------------
 * Public API
 * ---------------------------------------------------------------------- */

esp_err_t bridge_kiss_uart_init(bridge_kiss_uart_on_rx_frame_t on_rx_frame,
                                 void *user_data,
                                 bridge_kiss_uart_t *ctx)
{
    if (ctx == NULL || on_rx_frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->on_rx_frame = on_rx_frame;
    ctx->user_data   = user_data;

    /* Initialise UART hardware from ax25_config (uart.no/baud/tx_pin/rx_pin) */
    esp_err_t err = ax25_uart_init(&ctx->uart_num);
    if (err != ESP_OK) {
        return err;
    }

    ctx->tx_mutex = xSemaphoreCreateMutex();
    if (ctx->tx_mutex == NULL) {
        ax25_uart_deinit(ctx->uart_num);
        return ESP_ERR_NO_MEM;
    }

    ctx->tx_queue = xQueueCreate(UART_TX_QUEUE_DEPTH,
                                  sizeof(bridge_kiss_uart_tx_item_t));
    if (ctx->tx_queue == NULL) {
        vSemaphoreDelete(ctx->tx_mutex);
        ctx->tx_mutex = NULL;
        ax25_uart_deinit(ctx->uart_num);
        return ESP_ERR_NO_MEM;
    }

    ax25_kiss_decoder_init(&ctx->kiss_decoder, uart_kiss_frame_cb, ctx);

    ctx->running = true;

    if (xTaskCreate(uart_rx_task, "bridge_uart_rx", UART_RX_TASK_STACK,
                    ctx, UART_TASK_PRIORITY, &ctx->rx_task_handle) != pdPASS) {
        ctx->running = false;
        vQueueDelete(ctx->tx_queue);
        ctx->tx_queue = NULL;
        vSemaphoreDelete(ctx->tx_mutex);
        ctx->tx_mutex = NULL;
        ax25_uart_deinit(ctx->uart_num);
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(uart_tx_task, "bridge_uart_tx", UART_TX_TASK_STACK,
                    ctx, UART_TASK_PRIORITY, &ctx->tx_task_handle) != pdPASS) {
        ctx->running = false;
        /* RX task will exit on next loop iteration */
        vQueueDelete(ctx->tx_queue);
        ctx->tx_queue = NULL;
        vSemaphoreDelete(ctx->tx_mutex);
        ctx->tx_mutex = NULL;
        ax25_uart_deinit(ctx->uart_num);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "UART%d initialised", (int)ctx->uart_num);
    return ESP_OK;
}

void bridge_kiss_uart_deinit(bridge_kiss_uart_t *ctx)
{
    if (ctx == NULL || !ctx->running) {
        return;
    }

    ctx->running = false;

    /* Give tasks a chance to exit cleanly */
    vTaskDelay(pdMS_TO_TICKS(200));

    if (ctx->tx_queue) {
        vQueueDelete(ctx->tx_queue);
        ctx->tx_queue = NULL;
    }
    if (ctx->tx_mutex) {
        vSemaphoreDelete(ctx->tx_mutex);
        ctx->tx_mutex = NULL;
    }

    ax25_uart_deinit(ctx->uart_num);
}

esp_err_t bridge_kiss_uart_send(uint8_t port, uint8_t command,
                                 const uint8_t *data, size_t len,
                                 bridge_kiss_uart_t *ctx)
{
    if (ctx == NULL || data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ctx->running || ctx->tx_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    bridge_kiss_uart_tx_item_t item;
    item.len = ax25_kiss_encode(port, command, data, len,
                                 item.data, sizeof(item.data));
    if (item.len == 0) {
        ESP_LOGE(TAG, "ax25_kiss_encode failed");
        return ESP_FAIL;
    }

    if (xQueueSend(ctx->tx_queue, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "TX queue full, dropping frame");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}
