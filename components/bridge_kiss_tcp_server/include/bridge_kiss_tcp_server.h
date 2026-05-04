/**
 * @file bridge_kiss_tcp_server.h
 * @brief KISS-over-TCP server that works with raw KISS frames.
 *
 * Wraps ax25_phy_tcp_server with KISS framing.  Received KISS frames are
 * de-stuffed and delivered to the on_rx_frame callback as raw payload bytes
 * (port, command, data, len) — no AX.25 decode step.  Outgoing data is
 * KISS-encoded and forwarded to the PHY transport.
 *
 * Typical usage
 * -------------
 * @code
 *   static bridge_kiss_tcp_server_t srv;
 *
 *   static void on_rx(bridge_kiss_tcp_server_conn_t *conn,
 *                     uint8_t port, uint8_t command,
 *                     const uint8_t *data, size_t len) {
 *       // forward to uplink
 *   }
 *
 *   bridge_kiss_tcp_server_init(NULL, NULL, on_rx, NULL, &srv);
 *
 *   // Broadcast a KISS frame to all connected clients:
 *   bridge_kiss_tcp_server_broadcast(&srv, 0, 0, frame_data, frame_len);
 *
 *   bridge_kiss_tcp_server_deinit(&srv);
 * @endcode
 */

#ifndef BRIDGE_KISS_TCP_SERVER_H
#define BRIDGE_KISS_TCP_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ax25_kiss.h"
#include "ax25_phy_tcp_server.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bridge_kiss_tcp_server_conn bridge_kiss_tcp_server_conn_t;
typedef struct bridge_kiss_tcp_server      bridge_kiss_tcp_server_t;

/**
 * @brief Called when a TCP client connects.
 */
typedef void (*bridge_kiss_tcp_server_on_connected_t)(
    bridge_kiss_tcp_server_conn_t *conn);

/**
 * @brief Called when a TCP client disconnects.
 */
typedef void (*bridge_kiss_tcp_server_on_disconnected_t)(
    bridge_kiss_tcp_server_conn_t *conn);

/**
 * @brief Called with each decoded KISS frame received from a TCP client.
 *
 * @param conn     Connection that received the frame
 * @param port     KISS port nibble (0-15)
 * @param command  KISS command nibble (0 = data frame)
 * @param data     De-stuffed KISS payload (AX.25 frame bytes)
 * @param len      Length of @p data
 */
typedef void (*bridge_kiss_tcp_server_on_rx_frame_t)(
    bridge_kiss_tcp_server_conn_t *conn,
    uint8_t port, uint8_t command,
    const uint8_t *data, size_t len);

/** Per-connection state. */
struct bridge_kiss_tcp_server_conn {
    bridge_kiss_tcp_server_t   *server;
    ax25_phy_tcp_server_conn_t *tcp_conn;
    ax25_kiss_decoder_t         kiss_decoder;
    volatile bool               in_use;
    volatile bool               running;
    void                       *user_data;
};

/** Server state — allocate as static or long-lived variable. */
struct bridge_kiss_tcp_server {
    bridge_kiss_tcp_server_on_connected_t    on_connected;
    bridge_kiss_tcp_server_on_disconnected_t on_disconnected;
    bridge_kiss_tcp_server_on_rx_frame_t     on_rx_frame;
    void                                    *user_data;
    ax25_phy_tcp_server_t                    tcp_server;
    bridge_kiss_tcp_server_conn_t           *conns;  /**< heap-allocated, max_clients entries */
};

static inline void bridge_kiss_tcp_server_conn_set_user_data(
    bridge_kiss_tcp_server_conn_t *conn, void *user_data)
{
    conn->user_data = user_data;
}

static inline void *bridge_kiss_tcp_server_conn_get_user_data(
    const bridge_kiss_tcp_server_conn_t *conn)
{
    return conn->user_data;
}

static inline void *bridge_kiss_tcp_server_get_user_data(
    const bridge_kiss_tcp_server_conn_t *conn)
{
    return conn->server->user_data;
}

/**
 * @brief Initialise the KISS TCP server.
 *
 * Reads the port from ax25_cfg key "net.kiss.port" and max clients from
 * "net.kiss.max_conns".  Spawns an accept task and per-connection tasks.
 *
 * @param on_connected    Called when a client connects (may be NULL)
 * @param on_disconnected Called when a client disconnects (may be NULL)
 * @param on_rx_frame     Called for each decoded KISS frame (must not be NULL)
 * @param user_data       Opaque pointer forwarded to callbacks via
 *                        bridge_kiss_tcp_server_get_user_data()
 * @param ctx             Caller-allocated context (must remain valid until deinit)
 * @return ESP_OK on success
 */
esp_err_t bridge_kiss_tcp_server_init(
    bridge_kiss_tcp_server_on_connected_t on_connected,
    bridge_kiss_tcp_server_on_disconnected_t on_disconnected,
    bridge_kiss_tcp_server_on_rx_frame_t on_rx_frame,
    void *user_data,
    bridge_kiss_tcp_server_t *ctx);

/**
 * @brief Stop the server and release all resources.
 */
void bridge_kiss_tcp_server_deinit(bridge_kiss_tcp_server_t *ctx);

/**
 * @brief Send a KISS frame to one connected client.
 *
 * KISS-encodes (@p port, @p command, @p data, @p len) and queues the
 * result for transmission.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if the connection is gone
 */
esp_err_t bridge_kiss_tcp_server_conn_send(
    bridge_kiss_tcp_server_conn_t *conn,
    uint8_t port, uint8_t command,
    const uint8_t *data, size_t len);

/**
 * @brief Broadcast a KISS frame to all currently-connected clients.
 *
 * Encodes the frame once then sends it to every active connection.
 * Errors on individual connections are logged and skipped.
 *
 * @return ESP_OK always (per-connection errors are non-fatal)
 */
esp_err_t bridge_kiss_tcp_server_broadcast(
    bridge_kiss_tcp_server_t *ctx,
    uint8_t port, uint8_t command,
    const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* BRIDGE_KISS_TCP_SERVER_H */
