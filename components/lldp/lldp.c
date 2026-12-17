#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_eth.h"
#include "lwip/prot/ethernet.h"
#include "esp_vfs_l2tap.h"
#include "lldp_tlv.h"
#include "lldp_proto.h"
#include "connect.h"
#include "lldp.h"

static const char *TAG = "lldp";
static int s_l2tap_fd = -1;
static lldp_neighbor_t s_neighbor;
static int64_t s_neighbor_expires_us;
static portMUX_TYPE s_neighbor_mux = portMUX_INITIALIZER_UNLOCKED;
static lldp_neighbor_cb_t s_neighbor_cb;
static void *s_neighbor_cb_ctx;
static char s_system_name[LLDP_SYSTEM_NAME_MAX + 1] = "EtherGallop";
static TaskHandle_t s_rx_task = NULL;
static TaskHandle_t s_tx_task = NULL;
static bool s_tasks_started = false;
static esp_timer_handle_t s_expiry_timer;

void lldp_set_system_name(const char *name)
{
    if (!name) return;
    portENTER_CRITICAL(&s_neighbor_mux);
    size_t len = strnlen(name, LLDP_SYSTEM_NAME_MAX);
    memcpy(s_system_name, name, len);
    s_system_name[len] = '\0';
    portEXIT_CRITICAL(&s_neighbor_mux);
    if (s_tx_task && s_tasks_started) xTaskNotifyGive(s_tx_task);
}

static void lldp_notify_neighbor_updated(void)
{
    lldp_neighbor_cb_t cb;
    void *ctx;
    portENTER_CRITICAL(&s_neighbor_mux);
    cb = s_neighbor_cb;
    ctx = s_neighbor_cb_ctx;
    portEXIT_CRITICAL(&s_neighbor_mux);
    if (cb) cb(ctx);
}

void lldp_copy_neighbor(lldp_neighbor_t *neighbor)
{
    if (!neighbor) return;
    portENTER_CRITICAL(&s_neighbor_mux);
    *neighbor = s_neighbor;
    portEXIT_CRITICAL(&s_neighbor_mux);
}

esp_err_t lldp_register_neighbor_cb(lldp_neighbor_cb_t cb, void *ctx)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    bool replay;
    portENTER_CRITICAL(&s_neighbor_mux);
    if (s_neighbor_cb) {
        portEXIT_CRITICAL(&s_neighbor_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_neighbor_cb = cb;
    s_neighbor_cb_ctx = ctx;
    replay = s_neighbor.valid;
    portEXIT_CRITICAL(&s_neighbor_mux);
    if (replay) cb(ctx);
    return ESP_OK;
}

static void lldp_clear_neighbor(void)
{
    bool changed;
    portENTER_CRITICAL(&s_neighbor_mux);
    changed = s_neighbor.valid;
    memset(&s_neighbor, 0, sizeof(s_neighbor));
    s_neighbor_expires_us = 0;
    portEXIT_CRITICAL(&s_neighbor_mux);
    if (changed) lldp_notify_neighbor_updated();
}

static void lldp_expiry_timer_cb(void *arg)
{
    bool expired = false;
    int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_neighbor_mux);
    if (s_neighbor.valid && now_us >= s_neighbor_expires_us) {
        memset(&s_neighbor, 0, sizeof(s_neighbor));
        s_neighbor_expires_us = 0;
        expired = true;
    }
    portEXIT_CRITICAL(&s_neighbor_mux);
    if (expired) lldp_notify_neighbor_updated();
}

static void lldp_publish_neighbor(const lldp_neighbor_t *neighbor)
{
    int64_t expires_us = esp_timer_get_time() + (int64_t)neighbor->ttl_s * 1000000;
    portENTER_CRITICAL(&s_neighbor_mux);
    s_neighbor = *neighbor;
    s_neighbor_expires_us = expires_us;
    portEXIT_CRITICAL(&s_neighbor_mux);
    lldp_notify_neighbor_updated();
}

/* ============================================================
 * RX: TLV walk / parse
 * ============================================================ */
static const lldp_org_specific_hdr_t *ieee8021_tlv(const lldp_tlv_t *tlv)
{
    if (tlv->type != LLDP_TLV_ORG_SPECIFIC || tlv->length < sizeof(lldp_org_specific_hdr_t)) return NULL;
    const lldp_org_specific_hdr_t *org = (const lldp_org_specific_hdr_t *)tlv->value;
    return org->oui[0] == 0x00 && org->oui[1] == 0x80 && org->oui[2] == 0xc2 ? org : NULL;
}

// The PVID can follow the names. Prefer its name, falling back to the first valid one.
static void parse_vlan_names(lldp_reader_t reader, lldp_neighbor_t *neighbor)
{
    lldp_tlv_t tlv;
    while (lldp_next(&reader, &tlv) && tlv.type != LLDP_TLV_END) {
        const lldp_org_specific_hdr_t *org = ieee8021_tlv(&tlv);
        if (!org || org->subtype != IEEE8021_SUBTYPE_VLAN_NAME) continue;
        const ieee8021_vlan_name_t *vname = (const ieee8021_vlan_name_t *)org->data;
        size_t header = sizeof(*org) + sizeof(*vname);
        if (tlv.length < header || !vname->name_len || vname->name_len > sizeof(neighbor->vlan_name) ||
            tlv.length != header + vname->name_len) continue;
        uint16_t vid = ntohs(vname->vid);
        ESP_LOGI(TAG, "LLDP VLAN %u present on port: \"%.*s\"", vid, (int)vname->name_len,
                 (const char *)vname->name);
        if (!neighbor->vlan_name_len || (neighbor->pvid_present && vid == neighbor->pvid)) {
            neighbor->vlan_name_len = vname->name_len;
            memcpy(neighbor->vlan_name, vname->name, vname->name_len);
        }
    }
}

static void process_lldpdu(const uint8_t *buf, int len)
{
    lldp_neighbor_t neighbor = { .link_id = connect_snapshot(NULL, NULL).link_id };
    bool have_chassis = false;
    bool have_port = false;
    bool have_ttl = false;
    lldp_reader_t r = { .data = buf, .remaining = len };
    lldp_reader_t frame = r;

    lldp_tlv_t tlv;
    while (lldp_next(&r, &tlv)) {
        if (tlv.type == LLDP_TLV_END) break;

        switch (tlv.type) {
            case LLDP_TLV_CHASSIS_ID:
                have_chassis = tlv.length > 0;
                break;
            case LLDP_TLV_PORT_ID:
                have_port = tlv.length > 0;
                break;
            case LLDP_TLV_TTL:
                if (tlv.length == sizeof(uint16_t)) {
                    uint16_t ttl;
                    memcpy(&ttl, tlv.value, sizeof(ttl));
                    neighbor.ttl_s = ntohs(ttl);
                    have_ttl = true;
                }
                break;
            case LLDP_TLV_PORT_DESC: {
                int n = tlv.length < sizeof(neighbor.port_description) - 1 ?
                        tlv.length : sizeof(neighbor.port_description) - 1;
                memcpy(neighbor.port_description, tlv.value, n);
                ESP_LOGI(TAG, "LLDP Port Description: %s", neighbor.port_description);
                break;
            }
            case LLDP_TLV_SYSTEM_NAME: {
                int n = tlv.length < sizeof(neighbor.system_name) - 1 ?
                        tlv.length : sizeof(neighbor.system_name) - 1;
                memcpy(neighbor.system_name, tlv.value, n);
                ESP_LOGI(TAG, "LLDP System Name: %s", neighbor.system_name);
                break;
            }
            case LLDP_TLV_SYSTEM_DESC: {
                int n = tlv.length < sizeof(neighbor.system_description) - 1 ?
                        tlv.length : sizeof(neighbor.system_description) - 1;
                memcpy(neighbor.system_description, tlv.value, n);
                ESP_LOGI(TAG, "LLDP System Description: %s", neighbor.system_description);
                break;
            }
            case LLDP_TLV_ORG_SPECIFIC: {
                const lldp_org_specific_hdr_t *org = ieee8021_tlv(&tlv);
                if (org && org->subtype == IEEE8021_SUBTYPE_PORT_VLAN_ID &&
                    tlv.length >= sizeof(*org) + sizeof(ieee8021_port_vlan_id_t)) {
                    const ieee8021_port_vlan_id_t *vlan = (const ieee8021_port_vlan_id_t *)org->data;
                    neighbor.pvid = ntohs(vlan->pvid);
                    neighbor.pvid_present = true;
                    ESP_LOGI(TAG, "LLDP Native/Untagged VLAN (PVID): %u", neighbor.pvid);
                }
                break;
            }
            default:
                break; // chassis ID, port ID, TTL, mgmt addr -- not requested
        }
    }

    if (have_chassis && have_port && have_ttl) {
        if (neighbor.ttl_s == 0) {
            lldp_clear_neighbor();
        } else {
            parse_vlan_names(frame, &neighbor);
            neighbor.valid = true;
            lldp_publish_neighbor(&neighbor);
        }
    }
}

static void lldp_rx_task(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    uint8_t buf[512];
    ESP_LOGI(TAG, "Listening for LLDP frames...");
    for (;;) {
        int n = read(s_l2tap_fd, buf, sizeof(buf));
        if (n > 14) {
            process_lldpdu(buf + 14, n - 14); // skip 14-byte Eth header
        }
    }
}

/* ============================================================
 * TX: periodic advertisement
 * ============================================================ */
#define LLDP_TX_INTERVAL_SEC 30
#define LLDP_TTL_SEC         120 // convention: ~4x the transmit interval

static void lldp_tx_task(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    esp_eth_handle_t eth_handle = (esp_eth_handle_t)arg;
    uint8_t our_mac[6];
    esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, our_mac);

    /* Ethernet minimum frame is 60 bytes (excl. FCS); struct eth_hdr
     * is assumed tightly packed at 14 bytes -- verified at compile
     * time below. Buffer is widened well past the minimum on purpose. */
    _Static_assert(sizeof(struct eth_hdr) == 14, "struct eth_hdr is not tightly packed on this build");
    for (;;) {
        uint8_t frame[128] = {0};
        struct eth_hdr *hdr = (struct eth_hdr *)frame;
        memcpy(hdr->dest.addr, LLDP_MULTICAST_MAC, 6);
        memcpy(hdr->src.addr, our_mac, 6);
        hdr->type = htons(LLDP_ETHERTYPE);

        uint8_t *lldpdu = frame + sizeof(struct eth_hdr);
        size_t off = 0;
        char system_name[sizeof(s_system_name)];
        portENTER_CRITICAL(&s_neighbor_mux);
        memcpy(system_name, s_system_name, sizeof(system_name));
        portEXIT_CRITICAL(&s_neighbor_mux);

        lldp_chassis_id_mac_t chassis = { .subtype = 4 }; // 4 = MAC address
        memcpy(chassis.mac, our_mac, 6);
        // Six 2-byte TLV headers, three fixed IDs/timers, port label, name.
        _Static_assert(12 + sizeof(chassis) + sizeof(lldp_port_id_local_t) + sizeof(lldp_ttl_t) +
                       4 + sizeof(system_name) <= sizeof(frame) - sizeof(*hdr), "LLDP frame too small");
        lldp_append(lldpdu, &off, LLDP_TLV_CHASSIS_ID,
                               (const uint8_t *)&chassis, sizeof(chassis));

        lldp_port_id_local_t port_id = { .subtype = 7, .id = { '1' } }; // 7 = locally assigned
        lldp_append(lldpdu, &off, LLDP_TLV_PORT_ID,
                               (const uint8_t *)&port_id, sizeof(port_id));

        lldp_ttl_t ttl = { .ttl_seconds = htons(LLDP_TTL_SEC) };
        lldp_append(lldpdu, &off, LLDP_TLV_TTL,
                               (const uint8_t *)&ttl, sizeof(ttl));

        lldp_append(lldpdu, &off, LLDP_TLV_PORT_DESC, (const uint8_t *)"TEST", 4);
        lldp_append(lldpdu, &off, LLDP_TLV_SYSTEM_NAME,
                               (const uint8_t *)system_name, strlen(system_name));
        lldp_append(lldpdu, &off, LLDP_TLV_END, NULL, 0);

        int total_len = sizeof(struct eth_hdr) + off;
        int frame_len = total_len < 60 ? 60 : total_len; // pad to Ethernet minimum
        int written = write(s_l2tap_fd, frame, frame_len);
        if (written < 0) {
            ESP_LOGW(TAG, "LLDP TX failed: %s", strerror(errno));
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LLDP_TX_INTERVAL_SEC * 1000));
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
static void connect_event_handler(connect_event_t event, void *ctx)
{
    // LLDP is link-layer only -- it doesn't need or wait for IP
    // addressing, so GOT_IP is deliberately not handled here.
    switch (event) {
        case CONNECT_EVENT_LINK_UP:
            ESP_LOGI(TAG, "Link up -- resuming LLDP");
            if (!s_tasks_started) {
                xTaskNotifyGive(s_rx_task);
                xTaskNotifyGive(s_tx_task);
                s_tasks_started = true;
            } else {
                vTaskResume(s_rx_task);
                vTaskResume(s_tx_task);
            }
            break;
        case CONNECT_EVENT_LINK_DOWN:
            ESP_LOGI(TAG, "Link down -- pausing LLDP");
            lldp_clear_neighbor();
            if (s_tasks_started) {
                vTaskSuspend(s_rx_task);
                vTaskSuspend(s_tx_task);
            }
            break;
        default:
            break;
    }
}

esp_err_t lldp_start(esp_eth_handle_t eth_handle)
{
    const esp_timer_create_args_t expiry_timer_args = {
        .callback = lldp_expiry_timer_cb,
        .name = "lldp_expiry",
    };
    esp_err_t err = esp_timer_create(&expiry_timer_args, &s_expiry_timer);
    if (err != ESP_OK) return err;
    err = esp_timer_start_periodic(s_expiry_timer, 1000000);
    if (err != ESP_OK) return err;

    err = esp_vfs_l2tap_intf_register(NULL); // default path /dev/net/tap
    if (err != ESP_OK) return err;

    s_l2tap_fd = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
    if (s_l2tap_fd < 0) {
        ESP_LOGE(TAG, "L2TAP open failed: %s", strerror(errno));
        return ESP_FAIL;
    }
    if (ioctl(s_l2tap_fd, L2TAP_S_INTF_DEVICE, "ETH_DEF") < 0) {
        ESP_LOGE(TAG, "L2TAP interface bind failed: %s", strerror(errno));
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return ESP_FAIL;
    }
    uint16_t ethertype = LLDP_ETHERTYPE;
    if (ioctl(s_l2tap_fd, L2TAP_S_RCV_FILTER, &ethertype) < 0) {
        ESP_LOGE(TAG, "L2TAP LLDP filter setup failed: %s", strerror(errno));
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return ESP_FAIL;
    }

    bool enable = true;
    err = esp_eth_ioctl(eth_handle, ETH_CMD_S_ALL_MULTICAST, &enable);
    if (err != ESP_OK) {
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return err;
    }
    // W5500 promiscuous mode clears MAC filtering so reserved LLDP multicast reaches L2 TAP.
    bool promiscuous = true;
    err = esp_eth_ioctl(eth_handle, ETH_CMD_S_PROMISCUOUS, &promiscuous);
    if (err != ESP_OK) {
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return err;
    }

    if (xTaskCreate(lldp_rx_task, "lldp_rx", 4096, NULL, 5, &s_rx_task) != pdPASS) {
        s_rx_task = NULL;
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(lldp_tx_task, "lldp_tx", 4096, (void *)eth_handle, 5, &s_tx_task) != pdPASS) {
        vTaskDelete(s_rx_task);
        s_rx_task = NULL;
        s_tx_task = NULL;
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return ESP_ERR_NO_MEM;
    }

    s_tasks_started = false;
    err = connect_register_event_cb(connect_event_handler, NULL);
    if (err != ESP_OK) {
        vTaskDelete(s_rx_task);
        vTaskDelete(s_tx_task);
        s_rx_task = NULL;
        s_tx_task = NULL;
        close(s_l2tap_fd);
        s_l2tap_fd = -1;
        return err;
    }
    return ESP_OK;
}
