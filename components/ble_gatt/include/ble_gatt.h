#pragma once

#include "esp_err.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ble_gatt_start(void);
/* Returns ESP_OK once NimBLE is synced and connectable advertising is active. */
esp_err_t ble_gatt_wait_ready(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
