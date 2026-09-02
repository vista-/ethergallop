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
#include "connect.h"
#include "lldp.h"

static const char *TAG = "lldp";

/* ============================================================
 * TLV type constants (IEEE 802.1AB)
 * ============================================================ */
#define LLDP_TLV_END          0
#define LLDP_TLV_CHASSIS_ID   1
#define LLDP_TLV_PORT_ID      2
#define LLDP_TLV_TTL          3
#define LLDP_TLV_PORT_DESC    4
#define LLDP_TLV_SYSTEM_NAME  5
#define LLDP_TLV_SYSTEM_DESC  6
#define LLDP_TLV_SYSTEM_CAP   7
#define LLDP_TLV_MGMT_ADDR    8
#define LLDP_TLV_ORG_SPECIFIC 127

/* IEEE 802.1 org-specific TLVs (OUI 00-80-C2) carry VLAN info */
#define IEEE8021_SUBTYPE_PORT_VLAN_ID 1 // native/untagged VLAN (PVID)
#define IEEE8021_SUBTYPE_VLAN_NAME    3 // one instance per VLAN on the port

/* ============================================================
 * RX: TLV walk / parse
 * ============================================================ */
static void parse_org_specific(const uint8_t *tlv, uint16_t tlv_len)
{
    if (tlv_len < 4) return; // 3-byte OUI + 1-byte subtype minimum
    if (!(tlv[0] == 0x00 && tlv[1] == 0x80 && tlv[2] == 0xC2)) return; // not IEEE 802.1
    uint8_t subtype = tlv[3];
    const uint8_t *body = tlv + 4;
    uint16_t body_len = tlv_len - 4;

    if (subtype == IEEE8021_SUBTYPE_PORT_VLAN_ID && body_len >= 2) {
        uint16_t pvid = (body[0] << 8) | body[1];
        ESP_LOGI(TAG, "LLDP Native/Untagged VLAN (PVID): %u", pvid);
    } else if (subtype == IEEE8021_SUBTYPE_VLAN_NAME && body_len >= 3) {
        uint16_t vid = (body[0] << 8) | body[1];
        uint8_t name_len = body[2];
        char name[33] = {0};
        int n = name_len < (int)sizeof(name) - 1 ? name_len : (int)sizeof(name) - 1;
        if (body_len >= 3 + n) memcpy(name, body + 3, n);
        ESP_LOGI(TAG, "LLDP VLAN %u present on port: \"%s\"", vid, name);
    }
}

static void process_lldpdu(const uint8_t *buf, int len)
{
    int i = 0;
    while (i + 2 <= len) {
        uint16_t tlv_hdr = (buf[i] << 8) | buf[i + 1];
        uint8_t type = tlv_hdr >> 9;
        uint16_t tlv_len = tlv_hdr & 0x01FF;
        if (type == LLDP_TLV_END) break;
        if (i + 2 + tlv_len > len) break;
        const uint8_t *tlv = &buf[i + 2];

        switch (type) {
            case LLDP_TLV_PORT_DESC: {
                char desc[64] = {0};
                int n = tlv_len < (int)sizeof(desc) - 1 ? tlv_len : (int)sizeof(desc) - 1;
                memcpy(desc, tlv, n);
                ESP_LOGI(TAG, "LLDP Port Description: %s", desc);
                break;
            }
            case LLDP_TLV_SYSTEM_NAME: {
                char name[64] = {0};
                int n = tlv_len < (int)sizeof(name) - 1 ? tlv_len : (int)sizeof(name) - 1;
                memcpy(name, tlv, n);
                ESP_LOGI(TAG, "LLDP System Name: %s", name);
                break;
            }
            case LLDP_TLV_SYSTEM_DESC: {
                char desc[128] = {0};
                int n = tlv_len < (int)sizeof(desc) - 1 ? tlv_len : (int)sizeof(desc) - 1;
                memcpy(desc, tlv, n);
                ESP_LOGI(TAG, "LLDP System Description: %s", desc);
                break;
            }
            case LLDP_TLV_ORG_SPECIFIC:
                parse_org_specific(tlv, tlv_len);
                break;
            default:
                break; // chassis ID, port ID, TTL, mgmt addr -- not requested
        }
        i += 2 + tlv_len;
    }
}

static void lldp_rx_task(void *arg)
{
    int fd = open(L2TAP_VFS_DEFAULT_PATH, O_RDWR);
    if (fd < 0) {
        ESP_LOGE(TAG, "L2TAP open (RX) failed: %s", strerror(errno));
        vTaskDelete(NULL);
    }
    const char *ifkey = "ETH_DEF";
    ioctl(fd, L2TAP_S_INTF_DEVICE, ifkey);

    uint16_t ethertype = 0x88CC; // LLDP -- plain value, no filter struct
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

static const uint8_t LLDP_MULTICAST_MAC[6] = {0x01, 0x80, 0xC2, 0x00, 0x00, 0x0E};

static void append_tlv(uint8_t *buf, int *offset, uint8_t type, const uint8_t *value, uint16_t len)
{
    uint16_t tlv_hdr = (type << 9) | (len & 0x01FF);
    buf[(*offset)++] = tlv_hdr >> 8;
    buf[(*offset)++] = tlv_hdr & 0xFF;
    if (len) memcpy(buf + *offset, value, len);
    *offset += len;
}

static void lldp_tx_task(void *arg)
{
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
    hdr->type = htons(0x88CC);

    uint8_t *lldpdu = frame + sizeof(struct eth_hdr);
    int off = 0;

    uint8_t chassis_val[7] = {4}; // subtype 4 = MAC address
    memcpy(chassis_val + 1, our_mac, 6);
    append_tlv(lldpdu, &off, LLDP_TLV_CHASSIS_ID, chassis_val, sizeof(chassis_val));

    uint8_t port_id_val[] = {7, '1'}; // subtype 7 = locally assigned
    append_tlv(lldpdu, &off, LLDP_TLV_PORT_ID, port_id_val, sizeof(port_id_val));

    uint8_t ttl_val[2] = {LLDP_TTL_SEC >> 8, LLDP_TTL_SEC & 0xFF};
    append_tlv(lldpdu, &off, LLDP_TLV_TTL, ttl_val, sizeof(ttl_val));

    append_tlv(lldpdu, &off, LLDP_TLV_PORT_DESC, (const uint8_t *)"TEST", 4);
    append_tlv(lldpdu, &off, LLDP_TLV_SYSTEM_NAME, (const uint8_t *)"EtherGallop", 11);
    append_tlv(lldpdu, &off, LLDP_TLV_END, NULL, 0);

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

static void connect_event_handler(connect_event_t event, void *ctx)
{
    // LLDP is link-layer only -- it doesn't need or wait for IP
    // addressing, so GOT_IP is deliberately not handled here.
    switch (event) {
        case CONNECT_EVENT_LINK_UP:
            ESP_LOGI(TAG, "Link up -- resuming LLDP");
            if (s_rx_task) vTaskResume(s_rx_task);
            if (s_tx_task) vTaskResume(s_tx_task);
            break;
        case CONNECT_EVENT_LINK_DOWN:
            ESP_LOGI(TAG, "Link down -- pausing LLDP");
            if (s_rx_task) vTaskSuspend(s_rx_task);
            if (s_tx_task) vTaskSuspend(s_tx_task);
            break;
        default:
            break;
    }
}

void lldp_start(esp_eth_handle_t eth_handle)
{
    ESP_ERROR_CHECK(esp_vfs_l2tap_intf_register(NULL)); // default path /dev/net/tap

    bool enable = true;
    ESP_ERROR_CHECK(esp_eth_ioctl(eth_handle, ETH_CMD_S_ALL_MULTICAST, &enable));

    // Created suspended -- both tasks are resumed on LINK_UP below.
    // Suspending happens here, before connect_register_event_cb(),
    // so there's no race against a replayed LINK_UP resuming a task
    // that isn't actually suspended yet.
    xTaskCreate(lldp_rx_task, "lldp_rx", 4096, NULL, 5, &s_rx_task);
    xTaskCreate(lldp_tx_task, "lldp_tx", 4096, (void *)eth_handle, 5, &s_tx_task);
    vTaskSuspend(s_rx_task);
    vTaskSuspend(s_tx_task);

    connect_register_event_cb(connect_event_handler, NULL);
}