#include "shtc3_service.h"

#include <cstring>
#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "i2c_device.h"
#include "waveshare_board.h"

static const char* kTag = "SHTC3";
// SHTC3 I2C 7-bit address = 0x70
static constexpr uint8_t kShtc3Addr = 0x70;

class Shtc3Sensor : public I2cDevice {
public:
    explicit Shtc3Sensor(i2c_master_bus_handle_t bus)
        : I2cDevice(bus, kShtc3Addr, 400 * 1000) {}

    esp_err_t SendCmd(const uint8_t cmd[2]) { return WriteBytes(cmd, 2); }
    esp_err_t ReadRaw(uint8_t* buf, size_t len) { return ReadBytes(buf, len); }
};

static Shtc3Sensor* s_sensor = nullptr;

// SHTC3 commands (16-bit, MSB first)
static constexpr uint8_t kCmdWakeup[] = {0x35, 0x17};
static constexpr uint8_t kCmdSleep[] = {0xB0, 0x98};
static constexpr uint8_t kCmdReadRHFirst[] = {0x5C, 0x24};  // clock stretching disabled

static esp_err_t ReadRawData(Shtc3Sensor& dev, uint16_t* temp_raw, uint16_t* rh_raw)
{
    uint8_t buf[6] = {};
    esp_err_t err = dev.ReadRaw(buf, 6);
    if (err != ESP_OK) return err;

    *temp_raw = (static_cast<uint16_t>(buf[0]) << 8) | buf[1];
    *rh_raw = (static_cast<uint16_t>(buf[3]) << 8) | buf[4];
    return ESP_OK;
}

esp_err_t shtc3_init(void)
{
    if (s_sensor != nullptr) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = nullptr;
    ESP_RETURN_ON_ERROR(waveshare_board::EnsureSensorI2cBus(&bus), kTag,
                        "failed to get sensor i2c bus");

    auto* dev = new Shtc3Sensor(bus);
    if (dev == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    s_sensor = dev;

    // Wake up and wait for power-on
    esp_err_t err = dev->SendCmd(kCmdWakeup);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "wakeup failed: %s", esp_err_to_name(err));
        delete dev;
        s_sensor = nullptr;
        return err;
    }

    // SHTC3 takes 240 us to wake up after wake command
    vTaskDelay(pdMS_TO_TICKS(1));

    ESP_LOGI(kTag, "initialized on 0x%02x", kShtc3Addr);
    return ESP_OK;
}

esp_err_t shtc3_read_temperature_humidity(float* temperature_c, float* humidity_pct)
{
    if (s_sensor == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    *temperature_c = 0.0f;
    *humidity_pct = 0.0f;

    // Wake up if sleeping
    s_sensor->SendCmd(kCmdWakeup);
    vTaskDelay(pdMS_TO_TICKS(1));

    // Send "read RH first" trigger
    ESP_RETURN_ON_ERROR(s_sensor->SendCmd(kCmdReadRHFirst),
                        kTag, "read command failed");

    // Wait for measurement: datasheet max 12.1 ms for high precision
    vTaskDelay(pdMS_TO_TICKS(15));

    // Read 6 bytes
    uint16_t temp_raw = 0, rh_raw = 0;
    ESP_RETURN_ON_ERROR(ReadRawData(*s_sensor, &temp_raw, &rh_raw),
                        kTag, "read data failed");

    *temperature_c = -45.0f + 175.0f * static_cast<float>(temp_raw) / 65535.0f;
    *humidity_pct = 100.0f * static_cast<float>(rh_raw) / 65535.0f;

    // Put sensor back to sleep
    s_sensor->SendCmd(kCmdSleep);

    return ESP_OK;
}
