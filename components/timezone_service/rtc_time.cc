#include "rtc_time.h"

#include <ctime>

#include "esp_check.h"
#include "esp_log.h"
#include "pcf85063.h"
#include "waveshare_board.h"

namespace rtc_time {
namespace {

constexpr const char* kTag = "RtcTime";

i2c_master_dev_handle_t s_device = nullptr;
bool s_initialized = false;

}  // namespace

esp_err_t Init()
{
    if (s_initialized) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = nullptr;
    ESP_RETURN_ON_ERROR(waveshare_board::EnsureSensorI2cBus(&bus), kTag, "no sensor I2C bus");
    ESP_RETURN_ON_ERROR(waveshare_board::AddPcf85063Device(bus, &s_device), kTag,
                        "pcf85063 add failed");
    if (!pcf85063::Probe(s_device)) {
        ESP_LOGW(kTag, "PCF85063 not responding; RTC unavailable");
        return ESP_ERR_NOT_FOUND;
    }
    (void)pcf85063::DisableClkout(s_device);
    s_initialized = true;
    ESP_LOGI(kTag, "PCF85063 ready");
    return ESP_OK;
}

bool IsReady()
{
    return s_initialized && s_device != nullptr;
}

esp_err_t ReadTime(std::tm* out_time)
{
    if (!IsReady() || out_time == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!pcf85063::GetTime(s_device, *out_time)) {
        return ESP_FAIL;
    }
    out_time->tm_isdst = -1;
    return ESP_OK;
}

esp_err_t WriteTime(const std::tm& time)
{
    if (!IsReady()) {
        return ESP_ERR_INVALID_STATE;
    }
    return pcf85063::SetTime(s_device, time) ? ESP_OK : ESP_FAIL;
}

}  // namespace rtc_time
