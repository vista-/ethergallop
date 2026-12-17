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
#include "esp_pm.h"
#include "esp_netif_net_stack.h"
#include "lwip/sockets.h"
#include "lwip/icmp6.h"
#include "lwip/prot/icmp6.h" // ICMP6_TYPE_RA and other ICMPv6 type constants
#include "lwip/prot/ip6.h"
#include "lwip/netif.h"
#include "lwip/nd6.h"
#include "lwip/dns.h"
#include "lwip/dhcp6.h"
#include "lwip/inet_chksum.h"
#include "lwip/dhcp.h" // struct dhcp -- see the caveat in ip_event_handler()
#include "lwip/pbuf.h" // pbuf_copy_partial() -- for reading option bytes in lwip_dhcp_on_extra_option()
#include "icmp6_ra_proto.h"
#include "connect.h"

static const char *TAG = "connect";
static EventGroupHandle_t s_evt;
#define BIT_LINK_UP BIT1

/* ============================================================
 * Link/IP event pub-sub
 * ============================================================ */
#define MAX_CONNECT_CBS 4
typedef struct {
    connect_event_cb_t cb;
    void *ctx;
} cb_slot_t;

static cb_slot_t s_cbs[MAX_CONNECT_CBS];
static bool s_link_up = false;
static bool s_have_ip = false;
static esp_eth_handle_t s_eth_handle;
static esp_netif_t *s_eth_netif;
static bool s_eth_enabled;
static portMUX_TYPE s_operation_mux = portMUX_INITIALIZER_UNLOCKED;
typedef enum { CONNECT_OP_NONE, CONNECT_OP_LINK_ON, CONNECT_OP_LINK_OFF, CONNECT_OP_ADDRESS_FLUSH } connect_op_t;
static connect_op_t s_operation;
static connect_dhcp_detail_t s_dhcp_detail;
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static connect_ipv6_detail_t s_ipv6_detail;
static TickType_t s_ra_expiry_tick;
static netif_ext_callback_t s_ipv6_callback;
ESP_EVENT_DEFINE_BASE(CONNECT_IPV6_EVENT);
enum { IPV6_ADDRESSES_CHANGED };
static void dispatch_event(connect_event_t event);

static void reset_ipv6_state_locked(void)
{
    bool dhcp6_enabled = s_ipv6_detail.dhcp6_enabled;
    memset(&s_ipv6_detail, 0, sizeof(s_ipv6_detail));
    s_ipv6_detail.dhcp6_enabled = dhcp6_enabled;
    s_ra_expiry_tick = 0;
}

typedef struct {
    char main[sizeof(s_ipv6_detail.dns_main)];
    char backup[sizeof(s_ipv6_detail.dns_backup)];
} ipv6_dns_t;

static esp_err_t read_ipv6_dns(void *ctx)
{
    ipv6_dns_t *dns_addrs = ctx;
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
        const ip_addr_t *dns = dns_getserver(i);
        if (!dns || !IP_IS_V6(dns) || ip_addr_isany(dns)) continue;
        if (!dns_addrs->main[0]) {
            inet_ntop(AF_INET6, ip_2_ip6(dns), dns_addrs->main, sizeof(dns_addrs->main));
        } else {
            inet_ntop(AF_INET6, ip_2_ip6(dns), dns_addrs->backup, sizeof(dns_addrs->backup));
            break;
        }
    }
    return ESP_OK;
}

static void refresh_ipv6_router_and_dns(void)
{
    ipv6_dns_t dns = {0};
    bool have_dns = esp_netif_tcpip_exec(read_ipv6_dns, &dns) == ESP_OK;
    TickType_t now = xTaskGetTickCount();
    bool changed = false;
    portENTER_CRITICAL(&s_state_mux);
    if (s_link_up && have_dns) {
        changed = strcmp(s_ipv6_detail.dns_main, dns.main) != 0 ||
                  strcmp(s_ipv6_detail.dns_backup, dns.backup) != 0;
        memcpy(s_ipv6_detail.dns_main, dns.main, sizeof(dns.main));
        memcpy(s_ipv6_detail.dns_backup, dns.backup, sizeof(dns.backup));
    }
    if (s_ipv6_detail.ra_router_valid && (int32_t)(now - s_ra_expiry_tick) >= 0) {
        s_ipv6_detail.ra_router_valid = false;
        s_ipv6_detail.ra_router[0] = '\0';
        s_ipv6_detail.ra_router_lifetime_s = 0;
        s_ipv6_detail.ra_router_scope_id = 0;
        changed = true;
    }
    portEXIT_CRITICAL(&s_state_mux);
    if (changed) dispatch_event(CONNECT_EVENT_IPV6_CHANGED);
}

void connect_copy_dhcp_detail(connect_dhcp_detail_t *detail)
{
    connect_snapshot(detail, NULL);
}

static uint32_t s_link_id, s_ipv4_id, s_ipv6_id;

static uint32_t next_id(uint32_t id)
{
    return id == UINT32_MAX ? 1 : id + 1;
}

connect_context_t connect_snapshot(connect_dhcp_detail_t *lease, connect_ipv6_detail_t *ipv6)
{
    portENTER_CRITICAL(&s_state_mux);
    connect_context_t context = {
        .enabled = s_eth_enabled,
        .link_id = s_link_up ? s_link_id : 0,
        .last_link_id = s_link_id,
        .ipv4_id = s_link_up && s_have_ip ? s_ipv4_id : 0,
        .ipv6_id = s_link_up && s_ipv6_detail.global_valid ? s_ipv6_id : 0,
    };
    if (lease) *lease = s_dhcp_detail;
    if (ipv6) *ipv6 = s_ipv6_detail;
    portEXIT_CRITICAL(&s_state_mux);
    return context;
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
    cb_slot_t listeners[MAX_CONNECT_CBS];
    portENTER_CRITICAL(&s_state_mux);
    memcpy(listeners, s_cbs, sizeof(listeners));
    portEXIT_CRITICAL(&s_state_mux);
    for (unsigned i = 0; i < MAX_CONNECT_CBS; ++i) {
        if (listeners[i].cb) listeners[i].cb(event, listeners[i].ctx);
    }
}

esp_err_t connect_register_event_cb(connect_event_cb_t cb, void *ctx)
{
    if (!cb) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_state_mux);
    unsigned i = 0;
    while (i < MAX_CONNECT_CBS && s_cbs[i].cb) ++i;
    if (i == MAX_CONNECT_CBS) {
        portEXIT_CRITICAL(&s_state_mux);
        return ESP_ERR_NO_MEM;
    }
    s_cbs[i] = (cb_slot_t){ .cb = cb, .ctx = ctx };
    bool link = s_link_up, ipv4 = s_have_ip, ipv6 = s_ipv6_detail.global_valid;
    portEXIT_CRITICAL(&s_state_mux);

    // Events can repeat during registration. Replay without holding the state lock.
    if (link) cb(CONNECT_EVENT_LINK_UP, ctx);
    if (ipv4) cb(CONNECT_EVENT_GOT_IP, ctx);
    if (ipv6) cb(CONNECT_EVENT_GOT_IP6, ctx);
    return ESP_OK;
}

static void clear_lease_locked(void)
{
    s_have_ip = false;
    memset(&s_dhcp_detail, 0, sizeof(s_dhcp_detail));
}

static void clear_addresses_locked(void)
{
    clear_lease_locked();
    reset_ipv6_state_locked();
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
        portENTER_CRITICAL(&s_state_mux);
        changed = !s_link_up;
        if (changed) s_link_id = next_id(s_link_id);
        s_link_up = true;
        clear_addresses_locked();
        portEXIT_CRITICAL(&s_state_mux);
        xEventGroupSetBits(s_evt, BIT_LINK_UP);
        // The ESP-IDF Ethernet glue raises the netif before this event;
        // create the link-local address on every link-up, including reconnects.
        esp_err_t ip6_err = esp_netif_create_ip6_linklocal(s_eth_netif);
        if (ip6_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create IPv6 link-local address: %s", esp_err_to_name(ip6_err));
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
        portENTER_CRITICAL(&s_state_mux);
        changed = s_link_up || s_have_ip || s_dhcp_detail.valid;
        s_link_up = false;
        clear_addresses_locked();
        portEXIT_CRITICAL(&s_state_mux);
        xEventGroupClearBits(s_evt, BIT_LINK_UP);
#if CONFIG_IDF_TARGET_ESP32P4
        esp_pm_lock_release(s_pm_lock);
#endif
        portENTER_CRITICAL(&s_operation_mux);
        if (s_operation == CONNECT_OP_LINK_OFF) s_operation = CONNECT_OP_NONE;
        portEXIT_CRITICAL(&s_operation_mux);
        if (changed) dispatch_event(CONNECT_EVENT_LINK_DOWN);
        dispatch_event(CONNECT_EVENT_IP6_LOST);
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
            pbuf_memcmp(p, offset, unrestricted, len) == 0;
        capport_captive = !is_unrestricted;
    }

    portENTER_CRITICAL(&s_state_mux);
    if (option == 114) {
        s_dhcp_detail.capport_option_present = true;
        if (capport_captive) s_dhcp_detail.capport_option_captive = true;
    }
    if (s_dhcp_detail.num_raw_options >= CONNECT_DHCP_MAX_OPTIONS) {
        portEXIT_CRITICAL(&s_state_mux);
        return;
    }

    connect_dhcp_raw_option_t *entry = &s_dhcp_detail.raw_options[s_dhcp_detail.num_raw_options++];
    entry->code = option;
    entry->len = len; // original on-wire length, even if the copy below is truncated
    memcpy(entry->value, value, copy_len);
    portEXIT_CRITICAL(&s_state_mux);
}

static void ipv6_netif_callback(struct netif *netif, netif_nsc_reason_t reason,
                                const netif_ext_callback_args_t *args)
{
    if (netif != esp_netif_get_netif_impl(s_eth_netif) ||
        !(reason & LWIP_NSC_IPV6_ADDR_STATE_CHANGED)) return;

    int index = args->ipv6_addr_state_changed.addr_index;
    uint8_t old_state = args->ipv6_addr_state_changed.old_state;
    uint8_t new_state = netif_ip6_addr_state(netif, index);
    bool was_valid = ip6_addr_isvalid(old_state);
    bool is_valid = ip6_addr_isvalid(new_state);
    if (was_valid == is_valid) return;
    if (is_valid) {
        char address[INET6_ADDRSTRLEN];
        ip6addr_ntoa_r(netif_ip6_addr(netif, index), address, sizeof(address));
        ESP_LOGI(TAG, "IPv6 %s address: %s", index == 0 ? "link-local" : "SLAAC", address);
    }

    // Keep subscriber callbacks off the lwIP core, even when an address expires.
    esp_err_t err = esp_event_post(CONNECT_IPV6_EVENT, IPV6_ADDRESSES_CHANGED, NULL, 0, 0);
    if (err != ESP_OK) ESP_LOGW(TAG, "IPv6 address event failed: %s", esp_err_to_name(err));
}

typedef struct {
    esp_ip6_addr_t addresses[LWIP_IPV6_NUM_ADDRESSES];
    int count;
} ipv6_addresses_t;

static esp_err_t read_ipv6_addresses(void *ctx)
{
    ipv6_addresses_t *snapshot = ctx;
    snapshot->count = esp_netif_get_all_ip6(s_eth_netif, snapshot->addresses);
    return ESP_OK;
}

static void ipv6_address_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    ipv6_addresses_t snapshot;
    esp_err_t err = esp_netif_tcpip_exec(read_ipv6_addresses, &snapshot);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Reading IPv6 addresses failed: %s", esp_err_to_name(err));
        return;
    }

    char link_local[sizeof(s_ipv6_detail.link_local_addr)] = {0};
    char global[sizeof(s_ipv6_detail.global_addr)] = {0};
    for (int i = 0; i < snapshot.count; ++i) {
        const esp_ip6_addr_t *address = &snapshot.addresses[i];
        esp_ip6_addr_type_t type = esp_netif_ip6_get_addr_type(address);
        if (type == ESP_IP6_ADDR_IS_LINK_LOCAL && !link_local[0]) {
            inet_ntop(AF_INET6, address->addr, link_local, sizeof(link_local));
        } else if (type == ESP_IP6_ADDR_IS_GLOBAL && !global[0]) {
            inet_ntop(AF_INET6, address->addr, global, sizeof(global));
        }
    }

    bool global_changed = false;
    bool link_local_changed = false;
    portENTER_CRITICAL(&s_state_mux);
    if (s_link_up) {
        global_changed = strcmp(global, s_ipv6_detail.global_addr) != 0;
        if (global_changed && global[0]) s_ipv6_id = next_id(s_ipv6_id);
        link_local_changed = strcmp(link_local, s_ipv6_detail.link_local_addr) != 0;
        memcpy(s_ipv6_detail.global_addr, global, sizeof(global));
        memcpy(s_ipv6_detail.link_local_addr, link_local, sizeof(link_local));
        s_ipv6_detail.global_valid = global[0] != '\0';
        s_ipv6_detail.link_local_valid = link_local[0] != '\0';
    }
    portEXIT_CRITICAL(&s_state_mux);

    if (global_changed) {
        dispatch_event(global[0] ? CONNECT_EVENT_GOT_IP6 : CONNECT_EVENT_IP6_LOST);
    } else if (link_local_changed) {
        dispatch_event(CONNECT_EVENT_IPV6_CHANGED);
    }
}

static esp_err_t read_lease_timers(void *arg)
{
    connect_dhcp_detail_t *detail = arg;
    struct netif *netif = esp_netif_get_netif_impl(s_eth_netif);
    struct dhcp *dhcp = netif ? netif_dhcp_data(netif) : NULL;
    if (dhcp) {
        detail->lease_time_s = dhcp->offered_t0_lease;
        detail->renew_time_s = dhcp->offered_t1_renew;
        detail->rebind_time_s = dhcp->offered_t2_rebind;
    }
    return ESP_OK;
}

static void publish_address_cleared(bool force)
{
    portENTER_CRITICAL(&s_state_mux);
    bool had_lease = s_have_ip;
    if (had_lease || force) clear_lease_locked();
    portEXIT_CRITICAL(&s_state_mux);
    if (had_lease || force) dispatch_event(CONNECT_EVENT_IP_LOST);
}

static void ip_event_handler(void *arg, esp_event_base_t base, int32_t id, void *event_data)
{
    ip_event_got_ip_t *event = event_data;
    if (!event || event->esp_netif != s_eth_netif) return;
    if (id == IP_EVENT_ETH_LOST_IP) {
        publish_address_cleared(false);
    } else if (id == IP_EVENT_ETH_GOT_IP) {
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

        // ESP-NETIF does not expose the three DHCP timers.
        esp_err_t timer_err = esp_netif_tcpip_exec(read_lease_timers, &detail);
        if (timer_err != ESP_OK) ESP_LOGW(TAG, "Reading DHCP timers failed: %s", esp_err_to_name(timer_err));

        portENTER_CRITICAL(&s_state_mux);
        // Preserve options captured by lwIP while the DHCP packet was parsed.
        detail.capport_option_present = s_dhcp_detail.capport_option_present;
        detail.capport_option_captive = s_dhcp_detail.capport_option_captive;
        detail.num_raw_options = s_dhcp_detail.num_raw_options;
        memcpy(detail.raw_options, s_dhcp_detail.raw_options, sizeof(detail.raw_options));
        if (!s_have_ip || strcmp(detail.ip, s_dhcp_detail.ip) != 0)
            s_ipv4_id = next_id(s_ipv4_id);
        s_dhcp_detail = detail;
        s_have_ip = true;
        portEXIT_CRITICAL(&s_state_mux);
        ESP_LOGI(TAG, "DHCPv4 lease: IP=%s GW=%s MASK=%s DNS=%s/%s "
                      "lease=%" PRIu32 "s renew=%" PRIu32 "s rebind=%" PRIu32 "s (%u raw options captured)",
                 detail.ip, detail.gateway, detail.netmask,
                 detail.dns_main[0] ? detail.dns_main : "(none)",
                 detail.dns_backup[0] ? detail.dns_backup : "(none)",
                 detail.lease_time_s, detail.renew_time_s, detail.rebind_time_s,
                 detail.num_raw_options);
        dispatch_event(CONNECT_EVENT_GOT_IP);
    }
}

/* ============================================================
 * IPv6 Router Advertisement detection
 * ============================================================ */
static bool decode_ra(uint8_t *packet, size_t length, icmp6_ra_hdr_t *ra)
{
    struct ip6_hdr ip6;
    if (length < IP6_HLEN + sizeof(*ra)) return false;
    memcpy(&ip6, packet, IP6_HLEN);

    // Raw IPv6 sockets include the IPv6 header and deliver before ICMPv6 validation.
    uint16_t plen = IP6H_PLEN(&ip6);
    if (IP6H_V(&ip6) != 6 || IP6H_NEXTH(&ip6) != IP6_NEXTH_ICMP6 ||
        IP6H_HOPLIM(&ip6) != 255 || plen < sizeof(*ra) ||
        plen > length - IP6_HLEN) return false;

    memcpy(ra, packet + IP6_HLEN, sizeof(*ra));
    if (ra->type != ICMP6_TYPE_RA || ra->code != 0) return false;

    ip6_addr_t source, destination;
    ip6_addr_copy_from_packed(source, ip6.src);
    ip6_addr_copy_from_packed(destination, ip6.dest);
    if (!ip6_addr_islinklocal(&source)) return false;

    struct pbuf payload = {
        .payload = packet + IP6_HLEN,
        .len = plen,
        .tot_len = plen,
    };
    return ip6_chksum_pseudo(&payload, IP6_NEXTH_ICMP6, plen, &source, &destination) == 0;
}

static bool update_ra_locked(const icmp6_ra_hdr_t *ra, const char *source, uint8_t scope_id)
{
    connect_ipv6_detail_t *detail = &s_ipv6_detail;
    bool managed = ra->flags & ND_RA_FLAG_M;
    bool other = ra->flags & ND_RA_FLAG_O;
    bool changed = !detail->ra_seen || detail->ra_managed != managed || detail->ra_other != other;
    detail->ra_seen = true;
    detail->ra_managed = managed;
    detail->ra_other = other;

    uint16_t lifetime = ntohs(ra->router_lifetime);
    bool same_router = detail->ra_router_scope_id == scope_id && strcmp(detail->ra_router, source) == 0;
    // RFC 4861 §6.3.4: a zero lifetime withdraws only the advertising router.
    if (!lifetime && !same_router) return changed;

    changed = changed || !same_router || detail->ra_router_lifetime_s != lifetime;
    detail->ra_router_lifetime_s = lifetime;
    detail->ra_router_valid = lifetime > 0;
    detail->ra_router_scope_id = lifetime ? scope_id : 0;
    strlcpy(detail->ra_router, lifetime ? source : "", sizeof(detail->ra_router));
    s_ra_expiry_tick = xTaskGetTickCount() + pdMS_TO_TICKS((uint32_t)lifetime * 1000U);
    return changed;
}

static void ra_task(void *arg)
{
    (void)arg;
    xEventGroupWaitBits(s_evt, BIT_LINK_UP, pdFALSE, pdTRUE, portMAX_DELAY);

    int sock = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (sock < 0) {
        ESP_LOGE(TAG, "RA raw socket failed: %s", strerror(errno));
        vTaskDelete(NULL);
        return;
    }

    struct timeval rx_timeout = { .tv_sec = 1 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &rx_timeout, sizeof(rx_timeout));

    uint8_t buf[1500];
    for (;;) {
        xEventGroupWaitBits(s_evt, BIT_LINK_UP, pdFALSE, pdTRUE, portMAX_DELAY);
        struct sockaddr_in6 src = {0};
        socklen_t slen = sizeof(src);
        int n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&src, &slen);
        // Also refresh resolver state on timeout: lwIP's DHCPv6 client
        // processes the RA independently and may install DNS just after it.
        refresh_ipv6_router_and_dns();
        icmp6_ra_hdr_t ra;
        if (n < 0 || !decode_ra(buf, (size_t)n, &ra)) continue;

        char addrstr[46];
        int ifindex = esp_netif_get_netif_impl_index(s_eth_netif);
        if (ifindex <= 0 || src.sin6_scope_id != (uint32_t)ifindex ||
            !inet_ntop(AF_INET6, &src.sin6_addr, addrstr, sizeof(addrstr))) continue;
        portENTER_CRITICAL(&s_state_mux);
        bool changed = s_link_up && update_ra_locked(&ra, addrstr, ifindex);
        portEXIT_CRITICAL(&s_state_mux);
        if (changed) dispatch_event(CONNECT_EVENT_IPV6_CHANGED);
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
static esp_err_t start_ipv6(void *ctx)
{
    struct netif *netif = esp_netif_get_netif_impl(s_eth_netif);
    if (!netif) return ESP_ERR_INVALID_STATE;

#if CONFIG_LWIP_IPV6_DHCP6
    if (dhcp6_enable_stateless(netif) != ERR_OK) return ESP_FAIL;
    portENTER_CRITICAL(&s_state_mux);
    s_ipv6_detail.dhcp6_enabled = true;
    portEXIT_CRITICAL(&s_state_mux);
#endif
    netif_add_ext_callback(&s_ipv6_callback, ipv6_netif_callback);
    return ESP_OK;
}

static esp_err_t stop_ipv6(void *ctx)
{
    netif_remove_ext_callback(&s_ipv6_callback);
#if CONFIG_LWIP_IPV6_DHCP6
    dhcp6_cleanup(esp_netif_get_netif_impl(s_eth_netif));
    portENTER_CRITICAL(&s_state_mux);
    s_ipv6_detail.dhcp6_enabled = false;
    portEXIT_CRITICAL(&s_state_mux);
#endif
    return ESP_OK;
}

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
    if (err != ESP_OK) goto unregister_eth;
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, ip_event_handler, NULL);
    if (err != ESP_OK) goto unregister_ipv4;
    err = esp_event_handler_register(CONNECT_IPV6_EVENT, IPV6_ADDRESSES_CHANGED,
                                     ipv6_address_event_handler, NULL);
    if (err != ESP_OK) goto unregister_loss;

    err = esp_netif_tcpip_exec(start_ipv6, NULL);
    if (err != ESP_OK) goto unregister_ipv6;

    TaskHandle_t ra_task_handle;
    if (xTaskCreate(ra_task, "ra", 4096, NULL, 5, &ra_task_handle) != pdPASS) {
        err = ESP_ERR_NO_MEM;
        goto cleanup_ipv6;
    }

    err = esp_eth_start(eth_handle);
    if (err != ESP_OK) {
        vTaskDelete(ra_task_handle);
        goto cleanup_ipv6;
    }

    portENTER_CRITICAL(&s_state_mux);
    s_eth_enabled = true;
    portEXIT_CRITICAL(&s_state_mux);
    return ESP_OK;

cleanup_ipv6:
    esp_netif_tcpip_exec(stop_ipv6, NULL);
unregister_ipv6:
    esp_event_handler_unregister(CONNECT_IPV6_EVENT, IPV6_ADDRESSES_CHANGED, ipv6_address_event_handler);
unregister_loss:
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_LOST_IP, ip_event_handler);
unregister_ipv4:
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, ip_event_handler);
unregister_eth:
    esp_event_handler_unregister(ETH_EVENT, ESP_EVENT_ANY_ID, eth_event_handler);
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

esp_err_t connect_set_link(bool enabled)
{
    if (!s_eth_handle || !s_eth_netif) return ESP_ERR_INVALID_STATE;
    connect_op_t operation = enabled ? CONNECT_OP_LINK_ON : CONNECT_OP_LINK_OFF;
    if (!operation_begin(operation)) return ESP_ERR_INVALID_STATE;
    if (enabled == connect_snapshot(NULL, NULL).enabled) {
        operation_end(operation);
        return ESP_OK;
    }

    esp_err_t err = enabled ? esp_eth_start(s_eth_handle) : esp_eth_stop(s_eth_handle);
    if (err != ESP_OK) {
        operation_end(operation);
        return err;
    }
    portENTER_CRITICAL(&s_state_mux);
    s_eth_enabled = enabled;
    bool changed = false;
    if (!enabled) {
        changed = s_link_up || s_have_ip || s_dhcp_detail.valid;
        s_link_up = false;
        clear_addresses_locked();
    }
    portEXIT_CRITICAL(&s_state_mux);
    if (!enabled) {
        xEventGroupClearBits(s_evt, BIT_LINK_UP);
        if (changed) dispatch_event(CONNECT_EVENT_LINK_DOWN);
        dispatch_event(CONNECT_EVENT_IP6_LOST);
        // stop may not generate DISCONNECTED if carrier was already absent.
    }
    dispatch_event(CONNECT_EVENT_ENABLED_CHANGED);
    // Carrier may arrive later or remain absent indefinitely.
    operation_end(operation);
    return ESP_OK;
}

static esp_err_t restart_slaac(void *ctx)
{
    struct netif *netif = esp_netif_get_netif_impl(s_eth_netif);
    if (!netif || !netif_is_up(netif) || !netif_is_link_up(netif)) return ESP_ERR_INVALID_STATE;

    // Keep slot zero for link-local so lwIP can send Router Solicitations.
    for (int i = 1; i < LWIP_IPV6_NUM_ADDRESSES; ++i) {
        if (!netif_ip6_addr_isstatic(netif, i)) {
            netif_ip6_addr_set_state(netif, i, IP6_ADDR_INVALID);
        }
    }
    nd6_restart_netif(netif);
    return ESP_OK;
}

esp_err_t connect_flush_addresses(void)
{
    if (!s_eth_netif) return ESP_ERR_INVALID_STATE;
    bool link_up;
    portENTER_CRITICAL(&s_state_mux);
    link_up = s_link_up;
    portEXIT_CRITICAL(&s_state_mux);
    if (!link_up) return ESP_ERR_INVALID_STATE;
    if (!operation_begin(CONNECT_OP_ADDRESS_FLUSH)) return ESP_ERR_INVALID_STATE;

    esp_err_t ipv6_err = esp_netif_tcpip_exec(restart_slaac, NULL);
    esp_err_t err = esp_netif_dhcpc_stop(s_eth_netif);
    if (err == ESP_OK || err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        esp_netif_ip_info_t empty = {0};
        err = esp_netif_set_ip_info(s_eth_netif, &empty);
        publish_address_cleared(true);
        esp_err_t restart_err = esp_netif_dhcpc_start(s_eth_netif);
        if (err == ESP_OK) err = restart_err;
    }
    operation_end(CONNECT_OP_ADDRESS_FLUSH);
    return err != ESP_OK ? err : ipv6_err;
}
