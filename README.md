# esp-kiss-bridge

A KISS bridge for ESP32 that connects multiple KISS-over-TCP clients to a single serial KISS uplink TNC.

Frames arriving from the UART uplink are forwarded to all connected TCP clients. Frames arriving from any TCP client are forwarded to the UART uplink. Clients do not exchange frames with each other.

Built on the [esp-ax25](https://github.com/n7get/esp-ax25) component library.

## Why not esp-tnc?

[esp-tnc](https://github.com/n7get/esp-tnc) is a full AX.25 TNC application that requires PSRAM. This app targets ESP32 modules **without PSRAM** (e.g. ESP32-C3 with 2 MB or 4 MB flash) by working entirely at the KISS frame level — no AX.25 decode/encode, no packet routing, minimal heap use.

## Configuration

All settings are in **menuconfig** under *KISS Bridge Configuration*.

| Parameter | Default | Description |
|---|---|---|
| `BRIDGE_WIFI_AP_SSID` | `ESP-KISS-BRIDGE` | SSID of the fallback access point started when no STA credentials are configured |
| `BRIDGE_WIFI_AP_PASSWORD` | *(empty)* | Password for the fallback AP; leave empty for an open AP |
| `BRIDGE_TCP_PORT` | `8100` | TCP port the KISS server listens on |
| `BRIDGE_MAX_TCP_CLIENTS` | `8` | Maximum simultaneous TCP KISS clients |
| `BRIDGE_UART_NUM` | `1` | UART peripheral number (0–2) used for the uplink TNC |
| `BRIDGE_UART_BAUD_RATE` | `9600` | Baud rate for the uplink TNC serial link |
| `BRIDGE_UART_TX_PIN` | `6` | GPIO wired to the TNC's RXD line (ESP transmit) |
| `BRIDGE_UART_RX_PIN` | `7` | GPIO wired to the TNC's TXD line (ESP receive) |

WiFi station credentials (SSID and password) are **not** set in menuconfig. Configure them at runtime via the built-in HTTP config page (see below).

## WiFi setup

WiFi station credentials are stored in NVS (non-volatile storage) and configured at runtime through a built-in web page. They are not set in `menuconfig`.

### First boot / no credentials saved

When no STA credentials are present the device starts a **softAP** with the SSID set by `BRIDGE_WIFI_AP_SSID` (default `ESP-KISS-BRIDGE`). If `BRIDGE_WIFI_AP_PASSWORD` is left empty the AP is open.

1. On your phone or laptop, open WiFi settings and join **ESP-KISS-BRIDGE** (or your custom AP SSID).
2. Open a browser and navigate to **http://192.168.4.1/**
3. Enter your home/shack WiFi SSID and password in the form and press **Save**.
4. Press **Reboot** on the confirmation page.

The device will reboot and attempt to connect to your network as a station.

### Changing credentials after STA is connected

The config page remains accessible while the device is connected to your network. Find the device's IP address (check your router's DHCP table or watch the serial monitor at boot) and open **http://\<device-ip\>/** in a browser. Follow the same Save → Reboot steps above.

### Reverting to AP mode

Clear the saved credentials by flashing or erasing NVS, or by submitting the config form with a blank SSID. On next reboot the device will return to AP mode.

## Building

```sh
idf.py set-target esp32c3
idf.py menuconfig        # set UART pins and any other options
idf.py build flash monitor
```

## Dependencies

- [esp-idf](https://github.com/espressif/esp-idf) ≥ 5.0
- [esp-ax25](https://github.com/n7get/esp-ax25) — fetched automatically via `idf_component.yml`
