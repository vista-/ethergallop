#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Placeholder pins -- swap for whatever GPIOs actually route to the
// SFP cage's two-wire interface (usually labeled MOD_DEF1/SCL and
// MOD_DEF2/SDA on the cage) on your board. These numbers have no
// significance beyond "not already used elsewhere in this project".
#define SFP_DOM_I2C_SDA_GPIO_PLACEHOLDER 21
#define SFP_DOM_I2C_SCL_GPIO_PLACEHOLDER 22

#pragma pack(push, 1)
typedef struct {
    uint32_t uptime_s;
    bool present;         // A0h address ACK'd -- a module is plugged in and responding
    bool ddm_supported;   // Diagnostic Monitoring Type bit 6 (SFP_DIAG_MON_DDM_IMPLEMENTED)
    uint8_t identifier;   // SFF-8024 Table 4-1 (0x03 = SFP/SFP+/SFP28)
    uint8_t connector;    // SFF-8024 Table 4-3
    char vendor_name[17]; // NUL-terminated, trailing spaces trimmed
    char vendor_pn[17];
    char vendor_sn[17];
    float temperature_c;  // fields below are 0 / not meaningful when ddm_supported is false
    float vcc_volts;
    float tx_bias_ma;
    float tx_power_dbm;
    float rx_power_dbm;
} sfp_dom_report_t;
#pragma pack(pop)

const sfp_dom_report_t *sfp_dom_get_report(void);

/**
 * Initializes the I2C bus to the SFP cage and registers an on-demand
 * "sfp" diag_cmd (see diag_cmd.h) that reads both SFF-8472 EEPROM
 * pages (A0h identification + A2h diagnostic monitoring) and logs +
 * publishes a report via sfp_dom_get_report().
 *
 * Doesn't run automatically -- there's no link/IP event in this
 * codebase that corresponds to "a module was hot-plugged", so this
 * is trigger-only: call sfp_dom_query() directly, or `run sfp` over
 * the console (see diag_console.h).
 *
 * sda_gpio/scl_gpio are genuinely placeholders (see the
 * SFP_DOM_I2C_*_GPIO_PLACEHOLDER defines above) -- update them to
 * whatever pins actually reach the SFP cage before this reports
 * anything real; until then, expect "present: no" from every query.
 */
esp_err_t sfp_dom_start(int sda_gpio, int scl_gpio);

/** Runs one query immediately -- also what the "sfp" diag_cmd calls. */
void sfp_dom_query(void);

#ifdef __cplusplus
}
#endif
