idf_component_register(SRCS "wifi_scan.c" "web_scan.c" "lan_wifi.c"
                       EMBED_FILES "index.html" "openwilo.png" "apple-touch-icon.png"
                                   "app-icon.png" "app.webmanifest" "wifi_setup.html"
                       PRIV_REQUIRES esp_driver_usb_serial_jtag esp_event esp_http_server esp_hw_support esp_netif esp_wifi lwip nvs_flash)
