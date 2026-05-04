idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES bridge_kiss_tcp_server bridge_kiss_uart
             esp-ax25 esp_wifi esp_event esp_netif nvs_flash esp_http_server
)
