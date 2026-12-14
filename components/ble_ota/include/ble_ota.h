#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "host/ble_gatt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initialize the OTA worker before registering ble_ota_gatt_service() with
 * ble_gatts_count_cfg() / ble_gatts_add_svcs(). Does not start a NimBLE host. */
esp_err_t ble_ota_init(void);
const struct ble_gatt_svc_def *ble_ota_gatt_service(void);
void ble_ota_on_disconnect(uint16_t conn_handle);
void ble_ota_on_subscribe(uint16_t conn_handle, uint16_t attr_handle,
                          bool notify_enabled);

#ifdef __cplusplus
}
#endif
