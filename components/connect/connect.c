#include <string.h>
#include <inttypes.h>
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
#include "esp_netif_net_stack.h"
#include "lwip/sockets.h"
#include "lwip/icmp6.h"
#include "lwip/prot/icmp6.h" // ICMP6_TYPE_RA and other ICMPv6 type constants
#include "lwip/netif.h"
#include "lwip/dhcp.h" // struct dhcp -- see the caveat in ip_event_handler()
#include "lwip/pbuf.h" // pbuf_copy_partial() -- for reading option bytes in lwip_dhcp_on_extra_option()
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
static esp_eth_handle_t s_eth_handle;
static esp_netif_t *s_eth_netif;
static bool s_eth_enabled;
static portMUX_TYPE s_operation_mux = portMUX_INITIALIZER_UNLOCKED;
typedef enum { CONNECT_OP_NONE, CONNECT_OP_LINK_ON, CONNECT_OP_LINK_OFF, CONNECT_OP_DHCP_FLUSH } connect_op_t;
static connect_op_t s_operation;
static TaskHandle_t s_ra_task = NULL;
static bool s_ra_task_started = false;
static connect_dhcp_detail_t s_dhcp_detail;
static portMUX_TYPE s_dhcp_detail_mux = portMUX_INITIALIZER_UNLOCKED;

const connect_dhcp_detail_t *connect_get_dhcp_detail(void)
{
    return &s_dhcp_detail;
}

void connect_copy_dhcp_detail(connect_dhcp_detail_t *detail)
{
    if (!detail) return;
    portENTER_CRITICAL(&s_dhcp_detail_mux);
    *detail = s_dhcp_detail;
    portEXIT_CRITICAL(&s_dhcp_detail_mux);
}

void connect_copy_report_state(bool *link_up, bool *have_ip, connect_dhcp_detail_t *detail)
{
    portENTER_CRITICAL(&s_dhcp_detail_mux);
    if (link_up) *link_up = s_link_up;
    if (have_ip) *have_ip = s_have_ip;
    if (detail) *detail = s_dhcp_detail;
    portEXIT_CRITICAL(&s_dhcp_detail_mux);
}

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
 *
 * P4 only for now -- see the doc comment on connect_start() in
 * connect.h. Compiled out entirely on S3+W5500 rather than enabled
 * with unverified behavior.
 * ============================================================ */
#if CONFIG_IDF_TARGET_ESP32P4
static esp_pm_lock_handle_t s_pm_lock;
#endif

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
            bool link_up;
            bool have_ip;
            portENTER_CRITICAL(&s_dhcp_detail_mux);
            link_up = s_link_up;
            have_ip = s_have_ip;
            portEXIT_CRITICAL(&s_dhcp_detail_mux);
            if (link_up) cb(CONNECT_EVENT_LINK_UP, ctx);
            if (have_ip) cb(CONNECT_EVENT_GOT_IP, ctx);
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
        // Fresh slate for the new DHCP negotiation this link-up will
        // trigger -- otherwise raw_options from a previous connection
        // would still be sitting there when lwip_dhcp_on_extra_option()
        // starts appending the new ones on top.
        bool changed;
        portENTER_CRITICAL(&s_dhcp_detail_mux);
        changed = !s_link_up;
        s_link_up = true;
        s_have_ip = false;
        s_dhcp_detail.valid = false;
        s_dhcp_detail.num_raw_options = 0;
        s_dhcp_detail.capport_option_present = false;
        s_dhcp_detail.capport_option_captive = false;
        portEXIT_CRITICAL(&s_dhcp_detail_mux);
        if (s_ra_task) {
            if (!s_ra_task_started) {
                xTaskNotifyGive(s_ra_task);
                s_ra_task_started = true;
            } else {
                vTaskResume(s_ra_task);
            }
        }
#if CONFIG_IDF_TARGET_ESP32P4
        esp_pm_lock_acquire(s_pm_lock);
#endif
        portENTER_CRITICAL(&s_operation_mux);
        if (s_operation == CONNECT_OP_LINK_ON) s_operation = CONNECT_OP_NONE;
        portEXIT_CRITICAL(&s_operation_mux);
        if (changed) dispatch_event(CONNECT_EVENT_LINK_UP);
    } else if (id == ETHERNET_EVENT_DISCONNECTED) {
        ESP_LOGW(TAG, "Link DOWN");
        bool changed;
        portENTER_CRITICAL(&s_dhcp_detail_mux);
        changed = s_link_up || s_have_ip || s_dhcp_detail.valid;
        s_link_up = false;
        s_have_ip = false; // addressing is no longer considered valid once the link drops
        memset(&s_dhcp_detail, 0, sizeof(s_dhcp_detail));
        portEXIT_CRITICAL(&s_dhcp_detail_mux);
        xEventGroupClearBits(s_evt, BIT_GOT_IP);
        if (s_ra_task && s_ra_task_started) vTaskSuspend(s_ra_task);
#if CONFIG_IDF_TARGET_ESP32P4
        esp_pm_lock_release(s_pm_lock);
#endif
        portENTER_CRITICAL(&s_operation_mux);
        if (s_operation == CONNECT_OP_LINK_OFF) s_operation = CONNECT_OP_NONE;
        portEXIT_CRITICAL(&s_operation_mux);
        if (changed) dispatch_event(CONNECT_EVENT_LINK_DOWN);
    }
}

// Called by lwIP for every option it encounters while parsing a
// DHCP Offer/ACK -- in addition to, not instead of, whatever lwIP's
// own parser does with options it recognizes (subnet mask, router,
// lease time, etc. still end up in the named fields below too, via
// the normal path). Requires CONFIG_LWIP_HOOK_DHCP_EXTRA_OPTION set
// to Custom -- see the comment in sdkconfig.defaults. This is how
// connect_dhcp_detail_t.raw_options captures things like
// vendor-specific options (43, 224-254) that nothing else in this
// codebase would otherwise ever see.
//
// Runs on whichever task lwIP processes the incoming DHCP packet on.
void lwip_dhcp_on_extra_option(struct dhcp *dhcp, uint8_t state, uint8_t option, uint8_t len,
                                struct pbuf *p, uint16_t offset)
{
    static const char unrestricted[] = "urn:ietf:params:capport:unrestricted";
    uint8_t value[CONNECT_DHCP_MAX_OPT_VALUE] = {0};
    uint16_t copy_len = len < CONNECT_DHCP_MAX_OPT_VALUE ? len : CONNECT_DHCP_MAX_OPT_VALUE;
    pbuf_copy_partial(p, value, copy_len, offset);

    bool capport_captive = false;
    if (option == 114) {
        bool is_unrestricted =
            len == sizeof(unrestricted) - 1 &&
            copy_len == len &&
            memcmp(value, unrestricted, len) == 0;
        capport_captive = !is_unrestricted;
    }

    portENTER_CRITICAL(&s_dhcp_detail_mux);
    if (option == 114) {
        s_dhcp_detail.capport_option_present = true;
        if (capport_captive) s_dhcp_detail.capport_option_captive = true;
    }
    if (s_dhcp_detail.num_raw_options >= CONNECT_DHCP_MAX_OPTIONS) {
        portEXIT_CRITICAL(&s_dhcp_detail_mux);
        return;
    }

    connect_dhcp_raw_option_t *entry = &s_dhcp_detail.raw_options[s_dhcp_detail.num_raw_options++];
    entry->code = option;
    entry->len = len; // original on-wire length, even if the copy below is truncated
    memcpy(entry->value, value, copy_len);
    portEXIT_CRITICAL(&s_dhcp_detail_mux);
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    if (id == IP_EVENT_ETH_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

        connect_dhcp_detail_t detail = { .valid = true };
        esp_ip4addr_ntoa(&event->ip_info.ip, detail.ip, sizeof(detail.ip));
        esp_ip4addr_ntoa(&event->ip_info.gw, detail.gateway, sizeof(detail.gateway));
        esp_ip4addr_ntoa(&event->ip_info.netmask, detail.netmask, sizeof(detail.netmask));

        esp_netif_dns_info_t dns;
        if (esp_netif_get_dns_info(event->esp_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK &&
            dns.ip.type == ESP_IPADDR_TYPE_V4) {
            esp_ip4addr_ntoa(&dns.ip.u_addr.ip4, detail.dns_main, sizeof(detail.dns_main));
        }
        if (esp_netif_get_dns_info(event->esp_netif, ESP_NETIF_DNS_BACKUP, &dns) == ESP_OK &&
            dns.ip.type == ESP_IPADDR_TYPE_V4) {
            esp_ip4addr_ntoa(&dns.ip.u_addr.ip4, detail.dns_backup, sizeof(detail.dns_backup));
        }

        // CAVEAT: lease/renew/rebind timers (DHCP options 51/58/59)
        // aren't exposed via esp_netif's public API at all -- this
        // reaches into lwIP's own struct dhcp via the underlying
        // struct netif*. Field names (offered_t0_lease/t1_renew/
        // t2_rebind) confirmed against espressif/esp-lwip (this
        // project's actual lwIP fork), but not against the exact
        // pinned IDF version -- re-check lwip/dhcp.h if a future IDF
        // bump changes them; fields left at 0 costs nothing if so.
        struct netif *lwip_netif = esp_netif_get_netif_impl(event->esp_netif);
        struct dhcp *dhcp = lwip_netif ? netif_dhcp_data(lwip_netif) : NULL;
        if (dhcp) {
            detail.lease_time_s = dhcp->offered_t0_lease;
            detail.renew_time_s = dhcp->offered_t1_renew;
            detail.rebind_time_s = dhcp->offered_t2_rebind;
        }

        portENTER_CRITICAL(&s_dhcp_detail_mux);
        // Preserve options captured by lwIP while the DHCP packet was parsed.
        detail.capport_option_present = s_dhcp_detail.capport_option_present;
        detail.capport_option_captive = s_dhcp_detail.capport_option_captive;
        detail.num_raw_options = s_dhcp_detail.num_raw_options;
        memcpy(detail.raw_options, s_dhcp_detail.raw_options, sizeof(detail.raw_options));
        s_dhcp_detail = detail;
        s_have_ip = true;
        portEXIT_CRITICAL(&s_dhcp_detail_mux);
        portENTER_CRITICAL(&s_operation_mux);
        if (s_operation == CONNECT_OP_DHCP_FLUSH) s_operation = CONNECT_OP_NONE;
        portEXIT_CRITICAL(&s_operation_mux);
        ESP_LOGI(TAG, "DHCPv4 lease: IP=%s GW=%s MASK=%s DNS=%s/%s "
                      "lease=%" PRIu32 "s renew=%" PRIu32 "s rebind=%" PRIu32 "s (%u raw options captured)",
                 detail.ip, detail.gateway, detail.netmask,
                 detail.dns_main[0] ? detail.dns_main : "(none)",
                 detail.dns_backup[0] ? detail.dns_backup : "(none)",
                 detail.lease_time_s, detail.renew_time_s, detail.rebind_time_s,
                 detail.num_raw_options);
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
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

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
    if (!eth_handle) return ESP_ERR_INVALID_ARG;
    s_eth_handle = eth_handle;
    s_eth_netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    if (!s_eth_netif) return ESP_ERR_INVALID_STATE;
    s_evt = xEventGroupCreate();
    if (!s_evt) return ESP_ERR_NO_MEM;

#if CONFIG_IDF_TARGET_ESP32P4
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
#endif

    esp_err_t err = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler, NULL);
    if (err != ESP_OK) goto fail;

    err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler, NULL);
    if (err != ESP_OK) {
        esp_event_handler_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler);
        goto fail;
    }

    s_ra_task_started = false;
    if (xTaskCreate(ra_task, "ra", 4096, (void *)eth_handle, 5, &s_ra_task) != pdPASS) {
        s_ra_task = NULL;
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler);
        esp_event_handler_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler);
        err = ESP_ERR_NO_MEM;
        goto fail;
    }

    err = esp_eth_start(eth_handle);
    if (err != ESP_OK) {
        vTaskDelete(s_ra_task);
        s_ra_task = NULL;
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler);
        esp_event_handler_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler);
        goto fail;
    }

    s_eth_enabled = true;
    return ESP_OK;

fail:
    vEventGroupDelete(s_evt);
    s_evt = NULL;
#if CONFIG_IDF_TARGET_ESP32P4
    esp_pm_lock_delete(s_pm_lock);
    s_pm_lock = NULL;
#endif
    return err;
}

static bool operation_begin(connect_op_t operation)
{
    bool accepted = false;
    portENTER_CRITICAL(&s_operation_mux);
    if (s_operation == CONNECT_OP_NONE) {
        s_operation = operation;
        accepted = true;
    }
    portEXIT_CRITICAL(&s_operation_mux);
    return accepted;
}

static void operation_end(connect_op_t operation)
{
    portENTER_CRITICAL(&s_operation_mux);
    if (s_operation == operation) s_operation = CONNECT_OP_NONE;
    portEXIT_CRITICAL(&s_operation_mux);
}

static void publish_address_cleared(void)
{
    portENTER_CRITICAL(&s_dhcp_detail_mux);
    s_have_ip = false;
    memset(&s_dhcp_detail, 0, sizeof(s_dhcp_detail));
    portEXIT_CRITICAL(&s_dhcp_detail_mux);
    xEventGroupClearBits(s_evt, BIT_GOT_IP);
    dispatch_event(CONNECT_EVENT_IP_LOST);
}

esp_err_t connect_set_link(bool enabled)
{
    if (!s_eth_handle || !s_eth_netif) return ESP_ERR_INVALID_STATE;
    connect_op_t operation = enabled ? CONNECT_OP_LINK_ON : CONNECT_OP_LINK_OFF;
    if (!operation_begin(operation)) return ESP_ERR_INVALID_STATE;
    if (enabled == s_eth_enabled) {
        operation_end(operation);
        return ESP_OK;
    }

    esp_err_t err = enabled ? esp_eth_start(s_eth_handle) : esp_eth_stop(s_eth_handle);
    if (err != ESP_OK) {
        operation_end(operation);
        return err;
    }
    s_eth_enabled = enabled;

    if (!enabled) {
        bool changed;
        portENTER_CRITICAL(&s_dhcp_detail_mux);
        changed = s_link_up || s_have_ip || s_dhcp_detail.valid;
        s_link_up = false;
        s_have_ip = false;
        memset(&s_dhcp_detail, 0, sizeof(s_dhcp_detail));
        portEXIT_CRITICAL(&s_dhcp_detail_mux);
        xEventGroupClearBits(s_evt, BIT_GOT_IP);
        if (changed) dispatch_event(CONNECT_EVENT_LINK_DOWN);
        // stop may not generate DISCONNECTED if carrier was already absent.
    }
    // Carrier may arrive later or remain absent indefinitely.
    operation_end(operation);
    return ESP_OK;
}

esp_err_t connect_flush_dhcp(void)
{
    if (!s_eth_netif) return ESP_ERR_INVALID_STATE;
    bool link_up;
    portENTER_CRITICAL(&s_dhcp_detail_mux);
    link_up = s_link_up;
    portEXIT_CRITICAL(&s_dhcp_detail_mux);
    if (!link_up) return ESP_ERR_INVALID_STATE;
    if (!operation_begin(CONNECT_OP_DHCP_FLUSH)) return ESP_ERR_INVALID_STATE;

    esp_err_t err = esp_netif_dhcpc_stop(s_eth_netif);
    if (err != ESP_OK) {
        operation_end(CONNECT_OP_DHCP_FLUSH);
        return err;
    }
    esp_netif_ip_info_t empty = {0};
    err = esp_netif_set_ip_info(s_eth_netif, &empty);
    publish_address_cleared();
    esp_err_t restart_err = esp_netif_dhcpc_start(s_eth_netif);
    // DHCP acquisition may never complete if no server responds.
    operation_end(CONNECT_OP_DHCP_FLUSH);
    return err != ESP_OK ? err : restart_err;
}

esp_err_t connect_wait_for_ip(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(s_evt, BIT_GOT_IP, pdFALSE, pdTRUE, timeout);
    return (bits & BIT_GOT_IP) ? ESP_OK : ESP_ERR_TIMEOUT;
}
