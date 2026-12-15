#include "esp_log_level.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "esp_mac.h"
#include "board_profile.h"
#include "ble_gatt.h"
#include "ble_ota.h"
#include "capture.h"
#include "connect.h"
#include "diag_cmd.h"
#include "lldp.h"
#include "netdiag.h"
#include "route_probe.h"
#include "ptp_probe.h"
#include "cJSON.h"
#include "esp_log.h"
#include "ethergallop_version.h"
#include "nvs_flash.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_store.h"
#include "host/ble_uuid.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "os/os_mbuf.h"

#define REPORT_JSON_MAX 24576
#define COMMAND_MAX 264
#define CHUNK_HEADER_SIZE 12
#define CONTROL_REQUEST_SIZE 6
#define BLE_SHARED_PASSKEY 123456
#define DEVICE_NAME_MAX 31
#define CAPTURE_FRAGMENT_HEADER_SIZE 16
#define CAPTURE_BATCH_MAX 1024
#define CAPTURE_COLLECTION_MS 20
#define CAPTURE_STATUS_SIZE 32
/* Reserve room for NimBLE call depth and interrupt headroom while streaming. */
#define CAPTURE_TASK_STACK_SIZE 8192

void ble_store_config_init(void);

static const char *TAG = "ble_gatt";
static const ble_uuid128_t s_service_uuid =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_report_uuid =
    BLE_UUID128_INIT(0x02, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_command_uuid =
    BLE_UUID128_INIT(0x03, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_control_uuid =
    BLE_UUID128_INIT(0x04, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_capture_status_uuid =
    BLE_UUID128_INIT(0x05, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_capture_stream_uuid =
    BLE_UUID128_INIT(0x06, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);

static bool valid_device_name(const char *name, size_t len);

typedef enum {
    BLE_EVENT_LINK_UP,
    BLE_EVENT_LINK_DOWN,
    BLE_EVENT_IP_LOST,
    BLE_EVENT_GOT_IP,
    BLE_EVENT_NETDIAG,
    BLE_EVENT_LLDP,
    BLE_EVENT_ROUTE_PROBE,
    BLE_EVENT_PTP,
    BLE_EVENT_REFRESH,
    BLE_EVENT_CHUNK,
    BLE_EVENT_REAUTH,
} ble_event_type_t;

typedef struct {
    ble_event_type_t type;
    uint32_t revision;
    uint16_t index;
    uint16_t conn_handle;
} ble_event_t;

static QueueHandle_t s_event_queue;
static SemaphoreHandle_t s_advertising_ready;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_authenticated_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_report_value_handle;
static uint16_t s_capture_status_value_handle;
static uint16_t s_capture_stream_value_handle;
static bool s_subscribed;
static bool s_authenticated;
static bool s_capture_subscribed;
static uint16_t s_capture_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint32_t s_capture_batch_sequence;
static uint32_t s_capture_worker_session;
static uint32_t s_connection_generation;
static portMUX_TYPE s_capture_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_ble_state_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_report_mutex;
static char s_report_json[REPORT_JSON_MAX];
static char s_report_data[REPORT_JSON_MAX];
static char s_previous_data[REPORT_JSON_MAX];
static size_t s_report_len;
static uint32_t s_revision;
static portMUX_TYPE s_ptp_callback_mux = portMUX_INITIALIZER_UNLOCKED;
static TickType_t s_ptp_last_update_tick;
static ptp_probe_state_t s_ptp_last_state;
static bool s_ptp_have_state;
static char s_device_name[DEVICE_NAME_MAX + 1];
static uint32_t s_passkey = BLE_SHARED_PASSKEY;

static esp_err_t load_identity(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    size_t len = sizeof(s_device_name);
    err = nvs_get_str(nvs, "name", s_device_name, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH ||
        (err == ESP_OK && !valid_device_name(s_device_name, strlen(s_device_name)))) {
        uint8_t mac[6];
        err = esp_read_mac(mac, ESP_MAC_ETH);
        if (err == ESP_OK) {
            snprintf(s_device_name, sizeof(s_device_name), "EtherGallop-%02x%02x%02x",
                     mac[3], mac[4], mac[5]);
            err = nvs_set_str(nvs, "name", s_device_name);
        }
    }
    if (err == ESP_OK) {
        uint32_t pin = BLE_SHARED_PASSKEY;
        esp_err_t pin_err = nvs_get_u32(nvs, "pin", &pin);
        if (pin_err != ESP_OK && pin_err != ESP_ERR_NVS_NOT_FOUND) err = pin_err;
        else if (pin <= 999999) s_passkey = pin;
        else err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static bool valid_device_name(const char *name, size_t len)
{
    if (!len || len > DEVICE_NAME_MAX) return false;
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f) return false;
        size_t n = c < 0x80 ? 1 : (c >= 0xc2 && c <= 0xdf ? 2 :
                                   c >= 0xe0 && c <= 0xef ? 3 :
                                   c >= 0xf0 && c <= 0xf4 ? 4 : 0);
        if (!n || i + n > len) return false;
        for (size_t j = 1; j < n; ++j)
            if (((unsigned char)name[i + j] & 0xc0) != 0x80) return false;
        if (n == 2 && c == 0xc2 && (unsigned char)name[i + 1] <= 0x9f) return false;
        if (n == 3 && c == 0xe0 && (unsigned char)name[i + 1] < 0xa0) return false;
        if (n == 3 && c == 0xed && (unsigned char)name[i + 1] >= 0xa0) return false;
        if (n == 4 && c == 0xf0 && (unsigned char)name[i + 1] < 0x90) return false;
        if (n == 4 && c == 0xf4 && (unsigned char)name[i + 1] >= 0x90) return false;
        i += n;
    }
    return true;
}

static size_t advertised_name_length(const char *name)
{
    size_t len = strlen(name);
    if (len <= 29) return len;
    len = 29;
    while (len && ((unsigned char)name[len] & 0xc0) == 0x80) --len;
    return len;
}

static int report_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg);
static int command_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg);
static int control_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg);
static int capture_status_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg);
static int capture_stream_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg);
static void put_u16_le(uint8_t *dst, uint16_t value);
static void put_u32_le(uint8_t *dst, uint32_t value);

static const struct ble_gatt_chr_def s_characteristics[] = {
    {
        .uuid = &s_report_uuid.u,
        .access_cb = report_access,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                 BLE_GATT_CHR_F_READ_AUTHEN | BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_report_value_handle,
    },
    {
        .uuid = &s_command_uuid.u,
        .access_cb = command_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                 BLE_GATT_CHR_F_WRITE_AUTHEN,
    },
    {
        .uuid = &s_control_uuid.u,
        .access_cb = control_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                 BLE_GATT_CHR_F_WRITE_AUTHEN,
    },
    {
        .uuid = &s_capture_status_uuid.u,
        .access_cb = capture_status_access,
        .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                 BLE_GATT_CHR_F_READ_AUTHEN,
        .val_handle = &s_capture_status_value_handle,
    },
    {
        .uuid = &s_capture_stream_uuid.u,
        .access_cb = capture_stream_access,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_capture_stream_value_handle,
    },
    {0},
};

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_service_uuid.u,
        .characteristics = s_characteristics,
    },
    {0},
};

static bool add_number(cJSON *object, const char *key, double value)
{
    return cJSON_AddNumberToObject(object, key, value) != NULL;
}

static bool add_bool(cJSON *object, const char *key, bool value)
{
    return cJSON_AddBoolToObject(object, key, value) != NULL;
}

static bool add_string(cJSON *object, const char *key, const char *value)
{
    return cJSON_AddStringToObject(object, key, value) != NULL;
}

static bool add_ptp(cJSON *parent, const ptp_probe_report_t *report)
{
    static const char *const states[] = {
        "listening", "masterObserved", "syncSeen", "estimating", "stale", "error"
    };
    char local_id[17], master_id[17], gm_id[17];
    for (size_t i = 0; i < 8; i++) {
        snprintf(local_id + i * 2, 3, "%02x", report->local_id[i]);
        snprintf(master_id + i * 2, 3, "%02x", report->master_id[i]);
        snprintf(gm_id + i * 2, 3, "%02x", report->gm_id[i]);
    }
    local_id[16] = master_id[16] = gm_id[16] = '\0';
    char ptp_time_ns[24];
    snprintf(ptp_time_ns, sizeof(ptp_time_ns), "%" PRId64, report->local_ptp_time_ns);
    char timestamp_mode[sizeof(report->timestamp_mode) + 1];
    memcpy(timestamp_mode, report->timestamp_mode, sizeof(report->timestamp_mode));
    timestamp_mode[sizeof(report->timestamp_mode)] = '\0';

    cJSON *object = cJSON_CreateObject();
    if (!object) return false;
    bool ok = add_string(object, "state", (unsigned)report->state < sizeof(states) / sizeof(states[0]) ?
                                             states[report->state] : "error") &&
              add_number(object, "statusCode", report->status_code) &&
              add_bool(object, "detected", report->ptp_detected) &&
              add_bool(object, "sampleValid", report->sample_valid) &&
              add_bool(object, "offsetValid", report->offset_valid) &&
              add_bool(object, "delayValid", report->delay_valid) &&
              add_bool(object, "rateValid", report->rate_valid) &&
              add_bool(object, "ptpTimeValid", report->ptp_time_valid) &&
              add_string(object, "localId", local_id) &&
              (report->master_valid ? add_string(object, "masterId", master_id) :
                                      cJSON_AddNullToObject(object, "masterId") != NULL) &&
              (report->gm_valid ? add_string(object, "gmId", gm_id) :
                                  cJSON_AddNullToObject(object, "gmId") != NULL) &&
              add_bool(object, "masterValid", report->master_valid) &&
              add_bool(object, "gmValid", report->gm_valid) &&
              add_bool(object, "observedBest", report->observed_best) &&
              add_number(object, "masterPortNumber", report->master_port_number) &&
              add_number(object, "domain", report->domain) &&
              add_number(object, "transportSpecific", report->transport_specific) &&
              add_string(object, "profile", report->transport_specific == 0 ? "default" : "unsupported") &&
              add_number(object, "lastRxAgeMs", report->last_rx_age_ms) &&
              (report->offset_valid ? add_number(object, "offsetNs", (double)report->offset_ns) :
                                      cJSON_AddNullToObject(object, "offsetNs") != NULL) &&
              (report->delay_valid ? add_number(object, "pathDelayNs", (double)report->path_delay_ns) :
                                     cJSON_AddNullToObject(object, "pathDelayNs") != NULL) &&
              (report->rate_valid ? add_number(object, "ratePpb", report->rate_ppb) :
                                    cJSON_AddNullToObject(object, "ratePpb") != NULL) &&
              (report->ptp_time_valid ? add_string(object, "localPtpTimeNs", ptp_time_ns) :
                                        cJSON_AddNullToObject(object, "localPtpTimeNs") != NULL) &&
              add_number(object, "syncCount", report->sync_count) &&
              add_number(object, "followUpCount", report->follow_up_count) &&
              add_number(object, "delayReqCount", report->delay_req_count) &&
              add_number(object, "delayRespCount", report->delay_resp_count) &&
              add_number(object, "announceCount", report->announce_count) &&
              add_string(object, "timestampMode", timestamp_mode);
    ok = ok && add_bool(object, "announceValid", report->announce_valid);
    if (ok && report->announce_valid) {
        cJSON *announce = cJSON_CreateObject();
        if (!announce) ok = false;
        if (ok) ok = add_number(announce, "priority1", report->priority1) &&
                     add_number(announce, "priority2", report->priority2) &&
                     add_number(announce, "clockClass", report->clock_class) &&
                     add_number(announce, "clockAccuracy", report->clock_accuracy) &&
                     add_number(announce, "offsetScaledLogVariance", report->offset_scaled_log_variance) &&
                     add_number(announce, "stepsRemoved", report->steps_removed) &&
                     add_number(announce, "utcOffset", report->utc_offset) &&
                     add_bool(announce, "timeTraceable", report->time_traceable) &&
                     add_bool(announce, "frequencyTraceable", report->frequency_traceable) &&
                     add_bool(announce, "ptpTimescale", report->ptp_timescale);
        if (ok && cJSON_AddItemToObject(object, "announce", announce)) announce = NULL;
        else ok = false;
        cJSON_Delete(announce);
    } else if (ok) {
        ok = cJSON_AddNullToObject(object, "announce") != NULL;
    }
    if (ok && cJSON_AddItemToObject(parent, "ptp", object)) object = NULL;
    else ok = false;
    cJSON_Delete(object);
    return ok;
}

static bool add_ping(cJSON *parent, const char *key, const netdiag_ping_result_t *result)
{
    cJSON *object = cJSON_CreateObject();
    if (!object) return false;
    if (!add_bool(object, "ran", result->ran) ||
        !add_number(object, "sent", result->sent) ||
        !add_number(object, "received", result->received) ||
        !add_number(object, "lossPct", result->loss_pct) ||
        !add_number(object, "rttMinMs", result->rtt_min_ms) ||
        !add_number(object, "rttAvgMs", result->rtt_avg_ms) ||
        !add_number(object, "rttMaxMs", result->rtt_max_ms) ||
        !add_number(object, "jitterMs", result->jitter_ms) ||
        !cJSON_AddItemToObject(parent, key, object)) {
        cJSON_Delete(object);
        return false;
    }
    return true;
}

static bool add_dhcp(cJSON *parent, const connect_dhcp_detail_t *dhcp)
{
    cJSON *object = cJSON_CreateObject();
    cJSON *options = cJSON_CreateArray();
    if (!object || !options) {
        cJSON_Delete(object);
        cJSON_Delete(options);
        return false;
    }

    bool ok = add_bool(object, "valid", dhcp->valid) &&
              add_string(object, "ip", dhcp->ip) &&
              add_string(object, "gateway", dhcp->gateway) &&
              add_string(object, "netmask", dhcp->netmask) &&
              add_string(object, "dnsMain", dhcp->dns_main) &&
              add_string(object, "dnsBackup", dhcp->dns_backup) &&
              add_number(object, "leaseTimeS", dhcp->lease_time_s) &&
              add_number(object, "renewTimeS", dhcp->renew_time_s) &&
              add_number(object, "rebindTimeS", dhcp->rebind_time_s) &&
              add_bool(object, "capportOptionPresent", dhcp->capport_option_present) &&
              add_bool(object, "capportOptionCaptive", dhcp->capport_option_captive);
    uint8_t option_count = dhcp->num_raw_options < CONNECT_DHCP_MAX_OPTIONS ?
                           dhcp->num_raw_options : CONNECT_DHCP_MAX_OPTIONS;
    for (uint8_t i = 0; ok && i < option_count; i++) {
        const connect_dhcp_raw_option_t *raw = &dhcp->raw_options[i];
        size_t copied = raw->len < sizeof(raw->value) ? raw->len : sizeof(raw->value);
        char hex[CONNECT_DHCP_MAX_OPT_VALUE * 2 + 1];
        for (size_t j = 0; j < copied; j++) {
            snprintf(hex + j * 2, sizeof(hex) - j * 2, "%02x", raw->value[j]);
        }
        hex[copied * 2] = '\0';

        cJSON *option = cJSON_CreateObject();
        if (!option) {
            ok = false;
            break;
        }
        if (!add_number(option, "code", raw->code) ||
            !add_number(option, "originalLength", raw->len) ||
            !add_bool(option, "truncated", raw->len > sizeof(raw->value)) ||
            !add_string(option, "valueHex", hex) ||
            !cJSON_AddItemToArray(options, option)) {
            cJSON_Delete(option);
            ok = false;
        }
    }
    if (ok) ok = cJSON_AddItemToObject(object, "rawOptions", options);
    if (ok) options = NULL;
    if (ok) ok = cJSON_AddItemToObject(parent, "dhcp", object);
    if (!ok) {
        cJSON_Delete(options);
        cJSON_Delete(object);
        return false;
    }
    return true;
}

static const char *captive_status_name(netdiag_captive_status_t status)
{
    switch (status) {
        case NETDIAG_CAPTIVE_NOT_DETECTED: return "notDetected";
        case NETDIAG_CAPTIVE_DETECTED: return "detected";
        default: return "unknown";
    }
}

static const char *family_state_name(netdiag_family_state_t state)
{
    switch (state) {
        case NETDIAG_FAMILY_COMPLETE: return "complete";
        case NETDIAG_FAMILY_NOT_APPLICABLE: return "notApplicable";
        case NETDIAG_FAMILY_PENDING:
        default: return "pending";
    }
}

static bool add_netdiag(cJSON *parent, const netdiag_report_t *report)
{
    cJSON *object = cJSON_CreateObject();
    cJSON *ipv4 = cJSON_CreateObject();
    cJSON *ipv6 = cJSON_CreateObject();
    if (!object || !ipv4 || !ipv6) goto fail;
    cJSON *tcp4 = cJSON_CreateObject(), *stun = cJSON_CreateObject();
    cJSON *ext4 = cJSON_CreateObject(), *pmtud4 = cJSON_CreateObject();
    cJSON *tcp6 = cJSON_CreateObject(), *ext6 = cJSON_CreateObject();
    cJSON *pmtud6 = cJSON_CreateObject();
    if (!tcp4 || !stun || !ext4 || !pmtud4 || !tcp6 || !ext6 || !pmtud6) {
        cJSON_Delete(tcp4); cJSON_Delete(stun); cJSON_Delete(ext4); cJSON_Delete(pmtud4);
        cJSON_Delete(tcp6); cJSON_Delete(ext6); cJSON_Delete(pmtud6);
        goto fail;
    }
    bool ok = add_number(object, "uptimeS", report->uptime_s) &&
        add_string(ipv4, "state", family_state_name(report->ipv4_state)) &&
        add_string(ipv4, "captivePortal", captive_status_name(report->captive_portal)) &&
        add_ping(ipv4, "pingGateway", &report->ping_gw) &&
        add_ping(ipv4, "ping1111", &report->ping_1111) &&
        add_ping(ipv4, "pingGoogle", &report->ping_google) &&
        add_bool(tcp4, "ran", report->tcp_google_80.ran) &&
        add_bool(tcp4, "ok", report->tcp_google_80.ok) &&
        add_number(tcp4, "port", report->tcp_google_80.port) &&
        add_number(tcp4, "connectMs", report->tcp_google_80.connect_ms) &&
        add_bool(stun, "ran", report->stun.ran) &&
        add_number(stun, "sent", report->stun.sent) &&
        add_number(stun, "received", report->stun.received) &&
        add_number(stun, "outOfOrder", report->stun.out_of_order) &&
        add_number(stun, "lossPct", report->stun.loss_pct) &&
        add_number(stun, "outOfOrderPct", report->stun.ooo_pct) &&
        add_number(stun, "rttMinMs", report->stun.rtt_min_ms) &&
        add_number(stun, "rttAvgMs", report->stun.rtt_avg_ms) &&
        add_number(stun, "rttMaxMs", report->stun.rtt_max_ms) &&
        add_number(stun, "jitterMs", report->stun.jitter_ms) &&
        add_bool(ext4, "ran", report->ext_ip.ran) &&
        add_bool(ext4, "ok", report->ext_ip.ipv4_ok) &&
        add_string(ext4, "address", report->ext_ip.ipv4) &&
        add_bool(pmtud4, "ran", report->pmtud.ran) && add_bool(pmtud4, "ok", report->pmtud.ok) &&
        add_number(pmtud4, "pmtu", report->pmtud.pmtu) && add_number(pmtud4, "error", report->pmtud.error) &&
        add_string(ipv6, "state", family_state_name(report->ipv6_state)) &&
        add_ping(ipv6, "pingGateway", &report->ping_gw_v6) &&
        add_ping(ipv6, "ping1111", &report->ping_1111_v6) &&
        add_ping(ipv6, "pingGoogle", &report->ping_google_v6) &&
        add_bool(tcp6, "ran", report->tcp_google_80_v6.ran) &&
        add_bool(tcp6, "ok", report->tcp_google_80_v6.ok) &&
        add_number(tcp6, "port", report->tcp_google_80_v6.port) &&
        add_number(tcp6, "connectMs", report->tcp_google_80_v6.connect_ms) &&
        add_bool(ext6, "ran", report->ext_ip_v6.ran) &&
        add_bool(ext6, "ok", report->ext_ip_v6.ipv6_ok) &&
        add_string(ext6, "address", report->ext_ip_v6.ipv6) &&
        add_bool(pmtud6, "ran", report->pmtud_v6.ran) && add_bool(pmtud6, "ok", report->pmtud_v6.ok) &&
        add_number(pmtud6, "pmtu", report->pmtud_v6.pmtu) && add_number(pmtud6, "error", report->pmtud_v6.error);
    if (ok && cJSON_AddItemToObject(ipv4, "tcpGoogle80", tcp4)) tcp4 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(ipv4, "stun", stun)) stun = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(ipv4, "externalIp", ext4)) ext4 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(ipv4, "pmtud", pmtud4)) pmtud4 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(ipv6, "tcpGoogle80", tcp6)) tcp6 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(ipv6, "externalIp", ext6)) ext6 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(ipv6, "pmtud", pmtud6)) pmtud6 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(object, "ipv4", ipv4)) ipv4 = NULL; else ok = false;
    if (ok && cJSON_AddItemToObject(object, "ipv6", ipv6)) ipv6 = NULL; else ok = false;
    cJSON_Delete(tcp4); cJSON_Delete(stun); cJSON_Delete(ext4); cJSON_Delete(pmtud4);
    cJSON_Delete(tcp6); cJSON_Delete(ext6); cJSON_Delete(pmtud6);
    if (!ok) goto fail;
    if (cJSON_AddItemToObject(parent, "netdiag", object)) return true;
fail:
    cJSON_Delete(object); cJSON_Delete(ipv4); cJSON_Delete(ipv6);
    return false;
}

static bool add_lldp(cJSON *parent, const lldp_neighbor_t *neighbor)
{
    cJSON *object = cJSON_CreateObject();
    if (!object) return false;
    if (!add_number(object, "ttlS", neighbor->ttl_s) ||
        !add_string(object, "systemName", neighbor->system_name) ||
        !add_string(object, "systemDescription", neighbor->system_description) ||
        !add_string(object, "portDescription", neighbor->port_description) ||
        !add_bool(object, "pvidPresent", neighbor->pvid_present) ||
        !add_number(object, "pvid", neighbor->pvid) ||
        !cJSON_AddItemToObject(parent, "lldp", object)) {
        cJSON_Delete(object);
        return false;
    }
    return true;
}

static bool add_route_probe(cJSON *parent, const route_probe_report_t *report)
{
    cJSON *object = cJSON_CreateObject();
    cJSON *hops = cJSON_CreateArray();
    if (!object || !hops) {
        cJSON_Delete(object);
        cJSON_Delete(hops);
        return false;
    }
    bool ok = add_bool(object, "active", report->active) &&
              add_string(object, "mode", route_probe_mode_name(report->mode)) &&
              add_string(object, "family", report->family == AF_INET6 ? "ipv6" :
                                            report->family == AF_INET ? "ipv4" : "unknown") &&
              add_string(object, "target", report->target) &&
              add_number(object, "round", report->round) &&
              add_number(object, "errorCode", report->error_code);
    uint16_t count = report->hop_count < ROUTE_PROBE_MAX_HOPS ?
                     report->hop_count : ROUTE_PROBE_MAX_HOPS;
    for (uint16_t i = 0; ok && i < count; i++) {
        const route_probe_hop_t *result = &report->hops[i];
        cJSON *hop = cJSON_CreateObject();
        if (!hop) {
            ok = false;
            break;
        }
        if (!add_number(hop, "ttl", result->ttl) ||
            !add_string(hop, "status", route_probe_status_name(result->status)) ||
            !add_string(hop, "responder", result->responder) ||
            !add_number(hop, "rttMs", result->rtt_ms) ||
            !add_number(hop, "errorCode", result->error_code) ||
            !cJSON_AddItemToArray(hops, hop)) {
            cJSON_Delete(hop);
            ok = false;
        }
    }
    if (ok && cJSON_AddItemToObject(object, "hops", hops)) hops = NULL;
    else ok = false;
    if (ok && cJSON_AddItemToObject(parent, "routeProbe", object)) object = NULL;
    else ok = false;
    cJSON_Delete(hops);
    cJSON_Delete(object);
    return ok;
}

static esp_err_t serialize_report(void)
{
    connect_dhcp_detail_t dhcp;
    connect_ipv6_detail_t ipv6_detail;
    netdiag_report_t netdiag;
    static route_probe_report_t route_probe;
    lldp_neighbor_t neighbor;
    ptp_probe_report_t ptp;
    bool link_up;
    bool have_ip;
    connect_copy_report_state(&link_up, &have_ip, &dhcp);
    connect_copy_ipv6_detail(&ipv6_detail);
    bool has_report = netdiag_copy_report(&netdiag);
    bool has_route_probe = route_probe_copy_report(&route_probe);
    bool has_ptp = ptp_probe_get_report(&ptp) == ESP_OK;
    lldp_copy_neighbor(&neighbor);

    cJSON *data = cJSON_CreateObject();
    cJSON *connection = cJSON_CreateObject();
    cJSON *ipv4 = cJSON_CreateObject();
    cJSON *ipv6 = cJSON_CreateObject();
    cJSON *root = NULL;
    if (!data || !connection || !ipv4 || !ipv6) {
        cJSON_Delete(data); cJSON_Delete(connection); cJSON_Delete(ipv4); cJSON_Delete(ipv6);
        return ESP_ERR_NO_MEM;
    }

    // Ethernet link-local uses a 64-bit interface ID, and lwIP SLAAC accepts only /64.
    bool ipv6_configured = link_up && ipv6_detail.global_valid;
    bool ipv6_link_local = link_up && ipv6_detail.link_local_valid;
    bool ok = add_string(data, "deviceName", s_device_name) &&
              add_string(data, "boardVersion", ETHERGALLOP_BOARD_VERSION) &&
              add_string(data, "firmwareVersion", ETHERGALLOP_FIRMWARE_VERSION) &&
              add_bool(connection, "linkUp", link_up) &&
              add_bool(ipv4, "configured", link_up && have_ip) &&
              add_bool(ipv6, "configured", ipv6_configured) &&
              add_string(ipv6, "address", ipv6_detail.global_addr) &&
              (ipv6_configured ? add_number(ipv6, "prefixLength", 64) :
                                 cJSON_AddNullToObject(ipv6, "prefixLength") != NULL) &&
              add_string(ipv6, "linkLocalAddress", ipv6_detail.link_local_addr) &&
              (ipv6_link_local ? add_number(ipv6, "linkLocalPrefixLength", 64) :
                                 cJSON_AddNullToObject(ipv6, "linkLocalPrefixLength") != NULL) &&
              add_bool(ipv6, "raSeen", ipv6_detail.ra_seen) &&
              add_string(ipv6, "router", ipv6_detail.ra_router) &&
              add_number(ipv6, "routerLifetimeS", ipv6_detail.ra_router_lifetime_s) &&
              add_bool(ipv6, "raManaged", ipv6_detail.ra_managed) &&
              add_bool(ipv6, "raOther", ipv6_detail.ra_other) &&
              add_bool(ipv6, "dhcp6Enabled", ipv6_detail.dhcp6_enabled) &&
              add_string(ipv6, "dnsMain", ipv6_detail.dns_main) &&
              add_string(ipv6, "dnsBackup", ipv6_detail.dns_backup);
    if (ok) {
        if (link_up && have_ip && dhcp.valid) ok = add_dhcp(ipv4, &dhcp);
        else ok = cJSON_AddNullToObject(ipv4, "dhcp") != NULL;
    }
    if (ok && cJSON_AddItemToObject(connection, "ipv4", ipv4)) ipv4 = NULL;
    else ok = false;
    if (ok && cJSON_AddItemToObject(connection, "ipv6", ipv6)) ipv6 = NULL;
    else ok = false;
    if (ok && cJSON_AddItemToObject(data, "connection", connection)) connection = NULL;
    else ok = false;
    if (ok) {
        if (link_up && has_report) ok = add_netdiag(data, &netdiag);
        else ok = cJSON_AddNullToObject(data, "netdiag") != NULL;
    }
    if (ok) {
        if (link_up && neighbor.valid) ok = add_lldp(data, &neighbor);
        else ok = cJSON_AddNullToObject(data, "lldp") != NULL;
    }
    if (ok) {
        if (has_route_probe) ok = add_route_probe(data, &route_probe);
        else ok = cJSON_AddNullToObject(data, "routeProbe") != NULL;
    }
    if (ok) {
        if (has_ptp) ok = add_ptp(data, &ptp);
        else ok = cJSON_AddNullToObject(data, "ptp") != NULL;
    }
    if (!ok || !cJSON_PrintPreallocated(data, s_report_data, sizeof(s_report_data), false)) {
        cJSON_Delete(data); cJSON_Delete(connection); cJSON_Delete(ipv4); cJSON_Delete(ipv6);
        ESP_LOGE(TAG, "Could not encode BLE report JSON");
        return ESP_ERR_NO_MEM;
    }
    cJSON_Delete(connection); cJSON_Delete(ipv4); cJSON_Delete(ipv6);

    uint32_t next_revision = s_revision;
    bool changed = strcmp(s_report_data, s_previous_data) != 0;
    if (changed || next_revision == 0) {
        next_revision++;
        if (next_revision == 0) next_revision = 1;
    }
    root = cJSON_CreateObject();
    if (!root || !add_number(root, "version", 2) ||
        !add_number(root, "revision", next_revision) ||
        !cJSON_AddItemToObject(root, "data", data)) {
        cJSON_Delete(root);
        cJSON_Delete(data);
        ESP_LOGE(TAG, "Could not allocate BLE report envelope");
        return ESP_ERR_NO_MEM;
    }
    if (!cJSON_PrintPreallocated(root, s_report_json, sizeof(s_report_json), false)) {
        cJSON_Delete(root);
        ESP_LOGE(TAG, "BLE report exceeds the %u-byte JSON limit", (unsigned)sizeof(s_report_json));
        return ESP_ERR_NO_MEM;
    }
    cJSON_Delete(root);
    s_report_len = strlen(s_report_json);
    s_revision = next_revision;
    if (changed || s_previous_data[0] == '\0') {
        memcpy(s_previous_data, s_report_data, strlen(s_report_data) + 1);
    }
    return changed ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static bool connection_is_secure(uint16_t conn_handle, uint16_t *mtu)
{
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn_handle, &desc) != 0) return false;
    if (mtu) *mtu = ble_att_mtu(conn_handle);
    return desc.sec_state.encrypted && desc.sec_state.authenticated && desc.sec_state.bonded;
}

static void update_capture_transport(uint16_t conn_handle)
{
    bool subscribed;
    uint16_t active_conn;
    portENTER_CRITICAL(&s_ble_state_mux);
    active_conn = s_conn_handle;
    if (active_conn != conn_handle) {
        portEXIT_CRITICAL(&s_ble_state_mux);
        return;
    }
    subscribed = s_capture_subscribed && s_authenticated &&
                 s_capture_subscription_conn_handle == conn_handle &&
                 active_conn == conn_handle;
    portEXIT_CRITICAL(&s_ble_state_mux);
    uint16_t mtu = 0;
    bool secure = subscribed && connection_is_secure(conn_handle, &mtu) && mtu > 3;
    capture_transport_set_ready(secure, secure ? (uint32_t)mtu - 3 : 0);
}

static int append_chunk_descriptor(struct os_mbuf *om, uint16_t mtu)
{
    size_t chunk_data = mtu > CHUNK_HEADER_SIZE + 3 ? mtu - CHUNK_HEADER_SIZE - 3 : 0;
    size_t count = chunk_data ? (s_report_len + chunk_data - 1) / chunk_data : 0;
    if (!chunk_data || count > UINT16_MAX || s_report_len > UINT32_MAX) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t descriptor[CHUNK_HEADER_SIZE];
    put_u32_le(descriptor, s_revision);
    put_u16_le(descriptor + 4, UINT16_MAX);
    put_u16_le(descriptor + 6, count);
    put_u32_le(descriptor + 8, s_report_len);
    return os_mbuf_append(om, descriptor, sizeof(descriptor)) == 0 ?
           0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int report_access(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint16_t mtu;
    if (!connection_is_secure(conn_handle, &mtu)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    xSemaphoreTake(s_report_mutex, portMAX_DELAY);
    size_t direct_limit = mtu > 1 ? mtu - 1 : 0;
    int result;
    if (s_report_len <= direct_limit) {
        result = os_mbuf_append(ctxt->om, s_report_json, s_report_len) == 0 ?
                 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    } else {
        result = append_chunk_descriptor(ctxt->om, mtu);
    }
    xSemaphoreGive(s_report_mutex);
    return result;
}

static bool enqueue_event(const ble_event_t *event)
{
    if (s_event_queue && xQueueSend(s_event_queue, event, 0) == pdTRUE) return true;
    ESP_LOGE(TAG, "BLE event queue full; dropped event type %d", event->type);
    return false;
}

static int command_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint16_t command_len = OS_MBUF_PKTLEN(ctxt->om);
    if (!command_len || command_len > COMMAND_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    char command[COMMAND_MAX + 1] = {0};
    if (os_mbuf_copydata(ctxt->om, 0, command_len, command) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (memchr(command, '\0', command_len)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;

    if (!connection_is_secure(conn_handle, NULL)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    if (strcmp(command, "get_identity") == 0) {
        ble_event_t event = { .type = BLE_EVENT_REFRESH };
        enqueue_event(&event);
        return 0;
    }
    if (strncmp(command, "set_name ", 9) == 0) {
        const char *name = command + 9;
        size_t len = command_len - 9;
        if (!valid_device_name(name, len)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        char replacement[DEVICE_NAME_MAX + 1] = {0};
        memcpy(replacement, name, len);
        char old_name[sizeof(s_device_name)];
        memcpy(old_name, s_device_name, sizeof(old_name));
        if (ble_svc_gap_device_name_set(replacement) != 0) return BLE_ATT_ERR_UNLIKELY;
        nvs_handle_t nvs;
        esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, "name", replacement);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err != ESP_OK) {
            ble_svc_gap_device_name_set(old_name);
            return BLE_ATT_ERR_UNLIKELY;
        }
        xSemaphoreTake(s_report_mutex, portMAX_DELAY);
        memcpy(s_device_name, replacement, sizeof(s_device_name));
        xSemaphoreGive(s_report_mutex);
        lldp_set_system_name(replacement);
        if (!enqueue_event(&(ble_event_t){ .type = BLE_EVENT_REAUTH, .conn_handle = conn_handle })) {
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    if (strncmp(command, "set_pin ", 8) == 0) {
        if (command_len != 14) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        uint32_t pin = 0;
        for (size_t i = 8; i < 14; ++i) {
            if (command[i] < '0' || command[i] > '9') return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            pin = pin * 10 + (uint32_t)(command[i] - '0');
        }
        uint32_t old_pin = s_passkey;
        nvs_handle_t nvs;
        esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_u32(nvs, "pin", pin);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
        int clear_rc = ble_store_clear();
        if (clear_rc != 0) {
            if (nvs_open("ble_identity", NVS_READWRITE, &nvs) == ESP_OK) {
                nvs_set_u32(nvs, "pin", old_pin);
                nvs_commit(nvs);
                nvs_close(nvs);
            }
            return BLE_ATT_ERR_UNLIKELY;
        }
        s_passkey = pin;
        if (!enqueue_event(&(ble_event_t){ .type = BLE_EVENT_REAUTH, .conn_handle = conn_handle })) {
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }
    if (strncmp(command, "set_name_pin ", 13) == 0) {
        const char *name = command + 13;
        const char *separator = NULL;
        for (const char *p = name; p < command + command_len; ++p) {
            if (*p == ' ') separator = p;
        }
        if (!separator || (size_t)(command + command_len - separator) != 7)
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        size_t name_len = (size_t)(separator - name);
        if (!valid_device_name(name, name_len)) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        uint32_t pin = 0;
        for (size_t i = 1; i <= 6; ++i) {
            char digit = separator[i];
            if (digit < '0' || digit > '9') return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            pin = pin * 10 + (uint32_t)(digit - '0');
        }

        char replacement[DEVICE_NAME_MAX + 1] = {0};
        memcpy(replacement, name, name_len);
        char old_name[sizeof(s_device_name)];
        memcpy(old_name, s_device_name, sizeof(old_name));
        uint32_t old_pin = s_passkey;
        nvs_handle_t nvs;
        esp_err_t err = nvs_open("ble_identity", NVS_READWRITE, &nvs);
        if (err == ESP_OK) {
            err = nvs_set_str(nvs, "name", replacement);
            if (err == ESP_OK) err = nvs_set_u32(nvs, "pin", pin);
            if (err == ESP_OK) err = nvs_commit(nvs);
            nvs_close(nvs);
        }
        if (err != ESP_OK) {
            if (nvs_open("ble_identity", NVS_READWRITE, &nvs) == ESP_OK) {
                esp_err_t rollback = nvs_set_str(nvs, "name", old_name);
                if (rollback == ESP_OK) rollback = nvs_set_u32(nvs, "pin", old_pin);
                if (rollback == ESP_OK) rollback = nvs_commit(nvs);
                nvs_close(nvs);
                if (rollback != ESP_OK) ESP_LOGE(TAG, "Could not roll back combined identity NVS update");
            }
            return BLE_ATT_ERR_UNLIKELY;
        }

        int gap_rc = ble_svc_gap_device_name_set(replacement);
        int bond_rc = gap_rc == 0 ? ble_store_clear() : -1;
        if (gap_rc != 0 || bond_rc != 0) {
            esp_err_t rollback = nvs_open("ble_identity", NVS_READWRITE, &nvs);
            if (rollback == ESP_OK) {
                rollback = nvs_set_str(nvs, "name", old_name);
                if (rollback == ESP_OK) rollback = nvs_set_u32(nvs, "pin", old_pin);
                if (rollback == ESP_OK) rollback = nvs_commit(nvs);
                nvs_close(nvs);
            }
            int restore_rc = ble_svc_gap_device_name_set(old_name);
            if (rollback != ESP_OK || restore_rc != 0) {
                ESP_LOGE(TAG, "Could not fully roll back combined identity update");
            }
            return BLE_ATT_ERR_UNLIKELY;
        }
        xSemaphoreTake(s_report_mutex, portMAX_DELAY);
        memcpy(s_device_name, replacement, sizeof(s_device_name));
        s_passkey = pin;
        xSemaphoreGive(s_report_mutex);
        lldp_set_system_name(replacement);
        if (!enqueue_event(&(ble_event_t){ .type = BLE_EVENT_REAUTH, .conn_handle = conn_handle })) {
            ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        return 0;
    }

    esp_err_t err;
    if (strcmp(command, "dhcp_flush") == 0) {
        err = connect_flush_addresses();
    } else if (strcmp(command, "link_set 0") == 0) {
        err = connect_set_link(false);
    } else if (strcmp(command, "link_set 1") == 0) {
        err = connect_set_link(true);
    } else if (strcmp(command, "netdiag") == 0) {
        err = diag_cmd_run("netdiag");
    } else if (strcmp(command, "capture_start") == 0) {
        err = diag_cmd_run("capture_start");
    } else if (strcmp(command, "capture_stop") == 0) {
        err = diag_cmd_run("capture_stop");
    } else if (strcmp(command, "stop") == 0) {
        err = route_probe_stop();
    } else if (strncmp(command, "ping ", 5) == 0) {
        char *host = command + 5;
        char *space = strchr(host, ' ');
        if (!space || space == host || !space[1] || strchr(space + 1, ' ')) {
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
        *space++ = '\0';
        unsigned ttl = 0;
        for (char *digit = space; *digit; digit++) {
            if (*digit < '0' || *digit > '9') return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            unsigned value = (unsigned)(*digit - '0');
            if (ttl > (UINT8_MAX - value) / 10) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
            ttl = ttl * 10 + value;
        }
        if (!ttl) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        err = route_probe_ping(host, (uint8_t)ttl);
    } else if (strncmp(command, "traceroute ", 11) == 0) {
        const char *host = command + 11;
        if (!host[0] || strchr(host, ' ')) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        err = route_probe_traceroute(host);
    } else if (strncmp(command, "mtr ", 4) == 0) {
        const char *host = command + 4;
        if (!host[0] || strchr(host, ' ')) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        err = route_probe_mtr(host);
    } else {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not accept BLE command '%s': %s",
                 command, esp_err_to_name(err));
        return err == ESP_ERR_INVALID_STATE ?
               (strcmp(command, "stop") == 0 ? BLE_ATT_ERR_VALUE_NOT_ALLOWED :
                BLE_ATT_ERR_INSUFFICIENT_RES) :
               err == ESP_ERR_INVALID_ARG ? BLE_ATT_ERR_VALUE_NOT_ALLOWED :
               BLE_ATT_ERR_UNLIKELY;
    }
    return 0;
}

static int control_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint16_t request_len = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t request[CONTROL_REQUEST_SIZE] = {0};
    size_t logged_len = request_len < sizeof(request) ? request_len : sizeof(request);
    bool copied = logged_len == 0 ||
                  os_mbuf_copydata(ctxt->om, 0, logged_len, request) == 0;
    bool decoded = request_len >= CONTROL_REQUEST_SIZE && copied;
    uint32_t revision = decoded ? (uint32_t)request[0] |
                                  (uint32_t)request[1] << 8 |
                                  (uint32_t)request[2] << 16 |
                                  (uint32_t)request[3] << 24 : 0;
    uint16_t index = decoded ? (uint16_t)request[4] |
                               (uint16_t)request[5] << 8 : 0;
    uint32_t current_revision;
    bool selected = false;
    xSemaphoreTake(s_report_mutex, portMAX_DELAY);
    current_revision = s_revision;
    uint16_t mtu = ble_att_mtu(conn_handle);
    size_t chunk_size = mtu > CHUNK_HEADER_SIZE + 3 ?
                        mtu - CHUNK_HEADER_SIZE - 3 : 0;
    size_t chunk_count = chunk_size ? (s_report_len + chunk_size - 1) / chunk_size : 0;
    selected = decoded && revision == current_revision && index < chunk_count;
    xSemaphoreGive(s_report_mutex);

    char bytes[CONTROL_REQUEST_SIZE * 3 + 1] = {0};
    size_t bytes_len = 0;
    for (size_t i = 0; i < logged_len && copied; i++) {
        bytes_len += (size_t)snprintf(bytes + bytes_len, sizeof(bytes) - bytes_len,
                                      "%s%02x", i ? " " : "", request[i]);
    }
    if (!copied) {
        ESP_LOGD(TAG, "[EG-REPORT-TRACE] write len=%u bytes=<unavailable> "
                 "revision=<unavailable> index=<unavailable> current_revision=%" PRIu32
                 " validation=copy_failed selected=no",
                 (unsigned)request_len, current_revision);
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const char *validation = request_len == CONTROL_REQUEST_SIZE ?
                             "valid" : "invalid_length";
    char revision_text[16] = "<unavailable>";
    char index_text[16] = "<unavailable>";
    if (decoded) {
        snprintf(revision_text, sizeof(revision_text), "%" PRIu32, revision);
        snprintf(index_text, sizeof(index_text), "%u", (unsigned)index);
    }
    if (request_len != CONTROL_REQUEST_SIZE) {
        ESP_LOGD(TAG, "[EG-REPORT-TRACE] write len=%u bytes=%s revision=%s index=%s "
                 "current_revision=%" PRIu32 " validation=%s selected=%s",
                 (unsigned)request_len, bytes, revision_text, index_text,
                 current_revision, validation, selected ? "yes" : "no");
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    ble_event_t event = {
        .type = BLE_EVENT_CHUNK,
        .revision = revision,
        .index = index,
        .conn_handle = conn_handle,
    };
    bool queued = enqueue_event(&event);
    ESP_LOGD(TAG, "[EG-REPORT-TRACE] write len=%u bytes=%s revision=%s index=%s "
             "current_revision=%" PRIu32 " validation=%s selected=%s",
             (unsigned)request_len, bytes, revision_text, index_text, current_revision,
             queued ? "queued" : "queue_full", selected ? "yes" : "no");
    return queued ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int capture_status_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!connection_is_secure(conn_handle, NULL)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;

    capture_status_t status;
    if (capture_copy_status(&status) != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
    uint8_t value[CAPTURE_STATUS_SIZE] = {0};
    value[0] = 1;
    value[1] = status.active ? 1 : 0;
    put_u32_le(value + 4, status.session_id);
    put_u32_le(value + 8, status.observed);
    put_u32_le(value + 12, status.queued);
    put_u32_le(value + 16, status.overflow_dropped);
    put_u32_le(value + 20, status.transmitted);
    put_u32_le(value + 24, status.transport_discarded);
    put_u16_le(value + 28, status.queue_depth);
    put_u16_le(value + 30, status.queue_capacity);
    return os_mbuf_append(ctxt->om, value, sizeof(value)) == 0 ?
           0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int capture_stream_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    return ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR ?
           BLE_ATT_ERR_READ_NOT_PERMITTED : BLE_ATT_ERR_UNLIKELY;
}

static int send_notification(uint16_t conn_handle, const void *data, uint16_t length)
{
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, length);
    if (!om) return BLE_HS_ENOMEM;
    return ble_gatts_notify_custom(conn_handle, s_report_value_handle, om);
}

static bool notify_snapshot(void)
{
    uint16_t conn_handle;
    bool subscribed;
    portENTER_CRITICAL(&s_ble_state_mux);
    conn_handle = s_conn_handle;
    subscribed = s_subscribed && s_authenticated;
    portEXIT_CRITICAL(&s_ble_state_mux);
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE || !subscribed) return false;

    uint16_t mtu;
    if (!connection_is_secure(conn_handle, &mtu)) return false;
    xSemaphoreTake(s_report_mutex, portMAX_DELAY);
    int result;
    if (s_report_len <= mtu - 3) {
        result = send_notification(conn_handle, s_report_json, s_report_len);
    } else {
        struct os_mbuf *om = ble_hs_mbuf_from_flat("", 0);
        result = om ? append_chunk_descriptor(om, mtu) : BLE_HS_ENOMEM;
        if (result == 0) result = ble_gatts_notify_custom(conn_handle, s_report_value_handle, om);
        else if (om) os_mbuf_free_chain(om);
    }
    xSemaphoreGive(s_report_mutex);
    if (result != 0) ESP_LOGW(TAG, "Report notification failed: %d", result);
    return result == 0;
}

static void put_u16_le(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
}

static void put_u32_le(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)value;
    dst[1] = (uint8_t)(value >> 8);
    dst[2] = (uint8_t)(value >> 16);
    dst[3] = (uint8_t)(value >> 24);
}

static void put_u64_le(uint8_t *dst, uint64_t value)
{
    for (unsigned i = 0; i < 8; i++) dst[i] = (uint8_t)(value >> (i * 8));
}

static bool capture_link_snapshot(uint16_t *conn_handle, uint32_t *generation,
                                  uint16_t *mtu)
{
    bool ready;
    portENTER_CRITICAL(&s_ble_state_mux);
    *conn_handle = s_conn_handle;
    *generation = s_connection_generation;
    ready = s_capture_subscribed && s_authenticated &&
            s_conn_handle != BLE_HS_CONN_HANDLE_NONE &&
            s_capture_subscription_conn_handle == s_conn_handle;
    portEXIT_CRITICAL(&s_ble_state_mux);
    if (!ready || !connection_is_secure(*conn_handle, mtu)) return false;
    return true;
}

static bool capture_link_still_valid(uint16_t conn_handle, uint32_t generation,
                                     uint32_t session)
{
    uint32_t current_generation;
    bool ready;
    portENTER_CRITICAL(&s_ble_state_mux);
    current_generation = s_connection_generation;
    ready = s_conn_handle == conn_handle && s_authenticated && s_capture_subscribed &&
            s_capture_subscription_conn_handle == conn_handle;
    portEXIT_CRITICAL(&s_ble_state_mux);
    return ready && current_generation == generation &&
           capture_session_active(session) && connection_is_secure(conn_handle, NULL);
}

static size_t encode_capture_record(uint8_t *dst, const capture_record_t *record)
{
    put_u32_le(dst, record->sequence);
    put_u64_le(dst + 4, record->timestamp_us);
    uint32_t original_len = record->original_len;
    put_u16_le(dst + 12, original_len > UINT16_MAX ? UINT16_MAX :
               (uint16_t)original_len);
    put_u16_le(dst + 14, record->captured_len);
    dst[16] = record->direction;
    dst[17] = record->truncated ? 1 : 0;
    memcpy(dst + 18, record->bytes, record->captured_len);
    return (size_t)18 + record->captured_len;
}

static int capture_notify_fragment(uint16_t conn_handle, uint32_t generation,
                                   uint32_t session, uint32_t batch_sequence,
                                   const uint8_t *batch, uint16_t total_len,
                                   uint16_t offset, uint16_t payload_len)
{
    if (!capture_link_still_valid(conn_handle, generation, session)) return BLE_HS_ENOTCONN;
    /* Single capture worker owns this scratch buffer; the helper is not reentrant. */
    static uint8_t frame[517];
    frame[0] = 1;
    frame[1] = (offset == 0 ? 1 : 0) |
               ((uint32_t)offset + payload_len == total_len ? 2 : 0);
    put_u32_le(frame + 2, session);
    put_u32_le(frame + 6, batch_sequence);
    put_u16_le(frame + 10, offset);
    put_u16_le(frame + 12, total_len);
    put_u16_le(frame + 14, 0);
    memcpy(frame + CAPTURE_FRAGMENT_HEADER_SIZE, batch + offset, payload_len);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(frame,
        (uint16_t)(CAPTURE_FRAGMENT_HEADER_SIZE + payload_len));
    if (!om) return BLE_HS_ENOMEM;
    return ble_gatts_notify_custom(conn_handle, s_capture_stream_value_handle, om);
}

static void capture_delay_ms(uint32_t ms)
{
    // At 100 Hz, sub-10 ms waits round down and leave the task runnable.
    TickType_t ticks = pdMS_TO_TICKS(ms);
    vTaskDelay(ticks ? ticks : 1);
}

static void capture_stream_task(void *arg)
{
    (void)arg;
    /* These fixed buffers live in BSS to keep worker stack use predictable. */
    static capture_record_t pending_record;
    static capture_record_t record;
    static uint8_t batch[CAPTURE_BATCH_MAX];
    uint32_t pending_session = 0;
    bool have_pending = false;
    for (;;) {
        uint16_t conn_handle = BLE_HS_CONN_HANDLE_NONE;
        uint16_t mtu = 0;
        uint32_t generation = 0;
        bool ready = capture_link_snapshot(&conn_handle, &generation, &mtu) && mtu > 3;
        uint32_t max_payload = ready ? (uint32_t)mtu - 3 : 0;
        if (!ready) {
            if (have_pending) {
                capture_account_batch(pending_session, 1, false);
                have_pending = false;
            }
            have_pending = false;
            capture_delay_ms(50);
            continue;
        }

        uint32_t session = 0;
        if (!have_pending) {
            if (!capture_dequeue(&pending_record, &session)) {
                capture_delay_ms(5);
                continue;
            }
            pending_session = session;
            have_pending = true;
        }
        if (!have_pending) {
            capture_delay_ms(5);
            continue;
        }
        session = pending_session;
        if (!capture_session_active(session) ||
            !capture_link_still_valid(conn_handle, generation, session)) {
            capture_account_batch(session, 1, false);
            have_pending = false;
            continue;
        }

        size_t batch_len = 0;
        uint32_t record_count = 0;
        TickType_t collect_started = xTaskGetTickCount();
        for (;;) {
            uint32_t record_session;
            if (have_pending) {
                record = pending_record;
                record_session = pending_session;
                have_pending = false;
            } else if (!capture_dequeue(&record, &record_session)) {
                TickType_t now = xTaskGetTickCount();
                if (record_count && now - collect_started < pdMS_TO_TICKS(CAPTURE_COLLECTION_MS)) {
                    capture_delay_ms(1);
                    continue;
                }
                break;
            }
            if (record_session != session) {
                pending_record = record;
                pending_session = record_session;
                have_pending = true;
                break;
            }
            if (!capture_session_active(session)) {
                capture_account_batch(session, record_count + 1, false);
                record_count = 0;
                batch_len = 0;
                have_pending = false;
                break;
            }
            size_t encoded_len = 18 + record.captured_len;
            size_t target_len = max_payload > CAPTURE_FRAGMENT_HEADER_SIZE ?
                                max_payload - CAPTURE_FRAGMENT_HEADER_SIZE : 1;
            if (target_len > CAPTURE_BATCH_MAX) target_len = CAPTURE_BATCH_MAX;
            if (record_count && batch_len + encoded_len > target_len) {
                pending_record = record;
                pending_session = record_session;
                have_pending = true;
                break;
            }
            if (encoded_len > sizeof(batch) - batch_len) {
                pending_record = record;
                pending_session = record_session;
                have_pending = true;
                break;
            }
            batch_len += encode_capture_record(batch + batch_len, &record);
            record_count++;
            if (batch_len >= target_len || batch_len >= sizeof(batch)) break;
        }
        if (!record_count) continue;

        uint32_t batch_sequence;
        portENTER_CRITICAL(&s_capture_mux);
        if (s_capture_worker_session != session) {
            s_capture_worker_session = session;
            s_capture_batch_sequence = 0;
        }
        batch_sequence = s_capture_batch_sequence++;
        portEXIT_CRITICAL(&s_capture_mux);
        bool success = true;
        TickType_t batch_started = xTaskGetTickCount();
        uint16_t fragment_capacity = max_payload > CAPTURE_FRAGMENT_HEADER_SIZE ?
                                     (uint16_t)(max_payload - CAPTURE_FRAGMENT_HEADER_SIZE) : 0;
        if (fragment_capacity > 498) fragment_capacity = 498;
        if (!fragment_capacity || batch_len > UINT16_MAX) success = false;
        for (uint16_t offset = 0; success && offset < batch_len;) {
            if (xTaskGetTickCount() - batch_started >= pdMS_TO_TICKS(1000)) {
                success = false;
                break;
            }
            uint16_t fragment_len = (uint16_t)(batch_len - offset);
            if (fragment_len > fragment_capacity) fragment_len = fragment_capacity;
            unsigned retries = 0;
            for (;;) {
                int rc = capture_notify_fragment(conn_handle, generation, session,
                    batch_sequence, batch, (uint16_t)batch_len, offset, fragment_len);
                if (rc == 0) break;
                if ((rc != BLE_HS_ENOMEM && rc != BLE_HS_EAGAIN) || retries >= 10 ||
                    xTaskGetTickCount() - batch_started >= pdMS_TO_TICKS(1000)) {
                    success = false;
                    break;
                }
                retries++;
                capture_delay_ms(5);
            }
            if (success) {
                offset = (uint16_t)(offset + fragment_len);
                vTaskDelay(1);
            }
        }
        capture_account_batch(session, record_count, success);
        if (success) {
            // Successful fragments already blocked for a tick each.
            TickType_t delay = pdMS_TO_TICKS(1);
            if (delay) vTaskDelay(delay);
        } else {
            capture_delay_ms(10);
        }
    }
}

static void send_report_chunk(const ble_event_t *event)
{
    uint16_t conn_handle;
    bool subscribed_state;
    bool authenticated_state;
    bool subscribed;
    bool notifications_enabled;
    portENTER_CRITICAL(&s_ble_state_mux);
    conn_handle = s_conn_handle;
    subscribed_state = s_subscribed;
    authenticated_state = s_authenticated;
    notifications_enabled = subscribed_state && conn_handle == event->conn_handle;
    subscribed = subscribed_state && authenticated_state && conn_handle == event->conn_handle;
    portEXIT_CRITICAL(&s_ble_state_mux);
    uint16_t mtu = conn_handle == BLE_HS_CONN_HANDLE_NONE ? 0 : ble_att_mtu(conn_handle);
    ESP_LOGD(TAG, "[EG-REPORT-TRACE] sender state requested_conn=%u active_conn=%u "
             "report_uuid=7B9E4D4E-1A6B-4E81-9A6D-454748000002 value_handle=%u "
             "subscribed=%d authenticated=%d notifications_enabled=%d",
             event->conn_handle, conn_handle, s_report_value_handle,
             subscribed_state, authenticated_state, notifications_enabled);
    if (!subscribed) {
        ESP_LOGD(TAG, "[EG-REPORT-TRACE] response skipped notifications_enabled=%d "
                 "mtu=%u frame_len=0 payload_len=0 notify_rc=<not_called> "
                 "requested_conn=%u active_conn=%u",
                 notifications_enabled, mtu, event->conn_handle, conn_handle);
        return;
    }

    uint16_t secure_mtu;
    if (!connection_is_secure(conn_handle, &secure_mtu) ||
        secure_mtu <= CHUNK_HEADER_SIZE + 3) {
        ESP_LOGD(TAG, "[EG-REPORT-TRACE] response skipped notifications_enabled=%d "
                 "mtu=%u frame_len=0 payload_len=0 notify_rc=<not_called> "
                 "requested_conn=%u active_conn=%u",
                 notifications_enabled, mtu, event->conn_handle, conn_handle);
        return;
    }
    mtu = secure_mtu;
    xSemaphoreTake(s_report_mutex, portMAX_DELAY);
    size_t chunk_size = mtu - 3 - CHUNK_HEADER_SIZE;
    size_t chunk_count = (s_report_len + chunk_size - 1) / chunk_size;
    uint8_t frame[517];
    put_u32_le(frame, s_revision);
    put_u16_le(frame + 4, event->index);
    bool stale_revision = event->revision != s_revision;
    bool out_of_range = event->index >= chunk_count;
    if (stale_revision || out_of_range) {
        put_u16_le(frame + 6, 0);
        put_u32_le(frame + 8, (uint32_t)s_report_len);
        ESP_LOGD(TAG, "[EG-REPORT-TRACE] rejected revision=%" PRIu32
                 " index=%u current_revision=%" PRIu32
                 " stale_revision=%d out_of_range=%d selected=no",
                 event->revision, event->index, s_revision, stale_revision, out_of_range);
        int rc = send_notification(conn_handle, frame, CHUNK_HEADER_SIZE);
        ESP_LOGD(TAG, "[EG-REPORT-TRACE] response notifications_enabled=%d mtu=%u "
                 "frame_len=%u payload_len=0 notify_rc=%d",
                 notifications_enabled, mtu, CHUNK_HEADER_SIZE, rc);
        if (rc != 0) ESP_LOGW(TAG, "Chunk rejection notification failed: %d", rc);
        xSemaphoreGive(s_report_mutex);
        return;
    }

    size_t offset = event->index * chunk_size;
    size_t data_len = s_report_len - offset;
    if (data_len > chunk_size) data_len = chunk_size;
    put_u16_le(frame + 6, (uint16_t)chunk_count);
    put_u32_le(frame + 8, (uint32_t)s_report_len);
    memcpy(frame + CHUNK_HEADER_SIZE, s_report_json + offset, data_len);
    int rc = send_notification(conn_handle, frame, CHUNK_HEADER_SIZE + data_len);
    ESP_LOGD(TAG, "[EG-REPORT-TRACE] response notifications_enabled=%d mtu=%u "
             "frame_len=%u payload_len=%u notify_rc=%d",
             notifications_enabled, mtu, (unsigned)(CHUNK_HEADER_SIZE + data_len),
             (unsigned)data_len, rc);
    xSemaphoreGive(s_report_mutex);
    if (rc != 0) ESP_LOGW(TAG, "Chunk notification failed: %d", rc);
}

static bool refresh_report(void)
{
    xSemaphoreTake(s_report_mutex, portMAX_DELAY);
    esp_err_t err = serialize_report();
    xSemaphoreGive(s_report_mutex);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        ESP_LOGE(TAG, "Report serialization failed: %s", esp_err_to_name(err));
        return false;
    }
    return err == ESP_OK;
}

static void report_task(void *arg)
{
    ble_event_t event;
    for (;;) {
        if (xQueueReceive(s_event_queue, &event, pdMS_TO_TICKS(3000)) != pdTRUE) {
            event = (ble_event_t){ .type = BLE_EVENT_REFRESH };
        }
        switch (event.type) {
            case BLE_EVENT_LINK_UP:
            case BLE_EVENT_LINK_DOWN:
            case BLE_EVENT_IP_LOST:
            case BLE_EVENT_GOT_IP:
            case BLE_EVENT_NETDIAG:
            case BLE_EVENT_LLDP:
                break;
            case BLE_EVENT_ROUTE_PROBE:
                break;
            case BLE_EVENT_PTP:
                break;
            case BLE_EVENT_REFRESH:
                break;
            case BLE_EVENT_CHUNK:
                send_report_chunk(&event);
                continue;
            case BLE_EVENT_REAUTH:
                vTaskDelay(pdMS_TO_TICKS(250));
                ble_gap_terminate(event.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                continue;
        }
        xSemaphoreTake(s_report_mutex, portMAX_DELAY);
        uint32_t previous_revision = s_revision;
        xSemaphoreGive(s_report_mutex);
        bool changed = refresh_report();
        xSemaphoreTake(s_report_mutex, portMAX_DELAY);
        uint32_t current_revision = s_revision;
        xSemaphoreGive(s_report_mutex);
        if (current_revision != previous_revision) {
            ESP_LOGD(TAG, "[EG-REPORT-TRACE] revision source_event=%d previous=%" PRIu32
                     " current=%" PRIu32,
                     event.type, previous_revision, current_revision);
        }
        if (changed || event.type == BLE_EVENT_NETDIAG ||
            event.type == BLE_EVENT_ROUTE_PROBE ||
            event.type == BLE_EVENT_REFRESH) {
            notify_snapshot();
        }
    }
}

static void on_connect_event(connect_event_t event, void *ctx)
{
    ble_event_t queued = {0};
    switch (event) {
        case CONNECT_EVENT_LINK_UP: queued.type = BLE_EVENT_LINK_UP; break;
        case CONNECT_EVENT_LINK_DOWN: queued.type = BLE_EVENT_LINK_DOWN; break;
        case CONNECT_EVENT_IP_LOST: queued.type = BLE_EVENT_IP_LOST; break;
        case CONNECT_EVENT_GOT_IP: queued.type = BLE_EVENT_GOT_IP; break;
        case CONNECT_EVENT_GOT_IP6:
        case CONNECT_EVENT_IPV6_CHANGED:
        case CONNECT_EVENT_IP6_LOST: queued.type = BLE_EVENT_REFRESH; break;
        default: return;
    }
    enqueue_event(&queued);
}

static void on_netdiag_report(void *ctx)
{
    ble_event_t event = { .type = BLE_EVENT_NETDIAG };
    enqueue_event(&event);
}

static void on_lldp_neighbor(void *ctx)
{
    ble_event_t event = { .type = BLE_EVENT_LLDP };
    enqueue_event(&event);
}

static void on_route_probe_report(void *ctx)
{
    ble_event_t event = { .type = BLE_EVENT_ROUTE_PROBE };
    enqueue_event(&event);
}

static void on_ptp_report(void *ctx)
{
    ptp_probe_report_t report;
    if (ptp_probe_get_report(&report) != ESP_OK) return;
    TickType_t now = xTaskGetTickCount();
    bool enqueue;
    portENTER_CRITICAL(&s_ptp_callback_mux);
    bool state_changed = !s_ptp_have_state || report.state != s_ptp_last_state;
    enqueue = state_changed || (now - s_ptp_last_update_tick) >= pdMS_TO_TICKS(1000);
    if (enqueue) {
        s_ptp_last_state = report.state;
        s_ptp_have_state = true;
        s_ptp_last_update_tick = now;
    }
    portEXIT_CRITICAL(&s_ptp_callback_mux);
    if (!enqueue) return;
    ble_event_t event = { .type = BLE_EVENT_PTP };
    enqueue_event(&event);
}

static void start_advertising(void);

static bool delete_peer_bond(uint16_t conn_handle)
{
    struct ble_gap_conn_desc desc;
    int rc = ble_gap_conn_find(conn_handle, &desc);
    if (rc != 0) {
        ESP_LOGE(TAG, "Cannot find connection %u to reset stale BLE bond: %d",
                 conn_handle, rc);
        return false;
    }

    rc = ble_store_util_delete_peer(&desc.peer_id_addr);
    if (rc != 0) {
        ESP_LOGE(TAG, "Could not delete stale BLE bond for connection %u: %d",
                 conn_handle, rc);
        return false;
    }
    ESP_LOGW(TAG, "Deleted stale BLE bond for connection %u; reconnect to pair again",
             conn_handle);
    return true;
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                uint16_t previous_conn;
                bool previous_subscribed;
                bool previous_authenticated;
                bool retain_subscription;
                bool retain_authentication;
                bool subscribed_after;
                bool authenticated_after;
                uint16_t subscription_owner;
                uint16_t authentication_owner;
                portENTER_CRITICAL(&s_ble_state_mux);
                previous_conn = s_conn_handle;
                s_connection_generation++;
                previous_subscribed = s_subscribed;
                previous_authenticated = s_authenticated;
                retain_subscription =
                    s_subscription_conn_handle == event->connect.conn_handle;
                retain_authentication =
                    s_authenticated_conn_handle == event->connect.conn_handle;
                s_conn_handle = event->connect.conn_handle;
                s_subscribed = retain_subscription && s_subscribed;
                s_authenticated = retain_authentication && s_authenticated;
                subscribed_after = s_subscribed;
                authenticated_after = s_authenticated;
                subscription_owner = s_subscription_conn_handle;
                authentication_owner = s_authenticated_conn_handle;
                portEXIT_CRITICAL(&s_ble_state_mux);
                update_capture_transport(event->connect.conn_handle);
                ESP_LOGD(TAG, "[EG-REPORT-TRACE] connect event_conn=%u previous_conn=%u "
                         "subscribed_before=%d after=%d subscribed_owner=%u "
                         "authenticated_before=%d after=%d auth_owner=%u",
                         event->connect.conn_handle, previous_conn, previous_subscribed,
                         subscribed_after, subscription_owner,
                         previous_authenticated, authenticated_after,
                         authentication_owner);
                int rc = authenticated_after ? 0 :
                         ble_gap_security_initiate(event->connect.conn_handle);
                if (authenticated_after) {
                    ESP_LOGD(TAG, "[EG-REPORT-TRACE] security already restored conn=%u",
                             event->connect.conn_handle);
                }
                if (rc != 0) {
                    ESP_LOGE(TAG, "Could not initiate authenticated pairing: %d", rc);
                    ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                }
            } else {
                start_advertising();
            }
            return 0;
        case BLE_GAP_EVENT_DISCONNECT:
        {
            ble_ota_on_disconnect(event->disconnect.conn.conn_handle);
            bool previous_subscribed;
            uint16_t active_conn_after;
            bool cleared_active;
            bool subscribed_after;
            portENTER_CRITICAL(&s_ble_state_mux);
            cleared_active = s_conn_handle == event->disconnect.conn.conn_handle;
            previous_subscribed = s_subscribed;
            if (cleared_active) {
                s_connection_generation++;
                s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                s_subscribed = false;
                s_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                s_capture_subscribed = false;
                s_capture_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
                s_authenticated = false;
                s_authenticated_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            }
            active_conn_after = s_conn_handle;
            subscribed_after = s_subscribed;
            portEXIT_CRITICAL(&s_ble_state_mux);
            if (cleared_active) {
                capture_transport_set_ready(false, 0);
                capture_stop_session();
            }
            ESP_LOGD(TAG, "[EG-REPORT-TRACE] reset reason=disconnect event_conn=%u "
                     "cleared_active=%d subscribed_before=%d subscribed_after=%d "
                     "active_conn_after=%u",
                     event->disconnect.conn.conn_handle, cleared_active,
                     previous_subscribed, subscribed_after, active_conn_after);
            static route_probe_report_t probe_report;
            if (route_probe_copy_report(&probe_report) && probe_report.active &&
                probe_report.mode == ROUTE_PROBE_MODE_MTR) {
                esp_err_t stop_err = route_probe_stop();
                if (stop_err != ESP_OK) {
                    ESP_LOGE(TAG, "Could not stop MTR after BLE disconnect: %s",
                             esp_err_to_name(stop_err));
                }
            }
            start_advertising();
            return 0;
        }
        case BLE_GAP_EVENT_SUBSCRIBE:
        {
            ble_ota_on_subscribe(event->subscribe.conn_handle,
                                 event->subscribe.attr_handle,
                                 event->subscribe.cur_notify);
            bool capture_characteristic =
                event->subscribe.attr_handle == s_capture_stream_value_handle;
            bool report_characteristic = event->subscribe.attr_handle == s_report_value_handle;
            bool subscribed_before;
            bool subscribed_after;
            uint16_t active_conn;
            bool subscription_matches;
            uint8_t previous_cccd = (event->subscribe.prev_notify ? 0x01 : 0) |
                                    (event->subscribe.prev_indicate ? 0x02 : 0);
            uint8_t cccd_value = (event->subscribe.cur_notify ? 0x01 : 0) |
                                 (event->subscribe.cur_indicate ? 0x02 : 0);
            portENTER_CRITICAL(&s_ble_state_mux);
            subscribed_before = s_subscribed;
            active_conn = s_conn_handle;
            subscription_matches = active_conn == BLE_HS_CONN_HANDLE_NONE ||
                                   active_conn == event->subscribe.conn_handle;
            if (report_characteristic && subscription_matches) {
                s_subscribed = event->subscribe.cur_notify;
                s_subscription_conn_handle = event->subscribe.conn_handle;
            }
            if (capture_characteristic && subscription_matches) {
                s_capture_subscribed = event->subscribe.cur_notify;
                s_capture_subscription_conn_handle = event->subscribe.cur_notify ?
                    event->subscribe.conn_handle : BLE_HS_CONN_HANDLE_NONE;
            }
            subscribed_after = s_subscribed;
            portEXIT_CRITICAL(&s_ble_state_mux);
            if (capture_characteristic && subscription_matches) {
                if (event->subscribe.cur_notify) {
                    update_capture_transport(event->subscribe.conn_handle);
                } else {
                    capture_transport_set_ready(false, 0);
                    capture_stop_session();
                }
            }
            ESP_LOGD(TAG, "[EG-REPORT-TRACE] subscribe callback_ran=1 event_conn=%u "
                     "active_conn=%u report_uuid=7B9E4D4E-1A6B-4E81-9A6D-454748000002 "
                     "report_value_handle=%u event_value_handle=%u report_characteristic=%d "
                     "cccd_before=0x%02x cccd=0x%02x "
                     "notify_before=%d notify=%d indicate_before=%d indicate=%d "
                     "state_updated=%d notifications_enabled_before=%d after=%d",
                     event->subscribe.conn_handle, active_conn, s_report_value_handle,
                     event->subscribe.attr_handle, report_characteristic,
                     previous_cccd, cccd_value, event->subscribe.prev_notify,
                     event->subscribe.cur_notify, event->subscribe.prev_indicate,
                     event->subscribe.cur_indicate,
                     report_characteristic && subscription_matches,
                     subscribed_before, subscribed_after);
            if (report_characteristic) {
                if (event->subscribe.cur_notify) {
                    ble_event_t queued = { .type = BLE_EVENT_REFRESH };
                    enqueue_event(&queued);
                }
            }
            return 0;
        }
        case BLE_GAP_EVENT_ENC_CHANGE: {
            struct ble_gap_conn_desc desc;
            int find_rc = ble_gap_conn_find(event->enc_change.conn_handle, &desc);
            bool secure = find_rc == 0 &&
                          desc.sec_state.encrypted && desc.sec_state.authenticated &&
                          desc.sec_state.bonded;
            bool current_connection;
            uint16_t active_conn;
            portENTER_CRITICAL(&s_ble_state_mux);
            active_conn = s_conn_handle;
            current_connection = s_conn_handle == event->enc_change.conn_handle;
            bool pending_connection = s_conn_handle == BLE_HS_CONN_HANDLE_NONE && secure;
            if (current_connection || pending_connection) {
                s_authenticated = secure;
                s_authenticated_conn_handle = event->enc_change.conn_handle;
            }
            portEXIT_CRITICAL(&s_ble_state_mux);
            ESP_LOGD(TAG, "[EG-REPORT-TRACE] security event_conn=%u active_conn=%u "
                     "status=%d current=%d pending=%d live_secure=%d",
                     event->enc_change.conn_handle, active_conn,
                     event->enc_change.status, current_connection,
                     pending_connection, secure);
            if (secure && (current_connection || pending_connection)) {
                update_capture_transport(event->enc_change.conn_handle);
                ble_event_t queued = { .type = BLE_EVENT_REFRESH };
                enqueue_event(&queued);
            } else {
                if (current_connection) {
                    capture_transport_set_ready(false, 0);
                    capture_stop_session();
                }
                ESP_LOGW(TAG, "BLE security unavailable: status=%d conn_find=%d "
                         "current_connection=%d encrypted=%d authenticated=%d bonded=%d",
                         event->enc_change.status, find_rc,
                         current_connection,
                         find_rc == 0 && desc.sec_state.encrypted,
                         find_rc == 0 && desc.sec_state.authenticated,
                         find_rc == 0 && desc.sec_state.bonded);
                if (current_connection &&
                    event->enc_change.status == BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING)) {
                    delete_peer_bond(event->enc_change.conn_handle);
                    ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                }
            }
            return 0;
        }
        case BLE_GAP_EVENT_MTU:
            update_capture_transport(event->mtu.conn_handle);
            return 0;
        case BLE_GAP_EVENT_REPEAT_PAIRING:
            if (delete_peer_bond(event->repeat_pairing.conn_handle)) {
                return BLE_GAP_REPEAT_PAIRING_RETRY;
            }
            return BLE_HS_EAPP;
        case BLE_GAP_EVENT_PASSKEY_ACTION: {
            struct ble_sm_io io = {0};
            if (event->passkey.params.action != BLE_SM_IOACT_DISP) {
                ESP_LOGE(TAG, "Unexpected BLE passkey action %d", event->passkey.params.action);
                return BLE_HS_EAPP;
            }
            io.action = BLE_SM_IOACT_DISP;
            io.passkey = s_passkey;
            int rc = ble_sm_inject_io(event->passkey.conn_handle, &io);
            if (rc != 0) ESP_LOGE(TAG, "Could not set BLE passkey: %d", rc);
            return rc;
        }
        default:
            return 0;
    }
}

static void advertise(void)
{
    size_t advertised_len = advertised_name_length(s_device_name);
    if (!valid_device_name(s_device_name, strlen(s_device_name)) ||
        (advertised_len < strlen(s_device_name) &&
         !valid_device_name(s_device_name, advertised_len))) {
        ESP_LOGE(TAG, "Refusing to advertise invalid device name");
        return;
    }
    uint8_t addr_type;
    int rc = ble_hs_id_infer_auto(0, &addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "Could not infer BLE address type: %d", rc);
        return;
    }

    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.appearance = 0x0500;
    fields.appearance_is_present = 1;
    fields.uuids128 = (ble_uuid128_t *)&s_service_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "Could not set BLE advertising fields: %d", rc);
        return;
    }

    struct ble_hs_adv_fields response = {0};
    response.name = (const uint8_t *)s_device_name;
    response.name_len = advertised_len;
    response.name_is_complete = response.name_len == strlen(s_device_name);
    rc = ble_gap_adv_rsp_set_fields(&response);
    if (rc != 0) {
        ESP_LOGE(TAG, "Could not set BLE scan response: %d", rc);
        return;
    }

    struct ble_gap_adv_params params = {0};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0) ESP_LOGE(TAG, "Could not start BLE advertising: %d", rc);
    else if (s_advertising_ready) xSemaphoreGive(s_advertising_ready);
}

static void start_advertising(void)
{
    advertise();
}

static void on_host_reset(int reason)
{
    ESP_LOGE(TAG, "NimBLE host reset: %d", reason);
    uint16_t old_conn;
    portENTER_CRITICAL(&s_ble_state_mux);
    old_conn = s_conn_handle;
    s_connection_generation++;
    s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_subscribed = false;
    s_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_authenticated = false;
    s_authenticated_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    s_capture_subscribed = false;
    s_capture_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    portEXIT_CRITICAL(&s_ble_state_mux);
    if (old_conn != BLE_HS_CONN_HANDLE_NONE) ble_ota_on_disconnect(old_conn);
    capture_transport_set_ready(false, 0);
    capture_stop_session();
}

static void on_host_sync(void)
{
    uint16_t status_def_handle = 0;
    uint16_t status_value_handle = 0;
    uint16_t stream_def_handle = 0;
    uint16_t stream_value_handle = 0;
    int status_rc = ble_gatts_find_chr(&s_service_uuid.u, &s_capture_status_uuid.u,
                                       &status_def_handle, &status_value_handle);
    int stream_rc = ble_gatts_find_chr(&s_service_uuid.u, &s_capture_stream_uuid.u,
                                       &stream_def_handle, &stream_value_handle);
    if (status_rc != 0 || stream_rc != 0 || status_value_handle == 0 ||
        stream_value_handle == 0 || stream_value_handle != s_capture_stream_value_handle ||
        status_value_handle != s_capture_status_value_handle) {
        ESP_LOGE(TAG, "Capture GATT database incomplete: status rc=%d value_handle=%u "
                 "registered=%u stream rc=%d value_handle=%u registered=%u; not advertising",
                 status_rc, status_value_handle, s_capture_status_value_handle,
                 stream_rc, stream_value_handle, s_capture_stream_value_handle);
        return;
    }

    ESP_LOGD(TAG, "Capture GATT ready service=7B9E4D4E-1A6B-4E81-9A6D-454748000001 "
             "status=7B9E4D4E-1A6B-4E81-9A6D-454748000005 value_handle=%u "
             "stream=7B9E4D4E-1A6B-4E81-9A6D-454748000006 value_handle=%u",
             status_value_handle, stream_value_handle);

    /* Static GATT definitions can change across firmware upgrades. Ask bonded
     * clients with a persisted Service Changed subscription to rediscover. */
    ble_svc_gatt_changed(1, UINT16_MAX);
    start_advertising();
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_gatt_start(void)
{
    esp_log_level_set(TAG, ESP_LOG_INFO);
    esp_log_level_set("NimBLE", ESP_LOG_WARN);
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    err = nimble_port_init();
    if (err != ESP_OK) return err;

    s_event_queue = xQueueCreate(16, sizeof(ble_event_t));
    if (!s_event_queue) return ESP_ERR_NO_MEM;
    s_advertising_ready = xSemaphoreCreateBinary();
    if (!s_advertising_ready) {
        vQueueDelete(s_event_queue);
        s_event_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_report_mutex = xSemaphoreCreateMutex();
    if (!s_report_mutex) {
        vQueueDelete(s_event_queue);
        s_event_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    err = ble_ota_init();
    if (err != ESP_OK) return err;
    int appearance_rc = ble_svc_gap_device_appearance_set(0x0500);
    if (appearance_rc != 0) return ESP_FAIL;
    err = load_identity();
    if (err != ESP_OK) return err;
    lldp_set_system_name(s_device_name);
    int rc = ble_svc_gap_device_name_set(s_device_name);
    if (rc == 0) rc = ble_gatts_count_cfg(s_services);
    if (rc == 0) rc = ble_gatts_add_svcs(s_services);
    if (rc == 0) rc = ble_gatts_count_cfg(ble_ota_gatt_service());
    if (rc == 0) rc = ble_gatts_add_svcs(ble_ota_gatt_service());
    if (rc != 0) return ESP_FAIL;

    ble_hs_cfg.reset_cb = on_host_reset;
    ble_hs_cfg.sync_cb = on_host_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();

    if (!refresh_report()) return ESP_ERR_NO_MEM;
    TaskHandle_t report_task_handle = NULL;
    if (xTaskCreate(report_task, "ble_report", 8192, NULL, 5,
                    &report_task_handle) != pdPASS) {
        vSemaphoreDelete(s_report_mutex);
        vQueueDelete(s_event_queue);
        s_report_mutex = NULL;
        s_event_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(capture_stream_task, "ble_capture", CAPTURE_TASK_STACK_SIZE,
                    NULL, 4, NULL) != pdPASS) {
        vTaskDelete(report_task_handle);
        vSemaphoreDelete(s_report_mutex);
        vQueueDelete(s_event_queue);
        s_report_mutex = NULL;
        s_event_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    err = connect_register_event_cb(on_connect_event, NULL);
    if (err == ESP_OK) err = netdiag_register_report_cb(on_netdiag_report, NULL);
    if (err == ESP_OK) err = lldp_register_neighbor_cb(on_lldp_neighbor, NULL);
    if (err == ESP_OK) err = route_probe_register_report_cb(on_route_probe_report, NULL);
    if (err == ESP_OK) ptp_probe_register_update_cb(on_ptp_report, NULL);
    if (err != ESP_OK) return err;

    nimble_port_freertos_init(host_task);
    return ESP_OK;
}

esp_err_t ble_gatt_wait_ready(uint32_t timeout_ms)
{
    if (!s_advertising_ready) return ESP_ERR_INVALID_STATE;
    return xSemaphoreTake(s_advertising_ready, pdMS_TO_TICKS(timeout_ms)) == pdTRUE ?
           ESP_OK : ESP_ERR_TIMEOUT;
}
