#ifndef RTC_TIME_H_
#define RTC_TIME_H_

#include <ctime>

#include "esp_err.h"

// Thin wrapper over the PCF85063 real-time clock on the shared sensor I2C bus.
// Kept separate from power_service so clock consumers (timezone/SNTP) do not pull
// in the whole PMIC + battery stack.
namespace rtc_time {

esp_err_t Init();
bool IsReady();

esp_err_t ReadTime(std::tm* out_time);
esp_err_t WriteTime(const std::tm& time);

}  // namespace rtc_time

#endif  // RTC_TIME_H_
