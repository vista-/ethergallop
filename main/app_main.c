#include "board_eth_init.h"
#include "connect.h"
#include "lldp.h"
#include "rfc2544.h"
#include "ptp_probe.h"
#include "netdiag.h"
#include "route_probe.h"
#include "sfp_dom.h"
#include "display_ui.h"
#include "diag_console.h"
#if CONFIG_IDF_TARGET_ESP32S3
#include "ble_gatt.h"
#endif

void app_main(void)
{
    esp_eth_handle_t eth_handle = board_eth_init();

    ESP_ERROR_CHECK(connect_start(eth_handle));

    // LLDP and RFC2544 are link-layer only -- neither waits for or
    // needs IP, so both start right away rather than after a lease
    // is obtained.
    ESP_ERROR_CHECK(lldp_start(eth_handle));
    rfc2544_start(eth_handle);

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
    ESP_ERROR_CHECK(netdiag_start());
    ESP_ERROR_CHECK(route_probe_start());

#if CONFIG_IDF_TARGET_ESP32S3
    ESP_ERROR_CHECK(ble_gatt_start());
#endif

    // On-demand SFP DOM/DDM query -- no auto-trigger (see sfp_dom.h),
    // only reachable via `run sfp`. GPIOs are placeholders: update
    // SFP_DOM_I2C_*_GPIO_PLACEHOLDER in sfp_dom.h for your board's
    // actual SFP cage wiring.

    //ESP_ERROR_CHECK(sfp_dom_start(SFP_DOM_I2C_SDA_GPIO_PLACEHOLDER, SFP_DOM_I2C_SCL_GPIO_PLACEHOLDER));

    // Optional touchscreen UI -- only call this on boards that
    // actually have the ILI9341/FT6336G display fitted; pins are
    // placeholders, see display_ui.h.
    //ESP_ERROR_CHECK(display_ui_start());

    // UART console: "list" shows every diag_cmd-registered on-demand
    // diagnostic (rfc2544/ptp/netdiag/sfp all register themselves
    // above), "run <name>" fires one manually regardless of whether
    // its automatic link/IP-triggered run already happened. BLE
    // requests use the GATT Command characteristic.
    ESP_ERROR_CHECK(diag_console_start());
}