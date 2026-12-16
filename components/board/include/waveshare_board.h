#ifndef WAVESHARE_BOARD_H_
#define WAVESHARE_BOARD_H_

#include <cstdint>

#include "audio_codec.h"
#include "axp2101.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_err.h"

namespace waveshare_board {

// Waveshare power is managed entirely by the AXP2101 PMIC on the shared I2C bus:
// EnablePowerHold() brings up its rails/charger, and GetPmic() exposes it for
// battery/charge/VBUS telemetry and software power-off.
esp_err_t EnablePowerHold();
Axp2101* GetPmic();

esp_err_t EnsureSensorI2cBus(i2c_master_bus_handle_t* out_bus);
esp_err_t CreateSensorI2cBus(i2c_master_bus_handle_t* out_bus);
esp_err_t AddPcf85063Device(i2c_master_bus_handle_t bus,
                           i2c_master_dev_handle_t* out_device);

}  // namespace waveshare_board

#endif  // WAVESHARE_BOARD_H_
