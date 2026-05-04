/**
 * @file bridge_kiss_uart.h
 * @brief UART KISS physical-layer driver — raw KISS frame passthrough.
 *
 * Wraps ax25_uart (hardware init) and ax25_kiss (framing) to provide a
 * UART-based KISS link.  Received KISS frames are de-stuffed and delivered
 * to the on_rx_frame callback as raw payload bytes (port, command, data, len)
 * — no AX.25 decode step.  Outgoing frames are KISS-encoded and queued to
 * a dedicated TX task.
 *
 * UART hardware is configured via ax25_config keys (set before calling init):
 *   uart.no, uart.baud, uart.tx_pin, uart.rx_pin
 *
 * Typical usage
 * -------------
 * @code
 *   static bridge_kiss_uart_t uart;
 *
 *   static void on_rx(uint8_t port, uint8_t command,
 *                     const uint8_t *data, size_t len, void *user_data) {
 *       // forward to TCP clients
 *   }
 *
 *   bridge_kiss_uart_init(on_rx, NULL, &uart);
 *
 *   // Send a KISS frame to the TNC:
 *   bridge_kiss_uart_send(0, 0, frame_data, frame_len, &uart);
 *
 *   bridge_kiss_uart_deinit(&uart);
 * @endcode
 */

#ifndef BRIDGE_KISS_UART_H
#define BRIDGE_KISS_UART_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ax25_kiss.h"
#include "driver/uart.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Called with each decoded KISS frame received from the UART.
 *
 * @param port      KISS port nibble (0-15)
 * @param command   KISS command nibble (0 = data frame)
 * @param data      De-stuffed KISS payload
 * @param len       Length of @p data
 * @param user_data Caller-supplied opaque pointer
 */
typedef void (*bridge_kiss_uart_on_rx_frame_t)(uint8_t port, uint8_t command,
                                                const uint8_t *data, size_t len,
                                                void *user_data);

/** Encoded KISS frame queued for UART transmission. */
typedef struct {
    size_t  len;
    uint8_t data[AX25_KISS_MAX_ENCODED_SIZE];
} bridge_kiss_uart_tx_item_t;

/**
 * @brief Runtime context for the UART KISS driver.
 *
 * Allocate as a static or long-lived variable and pass to
 * bridge_kiss_uart_init().  Must remain valid until bridge_kiss_uart_deinit()
 * returns.  All fields are managed by the driver; treat as opaque.
 */
typedef struct {
    bridge_kiss_uart_on_rx_frame_t on_rx_frame;
    void                          *user_data;
    uart_port_t                    uart_num;
    volatile bool                  running;
    ax25_kiss_decoder_t            kiss_decoder;
    TaskHandle_t                   rx_task_handle;
    TaskHandle_t                   tx_task_handle;
    QueueHandle_t                  tx_queue;
    SemaphoreHandle_t              tx_mutex;
} bridge_kiss_uart_t;

/**
 * @brief Initialise the UART KISS driver.
 *
 * Reads UART hardware parameters from ax25_config (uart.no, uart.baud,
 * uart.tx_pin, uart.rx_pin), installs the UART driver, and spawns RX and TX
 * tasks.
 *
 * @param on_rx_frame  Called for each decoded KISS frame (must not be NULL)
 * @param user_data    Opaque pointer forwarded to on_rx_frame
 * @param ctx          Caller-allocated context (must remain valid until deinit)
 * @return ESP_OK on success
 */
esp_err_t bridge_kiss_uart_init(bridge_kiss_uart_on_rx_frame_t on_rx_frame,
                                 void *user_data,
                                 bridge_kiss_uart_t *ctx);

/**
 * @brief Stop the RX/TX tasks and release the UART driver.
 */
void bridge_kiss_uart_deinit(bridge_kiss_uart_t *ctx);

/**
 * @brief Send a KISS frame to the uplink TNC via UART.
 *
 * KISS-encodes (@p port, @p command, @p data, @p len) and queues the result
 * for transmission by the TX task.
 *
 * @return ESP_OK if queued successfully, ESP_ERR_NO_MEM if TX queue is full
 */
esp_err_t bridge_kiss_uart_send(uint8_t port, uint8_t command,
                                 const uint8_t *data, size_t len,
                                 bridge_kiss_uart_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* BRIDGE_KISS_UART_H */
