#include "nvs_flash.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "util.h"
#include "settings.h"
#include "netlist.h"
#include "wifi_mgr.h"
#include "console.h"
#include "carside.h"
#include "web.h"

void app_main(void)
{
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        r = nvs_flash_init();
    }
    ESP_ERROR_CHECK(r);

    util_init();
    settings_load();
    netlist_load();
    console_early_init(!carside_uses_usb());

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_LOGI("iris", "Iris-AirASIX %s starting", IRIS_VERSION);
    wifi_mgr_start();
    console_start();
    web_start();
}
