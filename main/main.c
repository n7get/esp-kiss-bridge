//
//    Copyright (C) 2026 Robert Ambrose N7GET
//
//    This program is free software: you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation, either version 2 of the License, or
//    (at your option) any later version.
//
//    This program is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with this program.  If not, see <http://www.gnu.org/licenses/>.

/**
 * @file main.c
 * @brief ESP KISS Bridge — forward KISS frames between a UART uplink TNC and
 *        multiple TCP KISS clients.
 *
 * Data flow:
 *   UART RX  →  bridge_kiss_uart  →  broadcast to all TCP clients
 *   TCP client RX  →  bridge_kiss_tcp_server  →  bridge_kiss_uart TX
 *   (no client-to-client forwarding)
 *
 * Configuration:
 *   - UART and TCP settings via menuconfig (Kconfig.projbuild)
 *   - WiFi STA credentials stored in NVS; configurable via HTTP at /
 *   - WiFi AP fallback (SSID: CONFIG_BRIDGE_WIFI_AP_SSID) when STA absent
 */

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "esp_heap_caps.h"

#include "ax25_config.h"
#include "ax25_wifi.h"

#include "bridge_kiss_tcp_server.h"
#include "bridge_kiss_uart.h"

static const char *TAG = "BRIDGE";

#define NVS_NAMESPACE   "kiss_bridge"
#define NVS_KEY_SSID    "wifi_ssid"
#define NVS_KEY_PASS    "wifi_pass"

/* -------------------------------------------------------------------------
 * Global driver contexts
 * ---------------------------------------------------------------------- */

static bridge_kiss_uart_t       s_uart;
static bridge_kiss_tcp_server_t s_tcp_srv;
static ax25_wifi_t              s_wifi;

/* -------------------------------------------------------------------------
 * Bridge callbacks
 * ---------------------------------------------------------------------- */

static void tcp_on_connected(bridge_kiss_tcp_server_conn_t *conn)
{
    (void)conn;
    ESP_LOGI(TAG, "TCP client connected");
}

static void tcp_on_disconnected(bridge_kiss_tcp_server_conn_t *conn)
{
    (void)conn;
    ESP_LOGI(TAG, "TCP client disconnected");
}

/**
 * UART RX: frame received from uplink TNC → broadcast to all TCP clients.
 */
static void uart_on_rx_frame(uint8_t port, uint8_t command,
                              const uint8_t *data, size_t len, void *user_data)
{
    (void)user_data;
    ESP_LOGI(TAG, "UART→TCP  port=%u cmd=%u len=%zu", port, command, len);
    esp_err_t err = bridge_kiss_tcp_server_broadcast(&s_tcp_srv, port, command,
                                                      data, len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "broadcast failed: %s", esp_err_to_name(err));
    }
}

/**
 * TCP client RX: frame received from a client → forward to uplink UART.
 */
static void tcp_on_rx_frame(bridge_kiss_tcp_server_conn_t *conn,
                             uint8_t port, uint8_t command,
                             const uint8_t *data, size_t len)
{
    (void)conn;
    ESP_LOGI(TAG, "TCP→UART  port=%u cmd=%u len=%zu", port, command, len);
    esp_err_t err = bridge_kiss_uart_send(port, command, data, len, &s_uart);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "uart_send failed: %s", esp_err_to_name(err));
    }
}

/* -------------------------------------------------------------------------
 * NVS helpers
 * ---------------------------------------------------------------------- */

static void nvs_read_str(const char *key, char *out, size_t out_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, key, out, &out_len);
        nvs_close(h);
    }
}

static esp_err_t nvs_write_str(const char *key, const char *value)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, value);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* -------------------------------------------------------------------------
 * HTTP config server
 * ---------------------------------------------------------------------- */

/* Minimal HTML config page. */
static const char *s_config_page_fmt =
    "<!DOCTYPE html><html><head>"
    "<meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>KISS Bridge</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:sans-serif;max-width:480px;margin:0 auto;padding:24px 16px;background:#f5f5f5}"
    "h2{margin:0 0 24px;font-size:1.4rem;color:#222}"
    ".card{background:#fff;border-radius:8px;padding:20px;box-shadow:0 1px 4px rgba(0,0,0,.12)}"
    "label{display:block;margin-bottom:16px;font-size:.95rem;color:#444}"
    "input{display:block;width:100%%;margin-top:6px;padding:12px;font-size:1rem;"
    "border:1px solid #ccc;border-radius:6px;outline:none}"
    "input:focus{border-color:#0066cc}"
    "button{display:block;width:100%%;margin-top:8px;padding:14px;"
    "font-size:1rem;font-weight:600;color:#fff;background:#0066cc;"
    "border:none;border-radius:6px;cursor:pointer}"
    "button:active{background:#0052a3}"
    "</style>"
    "</head><body>"
    "<h2>KISS Bridge</h2>"
    "<div class='card'>"
    "<form method='post' action='/save'>"
    "<label>WiFi SSID<input name='ssid' value='%s' maxlength='32' autocomplete='off' spellcheck='false'></label>"
    "<label>WiFi Password<input name='pass' type='password' maxlength='64' autocomplete='new-password'></label>"
    "<button type='submit'>Save</button>"
    "</form>"
    "</div>"
    "</body></html>";

static const char *s_saved_page =
    "<!DOCTYPE html><html><head>"
    "<meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Saved</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:sans-serif;max-width:480px;margin:0 auto;padding:24px 16px;background:#f5f5f5}"
    "h2{margin:0 0 8px;font-size:1.4rem;color:#222}"
    "p{color:#444;margin:0 0 24px}"
    ".card{background:#fff;border-radius:8px;padding:20px;box-shadow:0 1px 4px rgba(0,0,0,.12)}"
    "button{display:block;width:100%%;padding:14px;font-size:1rem;font-weight:600;"
    "color:#fff;background:#cc3300;border:none;border-radius:6px;cursor:pointer}"
    "button:active{background:#a32800}"
    "</style>"
    "</head><body>"
    "<h2>Settings saved</h2>"
    "<p>Press Reboot to apply the new WiFi credentials.</p>"
    "<div class='card'>"
    "<form method='post' action='/reboot'>"
    "<button type='submit'>Reboot</button>"
    "</form>"
    "</div>"
    "</body></html>";

static esp_err_t handle_get_root(httpd_req_t *req)
{
    char ssid[33] = {0};
    nvs_read_str(NVS_KEY_SSID, ssid, sizeof(ssid));

    char page[2048];
    snprintf(page, sizeof(page), s_config_page_fmt, ssid);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, page);
    return ESP_OK;
}

/** Parse a single key=value pair out of a URL-encoded body. */
static void url_decode_value(const char *body, size_t body_len,
                              const char *key, char *out, size_t out_len)
{
    if (out_len == 0) return;
    out[0] = '\0';

    size_t klen = strlen(key);
    const char *p = body;
    const char *end = body + body_len;

    while (p < end) {
        /* find '=' */
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (!eq) break;

        /* find end of value (&) or body end */
        const char *amp = memchr(eq + 1, '&', (size_t)(end - eq - 1));
        const char *val_end = amp ? amp : end;

        if ((size_t)(eq - p) == klen && memcmp(p, key, klen) == 0) {
            /* Copy and percent-decode the value */
            size_t vi = 0;
            const char *v = eq + 1;
            while (v < val_end && vi + 1 < out_len) {
                if (*v == '+') {
                    out[vi++] = ' ';
                    v++;
                } else if (*v == '%' && v + 2 < val_end) {
                    char hex[3] = {v[1], v[2], '\0'};
                    out[vi++] = (char)strtol(hex, NULL, 16);
                    v += 3;
                } else {
                    out[vi++] = *v++;
                }
            }
            out[vi] = '\0';
            return;
        }

        p = amp ? amp + 1 : end;
    }
}

static esp_err_t handle_post_save(httpd_req_t *req)
{
    char body[256] = {0};
    int  received  = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    body[received] = '\0';

    char ssid[33] = {0};
    char pass[65] = {0};
    url_decode_value(body, (size_t)received, "ssid", ssid, sizeof(ssid));
    url_decode_value(body, (size_t)received, "pass", pass, sizeof(pass));

    esp_err_t err = nvs_write_str(NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_write_str(NVS_KEY_PASS, pass);
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS write failed: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "NVS error");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "WiFi credentials updated (ssid='%s')", ssid);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, s_saved_page);
    return ESP_OK;
}

static esp_err_t handle_post_reboot(httpd_req_t *req)
{
    static const char *msg =
        "<!DOCTYPE html><html><body><p>Rebooting…</p></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, msg);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static void start_http_server(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return;
    }

    httpd_uri_t uri_get = {
        .uri      = "/",
        .method   = HTTP_GET,
        .handler  = handle_get_root,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_get);

    httpd_uri_t uri_save = {
        .uri      = "/save",
        .method   = HTTP_POST,
        .handler  = handle_post_save,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_save);

    httpd_uri_t uri_reboot = {
        .uri      = "/reboot",
        .method   = HTTP_POST,
        .handler  = handle_post_reboot,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &uri_reboot);

    ESP_LOGI(TAG, "HTTP config server started");
}

/* -------------------------------------------------------------------------
 * Configuration helpers
 * ---------------------------------------------------------------------- */

static void push_cfg(const char *key, const char *value)
{
    char err_msg[96] = {0};
    if (ax25_cfg_set(key, value, err_msg, sizeof(err_msg)) != ESP_OK) {
        ESP_LOGE(TAG, "ax25_cfg_set('%s', '%s') failed: %s", key, value, err_msg);
    }
}

static void push_cfg_int(const char *key, int value)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", value);
    push_cfg(key, buf);
}

static void configure_from_kconfig_and_nvs(void)
{
    /* UART */
    push_cfg_int("uart.no",     CONFIG_BRIDGE_UART_NUM);
    push_cfg_int("uart.baud",   CONFIG_BRIDGE_UART_BAUD_RATE);
    push_cfg_int("uart.tx_pin", CONFIG_BRIDGE_UART_TX_PIN);
    push_cfg_int("uart.rx_pin", CONFIG_BRIDGE_UART_RX_PIN);

    /* TCP KISS server */
    push_cfg_int("net.kiss.port",      CONFIG_BRIDGE_TCP_PORT);
    push_cfg_int("net.kiss.max_conns", CONFIG_BRIDGE_MAX_TCP_CLIENTS);

    /* WiFi AP fallback */
    push_cfg("wifi.ap.ssid",     CONFIG_BRIDGE_WIFI_AP_SSID);
    push_cfg("wifi.ap.password", CONFIG_BRIDGE_WIFI_AP_PASSWORD);

    /* WiFi STA credentials from NVS */
    char ssid[33] = {0};
    char pass[65] = {0};
    nvs_read_str(NVS_KEY_SSID, ssid, sizeof(ssid));
    nvs_read_str(NVS_KEY_PASS, pass, sizeof(pass));
    push_cfg("wifi.sta.ssid",     ssid);
    push_cfg("wifi.sta.password", pass);
}

/* -------------------------------------------------------------------------
 * app_main
 * ---------------------------------------------------------------------- */

void app_main(void)
{
    /* NVS */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /* Event loop + netif (required by WiFi) */
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(esp_netif_init());

    /* ax25_cfg */
    ESP_ERROR_CHECK(ax25_cfg_init(NULL, 0));
    configure_from_kconfig_and_nvs();

    /* WiFi — STA if NVS has credentials, AP fallback otherwise */
    ESP_ERROR_CHECK(ax25_wifi_start(&s_wifi));

    /* HTTP config server (reachable on AP or STA interface) */
    start_http_server();

    /* Uplink UART KISS driver */
    ESP_ERROR_CHECK(bridge_kiss_uart_init(uart_on_rx_frame, NULL, &s_uart));

    /* TCP KISS server */
    ESP_ERROR_CHECK(bridge_kiss_tcp_server_init(tcp_on_connected,
                                                 tcp_on_disconnected,
                                                 tcp_on_rx_frame, NULL,
                                                 &s_tcp_srv));

    ESP_LOGI(TAG, "KISS bridge running");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(30000));

        uint32_t total    = heap_caps_get_total_size(MALLOC_CAP_8BIT);
        uint32_t free_now = esp_get_free_heap_size();
        uint32_t free_min = esp_get_minimum_free_heap_size();
        ESP_LOGI(TAG, "RAM: %lu used now, %lu peak used, %lu free of %lu total",
                 (unsigned long)(total - free_now),
                 (unsigned long)(total - free_min),
                 (unsigned long)free_now,
                 (unsigned long)total);
    }
}
