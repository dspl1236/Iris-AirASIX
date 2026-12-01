idf_component_register(
    SRCS "main.c" "util.c" "settings.c" "netlist.c" "wifi_mgr.c" "carside.c" "console.c" "usb_asix.c" "portal.c" "web.c"
    INCLUDE_DIRS "."
    EMBED_FILES "www/index.html"
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_driver_uart esp_driver_usb_serial_jtag lwip esp_timer esp_ringbuf esp_http_server esp_driver_gpio
)
