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
#include "lwip/sockets.h"
#include "lwip/icmp6.h"
#include "connect.h"

static const char *TAG = "connect";
static EventGroupHandle_t s_evt;
#define BIT_GOT_IP BIT0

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
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "Link DOWN");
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
        xEventGroupSetBits(s_evt, BIT_GOT_IP);
    }
}

/* ============================================================
 * DHCPv6
 * ============================================================ */
#define DHCP6_CLIENT_PORT 546
#define DHCP6_SERVER_PORT 547
#define DHCP6_SOLICIT      1
#define DHCP6_REPLY        7
#define DHCP6_INFO_REQUEST 11
#define DHCP6_OPT_CLIENTID     1
#define DHCP6_OPT_IA_NA        3
#define DHCP6_OPT_ORO          6
#define DHCP6_OPT_ELAPSED_TIME 8
#define DHCP6_OPT_RAPID_COMMIT 14
#define DHCP6_OPT_DNS_SERVERS  23

static void build_duid_ll(uint8_t *buf, int *len, const uint8_t *mac)
{
    buf[0] = 0x00; buf[1] = 0x03; // DUID type 3 = DUID-LL
    buf[2] = 0x00; buf[3] = 0x01; // hardware type 1 = Ethernet
    memcpy(buf + 4, mac, 6);
    *len = 10;
}

static void dhcp6_append_opt(uint8_t *buf, int *off, uint16_t code, const uint8_t *data, uint16_t len)
{
    buf[(*off)++] = code >> 8;
    buf[(*off)++] = code & 0xFF;
    buf[(*off)++] = len >> 8;
    buf[(*off)++] = len & 0xFF;
    if (len) memcpy(buf + *off, data, len);
    *off += len;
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

    uint8_t duid[10]; int duid_len;
    build_duid_ll(duid, &duid_len, mac);

    uint8_t msg[128];
    msg[0] = DHCP6_INFO_REQUEST;
    esp_fill_random(msg + 1, 3); // transaction ID
    int off = 4;
    dhcp6_append_opt(msg, &off, DHCP6_OPT_CLIENTID, duid, duid_len);
    uint8_t elapsed[2] = {0, 0};
    dhcp6_append_opt(msg, &off, DHCP6_OPT_ELAPSED_TIME, elapsed, sizeof(elapsed));
    uint8_t oro[2] = {0x00, 0x17}; // request DNS_SERVERS (23)
    dhcp6_append_opt(msg, &off, DHCP6_OPT_ORO, oro, sizeof(oro));

    struct sockaddr_in6 dst = { .sin6_family = AF_INET6, .sin6_port = htons(DHCP6_SERVER_PORT) };
    inet_pton(AF_INET6, "ff02::1:2", &dst.sin6_addr);
    // Multicast sends need to know which interface to egress -- verify
    // this against your netif's actual scope/interface index.
    dst.sin6_scope_id = 1; // placeholder, see caveat in chat

    sendto(sock, msg, off, 0, (struct sockaddr *)&dst, sizeof(dst));

    uint8_t reply[512];
    int n = recv(sock, reply, sizeof(reply), 0);
    if (n > 0 && reply[0] == DHCP6_REPLY) {
        ESP_LOGI(TAG, "DHCPv6 Information-Request: got Reply (%d bytes)", n);
        // TODO: walk reply+4..n as code/len/data options; DHCP6_OPT_DNS_SERVERS (23)
        // holds one or more 16-byte IPv6 addresses.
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

    uint8_t duid[10]; int duid_len;
    build_duid_ll(duid, &duid_len, mac);

    uint8_t msg[128];
    msg[0] = DHCP6_SOLICIT;
    esp_fill_random(msg + 1, 3);
    int off = 4;
    dhcp6_append_opt(msg, &off, DHCP6_OPT_CLIENTID, duid, duid_len);
    uint8_t elapsed[2] = {0, 0};
    dhcp6_append_opt(msg, &off, DHCP6_OPT_ELAPSED_TIME, elapsed, sizeof(elapsed));
    dhcp6_append_opt(msg, &off, DHCP6_OPT_RAPID_COMMIT, NULL, 0);

    uint8_t ia_na[12] = {0}; // IAID(4) + T1(4) + T2(4)
    memcpy(ia_na, mac + 2, 4); // cheap stable IAID derived from MAC tail
    dhcp6_append_opt(msg, &off, DHCP6_OPT_IA_NA, ia_na, sizeof(ia_na));

    struct sockaddr_in6 dst = { .sin6_family = AF_INET6, .sin6_port = htons(DHCP6_SERVER_PORT) };
    inet_pton(AF_INET6, "ff02::1:2", &dst.sin6_addr);
    dst.sin6_scope_id = 1; // same caveat as above

    sendto(sock, msg, off, 0, (struct sockaddr *)&dst, sizeof(dst));

    uint8_t reply[512];
    int n = recv(sock, reply, sizeof(reply), 0);
    if (n > 0 && reply[0] == DHCP6_REPLY) {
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
#define ICMP6_ND_ROUTER_ADVERT 0x86
#define ND_RA_FLAG_M 0x80
#define ND_RA_FLAG_O 0x40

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
        if (n < 8) continue;

        uint8_t type = buf[0];
        if (type != ICMP6_ND_ROUTER_ADVERT) continue;
        uint8_t flags = buf[5];
        bool m_bit = flags & ND_RA_FLAG_M;
        bool o_bit = flags & ND_RA_FLAG_O;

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

    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler, NULL));

    esp_err_t err = esp_eth_start(eth_handle);
    if (err != ESP_OK) return err;

    xTaskCreate(ra_task, "ra", 4096, (void *)eth_handle, 5, NULL);
    return ESP_OK;
}

esp_err_t connect_wait_for_ip(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(s_evt, BIT_GOT_IP, pdFALSE, pdTRUE, timeout);
    return (bits & BIT_GOT_IP) ? ESP_OK : ESP_ERR_TIMEOUT;
}
