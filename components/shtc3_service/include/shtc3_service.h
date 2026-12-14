#ifndef SHTC3_SERVICE_H
#define SHTC3_SERVICE_H

#include <cstdint>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t shtc3_init(void);
esp_err_t shtc3_read_temperature_humidity(float* temperature_c, float* humidity_pct);

#ifdef __cplusplus
}
#endif

#endif // SHTC3_SERVICE_H
