#include "esp_log_level.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "ble_gatt.h"
#include "report.h"
#include "identity.h"
#include "capture_stream.h"
#include "ble_ota.h"
#include "capture.h"
#include "connect.h"
#include "diag_cmd.h"
#include "lldp.h"
#include "netdiag.h"
#include "route_probe.h"
#include "ptp_probe.h"
#include <stdlib.h>
#include "esp_log.h"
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

#define COMMAND_MAX 264
/* Reserve room for NimBLE call depth and interrupt headroom while streaming. */
#define CAPTURE_TASK_STACK_SIZE 8192

void ble_store_config_init(void);

static const char *TAG = "ble_gatt";
static const ble_uuid128_t s_service_uuid =
    BLE_UUID128_INIT(0x01, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_report_uuid =
    BLE_UUID128_INIT(0x0c, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_command_uuid =
    BLE_UUID128_INIT(0x03, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_refresh_uuid =
    BLE_UUID128_INIT(0x0d, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_capture_status_uuid =
    BLE_UUID128_INIT(0x05, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);
static const ble_uuid128_t s_capture_stream_uuid =
    BLE_UUID128_INIT(0x06, 0x00, 0x00, 0x48, 0x47, 0x45, 0x6d, 0x9a,
                     0x81, 0x4e, 0x6b, 0x1a, 0x4e, 0x4d, 0x9e, 0x7b);

// Coalesce repeated publications without blocking callbacks or dropping a full queue.
#define BIT_SECTION(id) (1U << (id))
#define ALL_SECTIONS ((1U << REPORT_COUNT) - 2U)
#define FORCE_SHIFT 10
#define REAUTH (1U << 24)
#define RESET_REPORT (1U << 25)

static TaskHandle_t s_report_task;
static uint32_t s_reauth_generation;
static SemaphoreHandle_t s_advertising_ready;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_authenticated_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_report_value_handle;
static uint16_t s_refresh_value_handle;
static uint16_t s_capture_status_value_handle;
static uint16_t s_capture_stream_value_handle;
static bool s_subscribed;
static bool s_authenticated;
static bool s_capture_subscribed;
static uint16_t s_capture_subscription_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint32_t s_connection_generation;
static portMUX_TYPE s_ble_state_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_identity_mutex;
static portMUX_TYPE s_ptp_callback_mux = portMUX_INITIALIZER_UNLOCKED;
static TickType_t s_ptp_last_update_tick;
static ptp_probe_state_t s_ptp_last_state;
static bool s_ptp_have_state;
static char s_device_name[DEVICE_NAME_MAX + 1];
static uint32_t s_passkey = BLE_SHARED_PASSKEY;

static int command_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg);
static int refresh_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg);
static int capture_status_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg);
static int notify_only_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg);

static const struct ble_gatt_chr_def s_characteristics[] = {
    {
        .uuid = &s_report_uuid.u,
        .access_cb = notify_only_access,
        .flags = BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &s_report_value_handle,
    },
    {
        .uuid = &s_command_uuid.u,
        .access_cb = command_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC |
                 BLE_GATT_CHR_F_WRITE_AUTHEN,
    },
    {
        .uuid = &s_refresh_uuid.u,
        .access_cb = refresh_access,
        .val_handle = &s_refresh_value_handle,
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
        .access_cb = notify_only_access,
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

static void request_reauthentication(void)
{
    portENTER_CRITICAL(&s_ble_state_mux);
    s_reauth_generation = s_connection_generation;
    portEXIT_CRITICAL(&s_ble_state_mux);
    xTaskNotify(s_report_task, REAUTH, eSetBits);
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
        xTaskNotify(s_report_task, BIT_SECTION(REPORT_IDENTITY) << FORCE_SHIFT, eSetBits);
        return 0;
    }
    if (!strncmp(command, "set_name ", 9) || !strncmp(command, "set_pin ", 8) ||
        !strncmp(command, "set_name_pin ", 13)) {
        int result = update_identity(command, command_len, s_device_name, &s_passkey, s_identity_mutex);
        if (!result) request_reauthentication();
        return result;
    }

    static const char *const prefixes[] = {
        [TARGET_PING4] = "set_ping4 ", [TARGET_PING6] = "set_ping6 ", [TARGET_DNS80] = "set_dns80 ",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        size_t len = strlen(prefixes[i]);
        if (strncmp(command, prefixes[i], len)) continue;
        esp_err_t err = netdiag_set_target(i, command + len);
        if (err == ESP_ERR_INVALID_ARG) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        if (err != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
        xTaskNotify(s_report_task, BIT_SECTION(REPORT_IDENTITY) << FORCE_SHIFT, eSetBits);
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

static int refresh_access(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!connection_is_secure(conn_handle, NULL)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    portENTER_CRITICAL(&s_ble_state_mux);
    bool subscribed = s_conn_handle == conn_handle && s_subscribed &&
                      s_subscription_conn_handle == conn_handle && s_authenticated;
    portEXIT_CRITICAL(&s_ble_state_mux);
    if (!subscribed) return BLE_ATT_ERR_INSUFFICIENT_RES;
    uint8_t bytes[2];
    if (OS_MBUF_PKTLEN(ctxt->om) != sizeof(bytes) ||
        os_mbuf_copydata(ctxt->om, 0, sizeof(bytes), bytes) != 0)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (!report_request(bytes, sizeof(bytes))) return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    uint32_t mask = bytes[1] == REPORT_ALL ? ALL_SECTIONS : BIT_SECTION(bytes[1]);
    xTaskNotify(s_report_task, mask << FORCE_SHIFT, eSetBits);
    return 0;
}

static int capture_status_access(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    if (!connection_is_secure(conn_handle, NULL)) return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;

    capture_status_t status;
    if (capture_copy_status(&status) != ESP_OK) return BLE_ATT_ERR_UNLIKELY;
    uint8_t value[CAPTURE_STATUS_SIZE];
    encode_capture_status(value, &status);
    return os_mbuf_append(ctxt->om, value, sizeof(value)) == 0 ?
           0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int notify_only_access(uint16_t conn_handle, uint16_t attr_handle,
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

bool capture_link_snapshot(uint16_t *conn_handle, uint32_t *generation, uint16_t *mtu)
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

bool capture_link_still_valid(uint16_t conn_handle, uint32_t generation,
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

// Only the report worker owns cached bytes and transfer cursors.
typedef struct {
    uint8_t *bytes;
    uint32_t revision;
    size_t total, offset;
} section_cache_t;

static section_cache_t s_cache[REPORT_COUNT];

static bool prepare_section(report_section_t id, bool force)
{
    section_cache_t *cache = &s_cache[id];
    char name[sizeof(s_device_name)] = {0};
    if (id == REPORT_IDENTITY) {
        xSemaphoreTake(s_identity_mutex, portMAX_DELAY);
        memcpy(name, s_device_name, sizeof(name));
        xSemaphoreGive(s_identity_mutex);
    }
    const uint8_t *bytes;
    size_t total = report_encode(id, name, &bytes);
    if (!total) return false;
    bool changed = total != cache->total || memcmp(bytes, cache->bytes, total) != 0;
    if (changed) {
        uint8_t *copy = realloc(cache->bytes, total);
        if (!copy) return false;
        memcpy(copy, bytes, total);
        cache->bytes = copy;
        cache->total = total;
        if (!++cache->revision) ++cache->revision;
    }
    cache->offset = changed || force ? 0 : cache->total;
    return true;
}

static bool subscription_ready(uint16_t conn, uint32_t generation)
{
    portENTER_CRITICAL(&s_ble_state_mux);
    bool ready = s_connection_generation == generation && s_conn_handle == conn &&
                 conn != BLE_HS_CONN_HANDLE_NONE && s_authenticated && s_subscribed &&
                 s_subscription_conn_handle == conn && s_authenticated_conn_handle == conn;
    portEXIT_CRITICAL(&s_ble_state_mux);
    return ready;
}

static void report_task(void *arg)
{
    uint32_t dirty = 0, force = 0, active = 0;
    uint32_t generation = 0;
    uint16_t last_mtu = 0;
    connect_context_t previous = {0};
    unsigned cursor = REPORT_CONNECTION;
    uint32_t priority = 0;
    uint8_t frame[REPORT_FRAME_MAX];
    for (;;) {
        uint32_t events = 0;
        TickType_t wait = (active || dirty) ? 0 : pdMS_TO_TICKS(3000);
        if (!xTaskNotifyWait(0, UINT32_MAX, &events, wait) && wait)
            events = BIT_SECTION(REPORT_CONNECTION) | BIT_SECTION(REPORT_PTP);

        portENTER_CRITICAL(&s_ble_state_mux);
        uint16_t conn = s_conn_handle;
        uint32_t current = s_connection_generation;
        uint32_t reauth = s_reauth_generation;
        portEXIT_CRITICAL(&s_ble_state_mux);
        if ((events & REAUTH) && reauth == current) {
            vTaskDelay(pdMS_TO_TICKS(250));
            portENTER_CRITICAL(&s_ble_state_mux);
            bool same = s_conn_handle == conn && current == s_connection_generation;
            portEXIT_CRITICAL(&s_ble_state_mux);
            if (same) ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            continue;
        }

        uint16_t mtu;
        if (!subscription_ready(conn, current) || !connection_is_secure(conn, &mtu) || mtu < 23) {
            active = dirty = force = 0;
            last_mtu = 0;
            continue;
        }
        if (generation != current || last_mtu != mtu || (events & RESET_REPORT)) {
            generation = current;
            last_mtu = mtu;
            dirty = force = ALL_SECTIONS;
            priority = BIT_SECTION(REPORT_CONNECTION) | BIT_SECTION(REPORT_IDENTITY);
            active = 0;
            cursor = REPORT_CONNECTION;
        }
        force |= (events >> FORCE_SHIFT) & ALL_SECTIONS;
        dirty |= (events & ALL_SECTIONS) | force;

        connect_context_t context = connect_snapshot(NULL, NULL);
        uint32_t invalidate = 0;
        if (context.link_id != previous.link_id || context.last_link_id != previous.last_link_id)
            invalidate = ALL_SECTIONS & ~BIT_SECTION(REPORT_IDENTITY);
        if (context.ipv4_id != previous.ipv4_id)
            invalidate |= BIT_SECTION(REPORT_IPV4) | BIT_SECTION(REPORT_OPTIONS) | BIT_SECTION(REPORT_PTP);
        if (context.ipv6_id != previous.ipv6_id) invalidate |= BIT_SECTION(REPORT_IPV6);
        if (invalidate || context.enabled != previous.enabled) {
            invalidate |= BIT_SECTION(REPORT_CONNECTION);
            priority |= BIT_SECTION(REPORT_CONNECTION);
            dirty |= invalidate;
            force |= active & invalidate;
            active &= ~invalidate;
            cursor = REPORT_CONNECTION;
        }
        previous = context;
        if (!(dirty | active)) continue;

        // Advance one frame per turn. New sections can interrupt a long route.
        // Finish context first on initial sync and invalidation. Regular refreshes
        // take turns with other sources, even under frequent lease updates.
        if (priority & (dirty | active) & BIT_SECTION(REPORT_CONNECTION)) cursor = REPORT_CONNECTION;
        else if (priority & (dirty | active) & BIT_SECTION(REPORT_IDENTITY)) cursor = REPORT_IDENTITY;
        while (!((dirty | active) & BIT_SECTION(cursor))) {
            if (++cursor == REPORT_COUNT) cursor = REPORT_CONNECTION;
        }
        report_section_t id = cursor;
        if (++cursor == REPORT_COUNT) cursor = REPORT_CONNECTION;
        uint32_t bit = BIT_SECTION(id);
        section_cache_t *cache = &s_cache[id];
        if (!(active & bit)) {
            if (!prepare_section(id, (force & bit) != 0)) {
                ESP_LOGW(TAG, "Could not encode section %u", id);
                priority &= ~bit;
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            dirty &= ~bit;
            force &= ~bit;
            if (cache->offset == cache->total) {
                priority &= ~bit;
                continue;
            }
            active |= bit;
        }
        size_t length = report_frame(frame, mtu, id, cache->revision, cache->bytes,
                                     cache->total, cache->offset);
        if (!length) continue;
        connect_context_t latest = connect_snapshot(NULL, NULL);
        if (latest.link_id != context.link_id || latest.last_link_id != context.last_link_id ||
            latest.ipv4_id != context.ipv4_id ||
            latest.ipv6_id != context.ipv6_id || latest.enabled != context.enabled) continue;
        uint16_t send_mtu;
        if (!connection_is_secure(conn, &send_mtu) || send_mtu != mtu ||
            !subscription_ready(conn, generation)) continue;
        int rc = send_notification(conn, frame, length);
        if (rc != 0) {
            if (rc != BLE_HS_ENOMEM && rc != BLE_HS_EAGAIN && rc != BLE_HS_EBUSY) {
                ESP_LOGW(TAG, "Section %u notification failed: %d", id, rc);
                active &= ~bit;
                priority &= ~bit;
                continue;
            }
            vTaskDelay(pdMS_TO_TICKS(20) + 1);
            continue;
        }
        if (!cache->offset) ESP_LOGD(TAG, "Sending section %u rev %" PRIu32 " (%u bytes)", id, cache->revision, (unsigned)cache->total);
        cache->offset += length - REPORT_HEADER;
        if (cache->offset == cache->total) {
            active &= ~bit;
            priority &= ~bit;
        }
    }
}

static void on_connect_event(connect_event_t event, void *ctx)
{
    xTaskNotify(s_report_task, BIT_SECTION(REPORT_CONNECTION) | BIT_SECTION(REPORT_OPTIONS), eSetBits);
}

static void on_netdiag_report(void *ctx)
{
    xTaskNotify(s_report_task, BIT_SECTION(REPORT_IPV4) | BIT_SECTION(REPORT_IPV6), eSetBits);
}

static void on_lldp_neighbor(void *ctx)
{
    xTaskNotify(s_report_task, BIT_SECTION(REPORT_LLDP), eSetBits);
}

static void on_route_probe_report(void *ctx)
{
    xTaskNotify(s_report_task, BIT_SECTION(REPORT_ROUTE), eSetBits);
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
    xTaskNotify(s_report_task, BIT_SECTION(REPORT_PTP), eSetBits);
}

static void advertise(void);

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
                xTaskNotify(s_report_task, RESET_REPORT, eSetBits);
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
                advertise();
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
            if (!cleared_active) return 0;
            // The route worker owns the active mode check under its mutex.
            esp_err_t stop_err = route_probe_stop();
            if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE)
                ESP_LOGE(TAG, "Could not stop MTR after BLE disconnect: %s", esp_err_to_name(stop_err));
            advertise();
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
                     "active_conn=%u report_uuid=7B9E4D4E-1A6B-4E81-9A6D-45474800000C "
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
            if (report_characteristic && subscription_matches && event->subscribe.cur_notify)
                xTaskNotify(s_report_task, RESET_REPORT, eSetBits);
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
                xTaskNotify(s_report_task, RESET_REPORT, eSetBits);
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
            xTaskNotify(s_report_task, RESET_REPORT, eSetBits);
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
    uint16_t report_def, report_value, refresh_def, refresh_value;
    if (ble_gatts_find_chr(&s_service_uuid.u, &s_report_uuid.u, &report_def, &report_value) ||
        ble_gatts_find_chr(&s_service_uuid.u, &s_refresh_uuid.u, &refresh_def, &refresh_value) ||
        !report_value || report_value != s_report_value_handle ||
        !refresh_value || refresh_value != s_refresh_value_handle) {
        ESP_LOGE(TAG, "Report v3 characteristics unavailable");
        return;
    }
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
    advertise();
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
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) return err;

    s_advertising_ready = xSemaphoreCreateBinary();
    if (!s_advertising_ready) {
        return ESP_ERR_NO_MEM;
    }
    s_identity_mutex = xSemaphoreCreateMutex();
    if (!s_identity_mutex) {
        vSemaphoreDelete(s_advertising_ready);
        s_advertising_ready = NULL;
        return ESP_ERR_NO_MEM;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    err = ble_ota_init();
    if (err != ESP_OK) return err;
    int appearance_rc = ble_svc_gap_device_appearance_set(0x0500);
    if (appearance_rc != 0) return ESP_FAIL;
    err = load_identity(s_device_name, &s_passkey);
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

    if (xTaskCreate(report_task, "ble_report", 8192, NULL, 5,
                    &s_report_task) != pdPASS) {
        vSemaphoreDelete(s_identity_mutex);
        s_identity_mutex = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(capture_stream_task, "ble_capture", CAPTURE_TASK_STACK_SIZE,
                    &s_capture_stream_value_handle, 4, NULL) != pdPASS) {
        vTaskDelete(s_report_task);
        vSemaphoreDelete(s_identity_mutex);
        s_identity_mutex = NULL;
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
