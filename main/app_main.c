#include "board_eth_init.h"
#include "connect.h"
#include "lldp.h"
#include "ptp_probe.h"
#include "netdiag.h"
#include "route_probe.h"
#include "sfp_dom.h"
#include "diag_console.h"
#include "esp_log.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "ble_gatt.h"
#include "esp_partition.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include <stdbool.h>
#endif

#if CONFIG_IDF_TARGET_ESP32S3
#define OTA_VERIFY_TIMEOUT_MS 60000
static bool s_ota_pending_verify;
static bool s_seed_initial_ota_slot;
static int64_t s_startup_started_us;
#endif

static void startup_check(esp_err_t err)
{
    if (err == ESP_OK) return;
#if CONFIG_IDF_TARGET_ESP32S3
    if (s_ota_pending_verify) {
        ESP_LOGE("app_main", "Startup failed during OTA verification: %s; rolling back",
                 esp_err_to_name(err));
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
#endif
    ESP_ERROR_CHECK(err);
}

#if CONFIG_IDF_TARGET_ESP32S3
static uint32_t startup_time_left_ms(void)
{
    int64_t elapsed_ms = (esp_timer_get_time() - s_startup_started_us) / 1000;
    return elapsed_ms >= OTA_VERIFY_TIMEOUT_MS ? 0 : OTA_VERIFY_TIMEOUT_MS - elapsed_ms;
}
#endif

void app_main(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    s_startup_started_us = esp_timer_get_time();
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    esp_err_t state_err = running ? esp_ota_get_state_partition(running, &state) : ESP_FAIL;
    bool running_ota_slot = running && running->type == ESP_PARTITION_TYPE_APP &&
        running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_0 &&
        running->subtype <= ESP_PARTITION_SUBTYPE_APP_OTA_15;
    if (running_ota_slot && state_err != ESP_OK && state_err != ESP_ERR_NOT_FOUND)
        startup_check(state_err);
    s_ota_pending_verify = state_err == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY;
    s_seed_initial_ota_slot = running_ota_slot && state_err == ESP_ERR_NOT_FOUND;
#endif
    esp_eth_handle_t eth_handle = board_eth_init();

    startup_check(connect_start(eth_handle));

#if !CONFIG_IDF_TARGET_ESP32S3
    // LLDP is link-layer only -- it starts right away rather than
    // waiting for an IP lease.
    startup_check(lldp_start(eth_handle));
#endif

    // On-demand PTP presence check -- waits for GOT_IP itself (see
    // ptp_probe.h). W5500 has no IEEE 1588 hardware timestamp engine,
    // so the software clock backend is mandatory on S3, not a choice.
#if CONFIG_IDF_TARGET_ESP32S3
    ptp_probe_start(true);
#else
    ptp_probe_start(false);
#endif

    // Event-driven: runs its first pass once GOT_IP fires, and again
    // on every subsequent lease after a link flap. Doesn't block.
    startup_check(netdiag_start());
    startup_check(route_probe_start());

#if CONFIG_IDF_TARGET_ESP32S3
    // Load identity after its report sources are ready and before LLDP's first frame.
    startup_check(ble_gatt_start());
    startup_check(lldp_start(eth_handle));
#endif

    // On-demand SFP DOM/DDM query -- no auto-trigger (see sfp_dom.h),
    // only reachable via `run sfp`. GPIOs are placeholders: update
    // SFP_DOM_I2C_*_GPIO_PLACEHOLDER in sfp_dom.h for your board's
    // actual SFP cage wiring.

    //ESP_ERROR_CHECK(sfp_dom_start(SFP_DOM_I2C_SDA_GPIO_PLACEHOLDER, SFP_DOM_I2C_SCL_GPIO_PLACEHOLDER));

    // UART console: "list" shows registered on-demand diagnostics
    // and capture controls; "run <name>" fires one manually. BLE
    // requests use the GATT Command characteristic.
    startup_check(diag_console_start());

#if CONFIG_IDF_TARGET_ESP32S3
    if (s_ota_pending_verify) {
        startup_check(ble_gatt_wait_ready(startup_time_left_ms()));
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err != ESP_OK) startup_check(err);
        ESP_LOGI("app_main", "OTA application marked valid");
    } else if (s_seed_initial_ota_slot) {
        // Establish a confirmed OTA baseline after serial flashing into blank otadata.
        startup_check(esp_ota_set_boot_partition(esp_ota_get_running_partition()));
        ESP_LOGI("app_main", "Initializing OTA baseline; rebooting for first-boot validation");
        esp_restart();
    }
#endif
}
