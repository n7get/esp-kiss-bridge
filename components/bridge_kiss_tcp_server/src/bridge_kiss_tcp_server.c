/**
 * @file bridge_kiss_tcp_server.c
 * @brief KISS-over-TCP server — raw KISS frame passthrough
 */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "ax25_kiss.h"
#include "ax25_phy_tcp_server.h"
#include "bridge_kiss_tcp_server.h"

static const char *TAG = "BRIDGE_KISS_TCP_SRV";

/* -------------------------------------------------------------------------
 * Internal helpers
 * ---------------------------------------------------------------------- */

static void *calloc_prefer_psram(size_t count, size_t elem_size)
{
#if CONFIG_SPIRAM
    void *ptr = heap_caps_calloc(count, elem_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr != NULL) {
        return ptr;
    }
#endif
    return calloc(count, elem_size);
}

/** Map a raw tcp_conn pointer back to the bridge conn wrapper. */
static bridge_kiss_tcp_server_conn_t *wrap_conn_from_tcp(
    bridge_kiss_tcp_server_t *srv,
    ax25_phy_tcp_server_conn_t *tcp_conn)
{
    ptrdiff_t idx = tcp_conn - srv->tcp_server.conns;
    if (idx < 0 || (size_t)idx >= srv->tcp_server.max_clients) {
        return NULL;
    }
    return &srv->conns[idx];
}

/* -------------------------------------------------------------------------
 * KISS decoder callback (fires inside the TCP RX task)
 * ---------------------------------------------------------------------- */

static void kiss_frame_cb(uint8_t port, uint8_t command,
                           const uint8_t *data, size_t len, void *user_data)
{
    bridge_kiss_tcp_server_conn_t *conn =
        (bridge_kiss_tcp_server_conn_t *)user_data;
    if (conn == NULL || conn->server == NULL) {
        return;
    }

    if (conn->server->on_rx_frame) {
        conn->server->on_rx_frame(conn, port, command, data, len);
    }
}

/* -------------------------------------------------------------------------
 * ax25_phy_tcp_server callbacks
 * ---------------------------------------------------------------------- */

static void on_tcp_connected(ax25_phy_tcp_server_conn_t *tcp_conn)
{
    bridge_kiss_tcp_server_t *srv =
        (bridge_kiss_tcp_server_t *)ax25_phy_tcp_server_get_user_data(tcp_conn);
    if (srv == NULL) {
        return;
    }

    bridge_kiss_tcp_server_conn_t *conn = wrap_conn_from_tcp(srv, tcp_conn);
    if (conn == NULL) {
        ESP_LOGE(TAG, "on_tcp_connected: could not map connection");
        return;
    }

    conn->server   = srv;
    conn->tcp_conn = tcp_conn;
    conn->in_use   = true;
    conn->running  = true;
    conn->user_data = NULL;
    ax25_kiss_decoder_reset(&conn->kiss_decoder);
    ax25_phy_tcp_server_conn_set_user_data(tcp_conn, conn);

    ESP_LOGI(TAG, "client connected");

    if (srv->on_connected) {
        srv->on_connected(conn);
    }
}

static void on_tcp_disconnected(ax25_phy_tcp_server_conn_t *tcp_conn)
{
    bridge_kiss_tcp_server_conn_t *conn =
        (bridge_kiss_tcp_server_conn_t *)ax25_phy_tcp_server_conn_get_user_data(tcp_conn);
    if (conn == NULL || conn->server == NULL) {
        return;
    }

    bridge_kiss_tcp_server_t *srv = conn->server;

    if (srv->on_disconnected) {
        srv->on_disconnected(conn);
    }

    ESP_LOGI(TAG, "client disconnected");

    conn->running   = false;
    conn->in_use    = false;
    conn->tcp_conn  = NULL;
    conn->user_data = NULL;
    ax25_phy_tcp_server_conn_set_user_data(tcp_conn, NULL);
}

static void on_tcp_rx_data(ax25_phy_tcp_server_conn_t *tcp_conn,
                            const uint8_t *data, size_t len)
{
    bridge_kiss_tcp_server_conn_t *conn =
        (bridge_kiss_tcp_server_conn_t *)ax25_phy_tcp_server_conn_get_user_data(tcp_conn);
    if (conn == NULL) {
        return;
    }
    ax25_kiss_decoder_process_bytes(&conn->kiss_decoder, data, len);
}

/* -------------------------------------------------------------------------
 * Public API
 * ---------------------------------------------------------------------- */

esp_err_t bridge_kiss_tcp_server_init(
    bridge_kiss_tcp_server_on_connected_t on_connected,
    bridge_kiss_tcp_server_on_disconnected_t on_disconnected,
    bridge_kiss_tcp_server_on_rx_frame_t on_rx_frame,
    void *user_data,
    bridge_kiss_tcp_server_t *ctx)
{
    if (ctx == NULL || on_rx_frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(ctx, 0, sizeof(*ctx));
    ctx->on_connected    = on_connected;
    ctx->on_disconnected = on_disconnected;
    ctx->on_rx_frame     = on_rx_frame;
    ctx->user_data       = user_data;

    esp_err_t err = ax25_phy_tcp_server_init("net.kiss.port",
                                              on_tcp_connected,
                                              on_tcp_disconnected,
                                              on_tcp_rx_data,
                                              ctx,
                                              &ctx->tcp_server);
    if (err != ESP_OK) {
        return err;
    }

    ctx->conns = calloc_prefer_psram(ctx->tcp_server.max_clients,
                                     sizeof(bridge_kiss_tcp_server_conn_t));
    if (ctx->conns == NULL) {
        ax25_phy_tcp_server_deinit(&ctx->tcp_server);
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < ctx->tcp_server.max_clients; i++) {
        ctx->conns[i].server   = ctx;
        ctx->conns[i].tcp_conn = NULL;
        ctx->conns[i].in_use   = false;
        ctx->conns[i].running  = false;
        ctx->conns[i].user_data = NULL;
        ax25_kiss_decoder_init(&ctx->conns[i].kiss_decoder, kiss_frame_cb,
                                &ctx->conns[i]);
    }

    ESP_LOGI(TAG, "listening on port %u (max %zu clients)",
             (unsigned)ctx->tcp_server.port, ctx->tcp_server.max_clients);
    return ESP_OK;
}

void bridge_kiss_tcp_server_deinit(bridge_kiss_tcp_server_t *ctx)
{
    if (ctx == NULL) {
        return;
    }

    ax25_phy_tcp_server_deinit(&ctx->tcp_server);

    if (ctx->conns) {
        size_t max = ctx->tcp_server.max_clients;
        for (size_t i = 0; i < max; i++) {
            ctx->conns[i].running   = false;
            ctx->conns[i].in_use    = false;
            ctx->conns[i].tcp_conn  = NULL;
            ctx->conns[i].user_data = NULL;
            ax25_kiss_decoder_reset(&ctx->conns[i].kiss_decoder);
        }
        free(ctx->conns);
        ctx->conns = NULL;
    }
}

esp_err_t bridge_kiss_tcp_server_conn_send(
    bridge_kiss_tcp_server_conn_t *conn,
    uint8_t port, uint8_t command,
    const uint8_t *data, size_t len)
{
    if (conn == NULL || data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (conn->tcp_conn == NULL || !conn->in_use || !conn->running) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t encoded[AX25_KISS_MAX_ENCODED_SIZE];
    size_t encoded_len = ax25_kiss_encode(port, command, data, len,
                                           encoded, sizeof(encoded));
    if (encoded_len == 0) {
        ESP_LOGE(TAG, "ax25_kiss_encode failed");
        return ESP_FAIL;
    }

    return ax25_phy_tcp_server_conn_send(conn->tcp_conn, encoded, encoded_len);
}

esp_err_t bridge_kiss_tcp_server_broadcast(
    bridge_kiss_tcp_server_t *ctx,
    uint8_t port, uint8_t command,
    const uint8_t *data, size_t len)
{
    if (ctx == NULL || data == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Encode once, send to every active connection. */
    uint8_t encoded[AX25_KISS_MAX_ENCODED_SIZE];
    size_t encoded_len = ax25_kiss_encode(port, command, data, len,
                                           encoded, sizeof(encoded));
    if (encoded_len == 0) {
        ESP_LOGE(TAG, "ax25_kiss_encode failed in broadcast");
        return ESP_FAIL;
    }

    size_t max = ctx->tcp_server.max_clients;
    for (size_t i = 0; i < max; i++) {
        bridge_kiss_tcp_server_conn_t *conn = &ctx->conns[i];
        if (!conn->in_use || !conn->running || conn->tcp_conn == NULL) {
            continue;
        }
        esp_err_t err = ax25_phy_tcp_server_conn_send(conn->tcp_conn,
                                                       encoded, encoded_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "broadcast to conn[%zu] failed: %s",
                     i, esp_err_to_name(err));
        }
    }

    return ESP_OK;
}
