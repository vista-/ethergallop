#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_eth.h"
#include "lwip/prot/ethernet.h"
#include "esp_vfs_l2tap.h"
#include "net_tlv.h"
#include "lldp_proto.h"
#include "connect.h"
#include "lldp.h"

static const char *TAG = "lldp";

/* ============================================================
 * RX: TLV walk / parse
 * ============================================================ */
static void parse_org_specific(const uint8_t *tlv, uint16_t tlv_len)
{
    if (tlv_len < sizeof(lldp_org_specific_hdr_t)) return;
    const lldp_org_specific_hdr_t *org = (const lldp_org_specific_hdr_t *)tlv;
    if (!(org->oui[0] == 0x00 && org->oui[1] == 0x80 && org->oui[2] == 0xC2)) return; // not IEEE 802.1

    uint16_t body_len = tlv_len - sizeof(lldp_org_specific_hdr_t);
    const uint8_t *body = org->data;

    if (org->subtype == IEEE8021_SUBTYPE_PORT_VLAN_ID && body_len >= sizeof(ieee8021_port_vlan_id_t)) {
        const ieee8021_port_vlan_id_t *pvid_tlv = (const ieee8021_port_vlan_id_t *)body;
        ESP_LOGI(TAG, "LLDP Native/Untagged VLAN (PVID): %u", ntohs(pvid_tlv->pvid));
    } else if (org->subtype == IEEE8021_SUBTYPE_VLAN_NAME && body_len >= sizeof(ieee8021_vlan_name_t)) {
        const ieee8021_vlan_name_t *vname = (const ieee8021_vlan_name_t *)body;
        char name[33] = {0};
        int n = vname->name_len < (int)sizeof(name) - 1 ? vname->name_len : (int)sizeof(name) - 1;
        if (body_len >= sizeof(ieee8021_vlan_name_t) + n) memcpy(name, vname->name, n);
        ESP_LOGI(TAG, "LLDP VLAN %u present on port: \"%s\"", ntohs(vname->vid), name);
    }
}

static void process_lldpdu(const uint8_t *buf, int len)
{
    net_tlv_reader_t r;
    net_tlv_reader_init(&r, buf, len, NET_TLV_FORMAT_LLDP);

    net_tlv_t tlv;
    while (net_tlv_reader_next(&r, &tlv)) {
        if (tlv.type == LLDP_TLV_END) break;

        switch (tlv.type) {
            case LLDP_TLV_PORT_DESC: {
                char desc[64] = {0};
                int n = tlv.length < (int)sizeof(desc) - 1 ? tlv.length : (int)sizeof(desc) - 1;
                memcpy(desc, tlv.value, n);
                ESP_LOGI(TAG, "LLDP Port Description: %s", desc);
                break;
            }
            case LLDP_TLV_SYSTEM_NAME: {
                char name[64] = {0};
                int n = tlv.length < (int)sizeof(name) - 1 ? tlv.length : (int)sizeof(name) - 1;
                memcpy(name, tlv.value, n);
                ESP_LOGI(TAG, "LLDP System Name: %s", name);
                break;
            }
            case LLDP_TLV_SYSTEM_DESC: {
                char desc[128] = {0};
                int n = tlv.length < (int)sizeof(desc) - 1 ? tlv.length : (int)sizeof(desc) - 1;
                memcpy(desc, tlv.value, n);
                ESP_LOGI(TAG, "LLDP System Description: %s", desc);
                break;
            }
            case LLDP_TLV_ORG_SPECIFIC:
                parse_org_specific(tlv.value, tlv.length);
                break;
            default:
                break; // chassis ID, port ID, TTL, mgmt addr -- not requested
        }
    }
}

static void lldp_rx_task(void *arg)
{
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    int fd = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
    if (fd < 0) {
        ESP_LOGE(TAG, "L2TAP open (RX) failed: %s", strerror(errno));
        vTaskDelete(NULL);
    }
    const char *ifkey = "ETH_DEF";
    ioctl(fd, L2TAP_S_INTF_DEVICE, ifkey);

    uint16_t ethertype = LLDP_ETHERTYPE;
    ioctl(fd, L2TAP_S_RCV_FILTER, &ethertype);

    uint8_t buf[512];
    ESP_LOGI(TAG, "Listening for LLDP frames...");
    for (;;) {
        int n = read(fd, buf, sizeof(buf));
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

    int fd = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
    if (fd < 0) {
        ESP_LOGE(TAG, "L2TAP open (TX) failed: %s", strerror(errno));
        vTaskDelete(NULL);
    }
    ioctl(fd, L2TAP_S_INTF_DEVICE, "ETH_DEF"); // no RCV_FILTER needed -- TX only

    /* Ethernet minimum frame is 60 bytes (excl. FCS); struct eth_hdr
     * is assumed tightly packed at 14 bytes -- verified at compile
     * time below. Buffer is widened well past the minimum on purpose. */
    _Static_assert(sizeof(struct eth_hdr) == 14, "struct eth_hdr is not tightly packed on this build");
    uint8_t frame[128] = {0};
    struct eth_hdr *hdr = (struct eth_hdr *)frame;
    memcpy(hdr->dest.addr, LLDP_MULTICAST_MAC, 6);
    memcpy(hdr->src.addr, our_mac, 6);
    hdr->type = htons(LLDP_ETHERTYPE);

    uint8_t *lldpdu = frame + sizeof(struct eth_hdr);
    int off = 0;

    lldp_chassis_id_mac_t chassis = { .subtype = 4 }; // 4 = MAC address
    memcpy(chassis.mac, our_mac, 6);
    net_tlv_writer_append(lldpdu, &off, NET_TLV_FORMAT_LLDP, LLDP_TLV_CHASSIS_ID,
                           (const uint8_t *)&chassis, sizeof(chassis));

    lldp_port_id_local_t port_id = { .subtype = 7, .id = { '1' } }; // 7 = locally assigned
    net_tlv_writer_append(lldpdu, &off, NET_TLV_FORMAT_LLDP, LLDP_TLV_PORT_ID,
                           (const uint8_t *)&port_id, sizeof(port_id));

    lldp_ttl_t ttl = { .ttl_seconds = htons(LLDP_TTL_SEC) };
    net_tlv_writer_append(lldpdu, &off, NET_TLV_FORMAT_LLDP, LLDP_TLV_TTL,
                           (const uint8_t *)&ttl, sizeof(ttl));

    net_tlv_writer_append(lldpdu, &off, NET_TLV_FORMAT_LLDP, LLDP_TLV_PORT_DESC, (const uint8_t *)"TEST", 4);
    net_tlv_writer_append(lldpdu, &off, NET_TLV_FORMAT_LLDP, LLDP_TLV_SYSTEM_NAME, (const uint8_t *)"EtherGallop", 11);
    net_tlv_writer_append(lldpdu, &off, NET_TLV_FORMAT_LLDP, LLDP_TLV_END, NULL, 0);

    int total_len = sizeof(struct eth_hdr) + off;
    int frame_len = total_len < 60 ? 60 : total_len; // pad to Ethernet minimum

    for (;;) {
        int written = write(fd, frame, frame_len);
        if (written < 0) {
            ESP_LOGW(TAG, "LLDP TX failed: %s", strerror(errno));
        }
        vTaskDelay(pdMS_TO_TICKS(LLDP_TX_INTERVAL_SEC * 1000));
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
static TaskHandle_t s_rx_task = NULL;
static TaskHandle_t s_tx_task = NULL;
static bool s_tasks_started = false;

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
    esp_err_t err = esp_vfs_l2tap_intf_register(NULL); // default path /dev/net/tap
    if (err != ESP_OK) return err;

    bool enable = true;
    err = esp_eth_ioctl(eth_handle, ETH_CMD_S_ALL_MULTICAST, &enable);
    if (err != ESP_OK) return err;

    if (xTaskCreate(lldp_rx_task, "lldp_rx", 4096, NULL, 5, &s_rx_task) != pdPASS) {
        s_rx_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(lldp_tx_task, "lldp_tx", 4096, (void *)eth_handle, 5, &s_tx_task) != pdPASS) {
        vTaskDelete(s_rx_task);
        s_rx_task = NULL;
        s_tx_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_tasks_started = false;
    err = connect_register_event_cb(connect_event_handler, NULL);
    if (err != ESP_OK) {
        vTaskDelete(s_rx_task);
        vTaskDelete(s_tx_task);
        s_rx_task = NULL;
        s_tx_task = NULL;
        return err;
    }
    return ESP_OK;
}
