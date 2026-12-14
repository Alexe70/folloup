#include "app.h"

#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

// Entry point for the hardware-only bring-up tree.
//
// Everything below app_main is hardware plumbing: panel + e-paper driver, Wi-Fi and
// captive portal, buttons, PMIC/battery/RTC, IMU, audio codec and SD storage. Product
// logic (notes, AI agents, sync) is intentionally not present -- see NOTES.md.
extern "C" void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    app::Run();
}
