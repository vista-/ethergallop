#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/def.h" // ntohs -- same big-endian-field convention as the rest of net_headers
#include "driver/i2c_master.h"
#include "diag_cmd.h"
#include "sfp8472_proto.h"
#include "sfp_dom.h"

static const char *TAG = "sfp_dom";

#define SFP_I2C_PORT       I2C_NUM_0
#define SFP_I2C_CLK_HZ     100000 // SFF-8472 allows up to 400kHz; 100kHz is a conservative default
#define SFP_I2C_TIMEOUT_MS 100

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev_id;  // A0h -- identification
static i2c_master_dev_handle_t s_dev_dom; // A2h -- diagnostic monitoring
static sfp_dom_report_t s_report;

const sfp_dom_report_t *sfp_dom_get_report(void)
{
    return &s_report;
}

static esp_err_t read_eeprom(i2c_master_dev_handle_t dev, uint8_t offset, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(dev, &offset, 1, buf, len, pdMS_TO_TICKS(SFP_I2C_TIMEOUT_MS));
}

/* Trims trailing spaces (SFF-8472 pads ASCII fields with 0x20) and
 * NUL-terminates -- src is not itself NUL-terminated on the wire. */
static void copy_trimmed(char *dst, const char *src, size_t field_len, size_t dst_size)
{
    size_t n = field_len < dst_size - 1 ? field_len : dst_size - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    while (n > 0 && dst[n - 1] == ' ') dst[--n] = '\0';
}

static const char *identifier_str(uint8_t id)
{
    return id == SFP_IDENTIFIER_SFP ? "SFP/SFP+/SFP28" : "unknown/unsupported";
}

static float mw_to_dbm(float mw)
{
    // Floor rather than -inf for a 0 reading (no light detected) --
    // simpler to log/consume than relying on printf's inf handling,
    // and well below any real SFP's rated receive sensitivity anyway.
    return mw > 0.00001f ? 10.0f * log10f(mw) : -40.0f;
}

void sfp_dom_query(void)
{
    sfp_dom_report_t report = { .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000) };

    sfp_id_t id;
    esp_err_t err = read_eeprom(s_dev_id, 0, (uint8_t *)&id, sizeof(id));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "No response at 0x%02x (A0h) -- no module present, or the SDA/SCL GPIO "
                      "placeholders haven't been updated for your board: %s",
                 SFP_I2C_ADDR_ID, esp_err_to_name(err));
        s_report = report;
        return;
    }

    report.present = true;
    report.identifier = id.identifier;
    report.connector = id.connector;
    report.ddm_supported = (id.diag_monitoring_type & SFP_DIAG_MON_DDM_IMPLEMENTED) != 0;
    copy_trimmed(report.vendor_name, id.vendor_name, sizeof(id.vendor_name), sizeof(report.vendor_name));
    copy_trimmed(report.vendor_pn, id.vendor_pn, sizeof(id.vendor_pn), sizeof(report.vendor_pn));
    copy_trimmed(report.vendor_sn, id.vendor_sn, sizeof(id.vendor_sn), sizeof(report.vendor_sn));

    ESP_LOGI(TAG, "SFP present: identifier=0x%02x (%s) connector=0x%02x DDM=%s",
             report.identifier, identifier_str(report.identifier), report.connector,
             report.ddm_supported ? "yes" : "no");
    ESP_LOGI(TAG, "  vendor: \"%s\"  pn: \"%s\"  sn: \"%s\"",
             report.vendor_name, report.vendor_pn, report.vendor_sn);

    if (report.ddm_supported) {
        sfp_dom_realtime_t dom;
        err = read_eeprom(s_dev_dom, 96, (uint8_t *)&dom, sizeof(dom));
        if (err == ESP_OK) {
            report.temperature_c = (int16_t)ntohs((uint16_t)dom.temperature) / 256.0f;
            report.vcc_volts = ntohs(dom.vcc) * 0.0001f;
            report.tx_bias_ma = ntohs(dom.tx_bias) * 0.002f;

            // 0.1uW units -> mW -> dBm. Assumes internal calibration
            // (SFP_DIAG_MON_INTERNALLY_CAL) -- check
            // id.diag_monitoring_type if you need to handle
            // externally-calibrated modules; those need the
            // module's own calibration constants (A2h offsets
            // 56-91) applied to the raw ADC readings first, which
            // isn't done here.
            report.tx_power_dbm = mw_to_dbm(ntohs(dom.tx_power) * 0.0001f);
            report.rx_power_dbm = mw_to_dbm(ntohs(dom.rx_power) * 0.0001f);

            ESP_LOGI(TAG, "  temp=%.1fC vcc=%.2fV tx_bias=%.2fmA tx_power=%.2fdBm rx_power=%.2fdBm",
                     report.temperature_c, report.vcc_volts, report.tx_bias_ma,
                     report.tx_power_dbm, report.rx_power_dbm);
        } else {
            ESP_LOGW(TAG, "DDM read failed at 0x%02x (A2h): %s", SFP_I2C_ADDR_DOM, esp_err_to_name(err));
        }
    } else {
        ESP_LOGI(TAG, "  module doesn't support DDM (diagnostic_monitoring_type=0x%02x) -- "
                      "no TX/RX levels available", id.diag_monitoring_type);
    }

    s_report = report;
}

static void cmd_trigger(void *ctx)
{
    sfp_dom_query();
}

esp_err_t sfp_dom_start(int sda_gpio, int scl_gpio)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = SFP_I2C_PORT,
        .sda_io_num = sda_gpio,
        .scl_io_num = scl_gpio,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true, // SFP cages/host boards usually have their own pull-ups too; harmless either way
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) return err;

    i2c_device_config_t dev_cfg_id = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SFP_I2C_ADDR_ID,
        .scl_speed_hz = SFP_I2C_CLK_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg_id, &s_dev_id);
    if (err != ESP_OK) return err;

    i2c_device_config_t dev_cfg_dom = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = SFP_I2C_ADDR_DOM,
        .scl_speed_hz = SFP_I2C_CLK_HZ,
    };
    err = i2c_master_bus_add_device(s_bus, &dev_cfg_dom, &s_dev_dom);
    if (err != ESP_OK) return err;

    diag_cmd_register("sfp", "Query SFP DOM/DDM (vendor, type, TX/RX levels)", cmd_trigger, NULL);
    ESP_LOGI(TAG, "SFP DOM ready on I2C%d (SDA=%d SCL=%d -- PLACEHOLDER GPIOs, update for your board)",
             SFP_I2C_PORT, sda_gpio, scl_gpio);
    return ESP_OK;
}
