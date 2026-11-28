idf_component_register(
    SRCS "main.c" "util.c" "settings.c" "netlist.c" "wifi_mgr.c" "carside.c" "console.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash esp_driver_uart lwip esp_timer
)
