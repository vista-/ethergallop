#include <string.h>
#include <sys/socket.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "esp_random.h"
#include "esp_pm.h"
#include "lwip/sockets.h"
#include "lwip/icmp6.h"
#include "lwip/prot/icmp6.h" // ICMP6_TYPE_RA and other ICMPv6 type constants
#include "net_tlv.h"
#include "dhcp6_proto.h"
#include "icmp6_ra_proto.h"
#include "connect.h"

static const char *TAG = "connect";
static EventGroupHandle_t s_evt;
#define BIT_GOT_IP BIT0

/* ============================================================
 * Link/IP event pub-sub
 * ============================================================ */
#define MAX_CONNECT_CBS 4
typedef struct {
    connect_event_cb_t cb;
    void *ctx;
    bool used;
} cb_slot_t;

static cb_slot_t s_cbs[MAX_CONNECT_CBS];
static bool s_link_up = false;
static bool s_have_ip = false;
static TaskHandle_t s_ra_task = NULL;

/* ============================================================
 * Power save on link down / wake on link detect
 *
 * ESP_PM_NO_LIGHT_SLEEP is held while the cable is plugged in (so
 * ping/TCP/STUN timing isn't skewed by sleep latency) and released
 * on link down, letting FreeRTOS tickless idle drop into automatic
 * light sleep. No PHY interrupt line is wired on this board (see
 * board_eth_init.c), so "wake on link detect" rides on the esp_eth
 * driver's existing periodic PHY poll -- that poll is itself a
 * FreeRTOS/esp_timer timer, and timers are an automatic-light-sleep
 * wakeup source, so the device still wakes up to check the PHY and
 * only goes back to sleep if the link is still down. Same mechanism
 * means any other esp_timer/FreeRTOS timer (e.g. a future BLE
 * advertising interval on S3) keeps firing through sleep too.
 * ============================================================ */
static esp_pm_lock_handle_t s_pm_lock;

static void dispatch_event(connect_event_t event)
{
    for (int i = 0; i < MAX_CONNECT_CBS; i++) {
        if (s_cbs[i].used) s_cbs[i].cb(event, s_cbs[i].ctx);
    }
}

esp_err_t connect_register_event_cb(connect_event_cb_t cb, void *ctx)
{
    for (int i = 0; i < MAX_CONNECT_CBS; i++) {
        if (!s_cbs[i].used) {
            s_cbs[i].cb = cb;
            s_cbs[i].ctx = ctx;
            s_cbs[i].used = true;
            // Replay current state so a late-registering subscriber
            // doesn't miss a transition that already happened.
            if (s_link_up) cb(CONNECT_EVENT_LINK_UP, ctx);
            if (s_have_ip) cb(CONNECT_EVENT_GOT_IP, ctx);
            return ESP_OK;
        }
    }
    ESP_LOGE(TAG, "connect_register_event_cb: registry full (max %d)", MAX_CONNECT_CBS);
    return ESP_ERR_NO_MEM;
}

/* ============================================================
 * Link + DHCPv4 lease logging
 * ============================================================ */
static void eth_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    esp_eth_handle_t eth_handle = *(esp_eth_handle_t *)event_data;
    if (id == ETHERNET_EVENT_CONNECTED) {
        eth_speed_t speed;
        eth_duplex_t duplex;
        esp_eth_ioctl(eth_handle, ETH_CMD_G_SPEED, &speed);
        esp_eth_ioctl(eth_handle, ETH_CMD_G_DUPLEX_MODE, &duplex);
        ESP_LOGI(TAG, "Link UP: %s Mbps, %s duplex",
                 speed == ETH_SPEED_100M ? "100" : "10",
                 duplex == ETH_DUPLEX_FULL ? "Full" : "Half");
        s_link_up = true;
        if (s_ra_task) vTaskResume(s_ra_task);
        esp_pm_lock_acquire(s_pm_lock);
        dispatch_event(CONNECT_EVENT_LINK_UP);
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "Link DOWN");
        s_link_up = false;
        s_have_ip = false; // addressing is no longer considered valid once the link drops
        if (s_ra_task) vTaskSuspend(s_ra_task);
        esp_pm_lock_release(s_pm_lock);
        dispatch_event(CONNECT_EVENT_LINK_DOWN);
    }
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    if (id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "DHCPv4 lease: IP=" IPSTR " GW=" IPSTR " MASK=" IPSTR,
                 IP2STR(&event->ip_info.ip),
                 IP2STR(&event->ip_info.gw),
                 IP2STR(&event->ip_info.netmask));
        /* Lease *time* isn't exposed via esp_netif's public API -- it
         * lives in lwIP's internal netif->dhcp struct if you need it
         * (needs lwip/dhcp.h + LWIP_DHCP=1); inspect that struct
         * directly for your IDF/lwIP version rather than assuming
         * field names. */
        s_have_ip = true;
        xEventGroupSetBits(s_evt, BIT_GOT_IP);
        dispatch_event(CONNECT_EVENT_GOT_IP);
    }
}

/* ============================================================
 * DHCPv6
 * ============================================================ */
static dhcp6_duid_ll_t build_duid_ll(const uint8_t *mac)
{
    dhcp6_duid_ll_t duid = {
        .duid_type = htons(3), // DUID-LL
        .hw_type = htons(1),   // Ethernet
    };
    memcpy(duid.mac, mac, 6);
    return duid;
}

static int dhcp6_open_and_bind(void)
{
    int sock = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) { ESP_LOGE(TAG, "DHCPv6 socket failed: %s", strerror(errno)); return -1; }
    struct sockaddr_in6 local = { .sin6_family = AF_INET6, .sin6_port = htons(DHCP6_CLIENT_PORT) };
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        ESP_LOGE(TAG, "DHCPv6 bind failed: %s", strerror(errno));
        close(sock);
        return -1;
    }
    struct timeval tv = { .tv_sec = 3 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return sock;
}

/* O bit only: ask for config (e.g. DNS) without requesting an address */
static void dhcp6_information_request(const uint8_t *mac)
{
    int sock = dhcp6_open_and_bind();
    if (sock < 0) return;

    dhcp6_duid_ll_t duid = build_duid_ll(mac);

    uint8_t msg[128];
    dhcp6_msg_hdr_t *hdr = (dhcp6_msg_hdr_t *)msg;
    hdr->msg_type = DHCP6_INFO_REQUEST;
    esp_fill_random(hdr->transaction_id, sizeof(hdr->transaction_id));
    int off = sizeof(*hdr);

    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_CLIENTID,
                           (const uint8_t *)&duid, sizeof(duid));
    uint16_t elapsed = 0;
    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_ELAPSED_TIME,
                           (const uint8_t *)&elapsed, sizeof(elapsed));
    uint16_t oro_dns = htons(DHCP6_OPT_DNS_SERVERS);
    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_ORO,
                           (const uint8_t *)&oro_dns, sizeof(oro_dns));

    struct sockaddr_in6 dst = { .sin6_family = AF_INET6, .sin6_port = htons(DHCP6_SERVER_PORT) };
    inet_pton(AF_INET6, "ff02::1:2", &dst.sin6_addr);
    // Multicast sends need to know which interface to egress -- verify
    // this against your netif's actual scope/interface index.
    dst.sin6_scope_id = 1; // placeholder, see caveat in chat

    sendto(sock, msg, off, 0, (struct sockaddr *)&dst, sizeof(dst));

    uint8_t reply[512];
    int n = recv(sock, reply, sizeof(reply), 0);
    const dhcp6_msg_hdr_t *reply_hdr = (const dhcp6_msg_hdr_t *)reply;
    if (n >= (int)sizeof(*reply_hdr) && reply_hdr->msg_type == DHCP6_REPLY) {
        ESP_LOGI(TAG, "DHCPv6 Information-Request: got Reply (%d bytes)", n);
        // TODO: walk reply+sizeof(dhcp6_msg_hdr_t)..n as options with
        // net_tlv_reader_t (NET_TLV_FORMAT_TYPE16_LEN16), same pattern
        // used to build this request; DHCP6_OPT_DNS_SERVERS (23) holds
        // one or more 16-byte IPv6 addresses.
    } else {
        ESP_LOGW(TAG, "DHCPv6 Information-Request: no reply (timeout)");
    }
    close(sock);
}

/* M bit set: Solicit with Rapid Commit for a real address lease.
 * Only covers the Rapid Commit path (Solicit -> Reply). If the server
 * doesn't support Rapid Commit, RFC 8415 requires falling back to
 * Solicit -> Advertise -> Request -> Reply, which isn't implemented
 * here -- this will just time out in that case. */
static void dhcp6_solicit_rapid_commit(const uint8_t *mac)
{
    int sock = dhcp6_open_and_bind();
    if (sock < 0) return;

    dhcp6_duid_ll_t duid = build_duid_ll(mac);

    uint8_t msg[128];
    dhcp6_msg_hdr_t *hdr = (dhcp6_msg_hdr_t *)msg;
    hdr->msg_type = DHCP6_SOLICIT;
    esp_fill_random(hdr->transaction_id, sizeof(hdr->transaction_id));
    int off = sizeof(*hdr);

    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_CLIENTID,
                           (const uint8_t *)&duid, sizeof(duid));
    uint16_t elapsed = 0;
    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_ELAPSED_TIME,
                           (const uint8_t *)&elapsed, sizeof(elapsed));
    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_RAPID_COMMIT, NULL, 0);

    dhcp6_ia_na_t ia_na = {0};
    memcpy(&ia_na.iaid, mac + 2, 4); // cheap stable IAID derived from MAC tail
    net_tlv_writer_append(msg, &off, NET_TLV_FORMAT_TYPE16_LEN16, DHCP6_OPT_IA_NA,
                           (const uint8_t *)&ia_na, sizeof(ia_na));

    struct sockaddr_in6 dst = { .sin6_family = AF_INET6, .sin6_port = htons(DHCP6_SERVER_PORT) };
    inet_pton(AF_INET6, "ff02::1:2", &dst.sin6_addr);
    dst.sin6_scope_id = 1; // same caveat as above

    sendto(sock, msg, off, 0, (struct sockaddr *)&dst, sizeof(dst));

    uint8_t reply[512];
    int n = recv(sock, reply, sizeof(reply), 0);
    const dhcp6_msg_hdr_t *reply_hdr = (const dhcp6_msg_hdr_t *)reply;
    if (n >= (int)sizeof(*reply_hdr) && reply_hdr->msg_type == DHCP6_REPLY) {
        ESP_LOGI(TAG, "DHCPv6 Solicit (rapid commit): got Reply (%d bytes)", n);
        // TODO: walk options for IA_NA (3) -> sub-option IAADDR (5), which
        // holds the leased IPv6 address + preferred/valid lifetimes.
    } else {
        ESP_LOGW(TAG, "DHCPv6 Solicit: no Reply -- server may not support "
                      "Rapid Commit (Advertise/Request fallback not implemented)");
    }
    close(sock);
}

/* ============================================================
 * IPv6 Router Advertisement detection
 * ============================================================ */
static void ra_task(void *arg)
{
    esp_eth_handle_t eth_handle = (esp_eth_handle_t)arg;
    uint8_t our_mac[6];
    esp_eth_ioctl(eth_handle, ETH_CMD_G_MAC_ADDR, our_mac);

    int sock = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (sock < 0) {
        ESP_LOGE(TAG, "RA raw socket failed: %s", strerror(errno));
        vTaskDelete(NULL);
    }

    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in6 src = {0};
        socklen_t slen = sizeof(src);
        int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &slen);
        if (n < (int)sizeof(icmp6_ra_hdr_t)) continue;

        const icmp6_ra_hdr_t *ra = (const icmp6_ra_hdr_t *)buf;
        if (ra->type != ICMP6_TYPE_RA) continue; // manual filter -- see caveat in chat
        bool m_bit = ra->flags & ND_RA_FLAG_M;
        bool o_bit = ra->flags & ND_RA_FLAG_O;

        char addrstr[46];
        inet_ntop(AF_INET6, &src.sin6_addr, addrstr, sizeof(addrstr));
        ESP_LOGI(TAG, "RA from %s: M=%d O=%d", addrstr, m_bit, o_bit);

        if (m_bit) {
            ESP_LOGI(TAG, "M bit set -> requesting stateful DHCPv6 lease");
            dhcp6_solicit_rapid_commit(our_mac);
        } else if (o_bit) {
            ESP_LOGI(TAG, "O bit set (M clear) -> requesting DHCPv6 info-only");
            dhcp6_information_request(our_mac);
        }
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
esp_err_t connect_start(esp_eth_handle_t eth_handle)
{
    s_evt = xEventGroupCreate();

    // esp_pm_configure() requires min_freq_mhz == XTAL freq whenever
    // light_sleep_enable is set (ESP_ERR_NOT_SUPPORTED otherwise) --
    // DFS down to XTAL comes bundled with automatic light sleep on
    // this SoC, it's not a separately optional knob.
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
        .min_freq_mhz = CONFIG_XTAL_FREQ,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_cfg));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "eth_link", &s_pm_lock));

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler, NULL));

    // Create suspended so there's no window where it could run before
    // link is actually up -- resumed by eth_event_handler above once
    // ETHERNET_EVENT_CONNECTED fires. Handlers are registered before
    // esp_eth_start() below so that event can't be missed.
    xTaskCreate(ra_task, "ra", 4096, (void *)eth_handle, 5, &s_ra_task);
    vTaskSuspend(s_ra_task);

    esp_err_t err = esp_eth_start(eth_handle);
    if (err != ESP_OK) return err;

    return ESP_OK;
}

esp_err_t connect_wait_for_ip(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(s_evt, BIT_GOT_IP, pdFALSE, pdTRUE, timeout);
    return (bits & BIT_GOT_IP) ? ESP_OK : ESP_ERR_TIMEOUT;
}