#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netdb.h>
#include <unistd.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/ip4_addr.h"
#include "lwip/inet.h"
#include "lwip/pbuf.h"
#include "lwip/raw.h"
#include "lwip/tcpip.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip4.h"

#include "icmp_proto.h"
#include "pmtud.h"

static const char *TAG = "netdiag/pmtud";

#define PMTUD_TARGET_HOST       "1.1.1.1"
#define PMTUD_MIN_MTU           68U
#define PMTUD_MAX_MTU           1500U
#define PMTUD_IP_HEADER_LEN     20U
#define PMTUD_TIMEOUT_MS        600U
#define PMTUD_MAX_PROBES        12U
#define PMTUD_TIMEOUT_RETRIES   2U
#define PMTUD_TTL               64U
#define PMTUD_MAGIC             UINT32_C(0x504d5455)

typedef enum {
    PROBE_OK,
    PROBE_TOO_BIG,
    PROBE_IGNORE,
    PROBE_TIMEOUT,
    PROBE_SEND_ERROR,
} probe_result_t;

typedef struct {
    uint8_t version_ihl;
    uint8_t tos;
    uint16_t total_len;
    uint16_t id;
    uint16_t offset;
    uint8_t ttl;
    uint8_t protocol;
    uint16_t checksum;
    uint32_t src;
    uint32_t dst;
} __attribute__((packed)) ipv4_wire_hdr_t;

typedef struct {
    uint32_t magic;
    uint32_t size;
} __attribute__((packed)) probe_payload_t;

typedef struct probe_context probe_context_t;
typedef struct raw_pcb raw_pcb_t;
typedef probe_result_t (*probe_fn_t)(void *ctx, uint16_t size, uint16_t *hint);

struct probe_context {
    raw_pcb_t *pcb;
    struct netif *netif;
    SemaphoreHandle_t event;
    uint32_t src_addr;
    uint32_t dst_addr;
    uint16_t ip_id;
    uint16_t sequence;
    uint16_t expected_size;
    uint16_t max_mtu;
    uint16_t next_hop_mtu;
    probe_result_t result;
    int send_error;
    bool awaiting_response;
};

typedef struct {
    probe_context_t *ctx;
    uint16_t size;
    uint16_t sequence;
    const uint8_t *packet;
    size_t packet_len;
    int error;
} send_command_t;

static uint16_t checksum(const void *data, size_t len)
{
    const uint8_t *bytes = data;
    uint32_t sum = 0;
    while (len >= 2) {
        sum += ((uint16_t)bytes[0] << 8) | bytes[1];
        bytes += 2;
        len -= 2;
    }
    if (len != 0) sum += (uint16_t)bytes[0] << 8;
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    return (uint16_t)~sum;
}

static bool build_probe_packet(uint8_t *packet, size_t capacity, size_t *packet_len,
                               uint32_t src_addr, uint32_t dst_addr, uint16_t size,
                               uint16_t ip_id, uint16_t sequence)
{
    if (!packet || !packet_len || size < PMTUD_MIN_MTU || size > PMTUD_MAX_MTU ||
        capacity < size) return false;

    memset(packet, 0, size);
    ipv4_wire_hdr_t *ip = (ipv4_wire_hdr_t *)packet;
    ip->version_ihl = 0x45;
    ip->total_len = htons(size);
    ip->id = htons(ip_id);
    ip->offset = htons(0x4000); /* Don't Fragment */
    ip->ttl = PMTUD_TTL;
    ip->protocol = IP_PROTO_ICMP;
    ip->src = src_addr;
    ip->dst = dst_addr;
    ip->checksum = htons(checksum(ip, sizeof(*ip)));

    uint8_t *icmp = packet + PMTUD_IP_HEADER_LEN;
    icmp[0] = ICMP_TYPE_ECHO_REQUEST;
    icmp[1] = 0;
    uint16_t wire_id = htons(ip_id);
    uint16_t wire_seq = htons(sequence);
    memcpy(icmp + 4, &wire_id, sizeof(wire_id));
    memcpy(icmp + 6, &wire_seq, sizeof(wire_seq));
    probe_payload_t payload = { .magic = htonl(PMTUD_MAGIC), .size = htonl(size) };
    memcpy(icmp + 8, &payload, sizeof(payload));
    uint16_t icmp_sum = htons(checksum(icmp, size - PMTUD_IP_HEADER_LEN));
    memcpy(icmp + 2, &icmp_sum, sizeof(icmp_sum));
    *packet_len = size;
    return true;
}

/* Parses the full IPv4 packet delivered to lwIP's IPv4 raw callback. */
static probe_result_t parse_icmp_packet(const uint8_t *packet, size_t packet_len,
                                        uint32_t local_addr, uint32_t target_addr,
                                        uint16_t ip_id, uint16_t sequence,
                                        uint16_t expected_size, uint16_t *mtu)
{
    if (!packet || packet_len < sizeof(ipv4_wire_hdr_t)) return PROBE_IGNORE;
    const ipv4_wire_hdr_t *outer = (const ipv4_wire_hdr_t *)packet;
    size_t outer_hdr_len = (outer->version_ihl & 0x0fU) * 4U;
    uint16_t outer_len = ntohs(outer->total_len);
    if ((outer->version_ihl >> 4) != 4 || outer_hdr_len < sizeof(*outer) ||
        outer_hdr_len > packet_len || outer_len < outer_hdr_len + sizeof(icmp_echo_hdr_t) ||
        outer_len > packet_len || outer->protocol != IP_PROTO_ICMP ||
        outer->dst != local_addr || checksum(packet, outer_hdr_len) != 0) return PROBE_IGNORE;
    const uint8_t *icmp = packet + outer_hdr_len;
    size_t len = outer_len - outer_hdr_len;
    if (checksum(icmp, len) != 0) return PROBE_IGNORE;

    if (icmp[0] == ICMP_TYPE_ECHO_REPLY && icmp[1] == 0 &&
        outer->src == target_addr) {
        uint16_t id, seq;
        memcpy(&id, icmp + 4, sizeof(id));
        memcpy(&seq, icmp + 6, sizeof(seq));
        if (ntohs(id) != ip_id || ntohs(seq) != sequence || outer_len != expected_size ||
            len < sizeof(icmp_echo_hdr_t) + sizeof(probe_payload_t)) return PROBE_IGNORE;
        probe_payload_t payload;
        memcpy(&payload, icmp + sizeof(icmp_echo_hdr_t), sizeof(payload));
        if (ntohl(payload.magic) != PMTUD_MAGIC || ntohl(payload.size) != expected_size)
            return PROBE_IGNORE;
        return PROBE_OK;
    }

    if (icmp[0] != ICMP_TYPE_DEST_UNREACH || icmp[1] != ICMP_CODE_FRAG_NEEDED ||
        len < sizeof(icmp_frag_needed_hdr_t) + sizeof(ipv4_wire_hdr_t) + sizeof(icmp_echo_hdr_t))
        return PROBE_IGNORE;

    const ipv4_wire_hdr_t *quoted = (const ipv4_wire_hdr_t *)(icmp + sizeof(icmp_frag_needed_hdr_t));
    size_t quoted_hdr_len = (quoted->version_ihl & 0x0fU) * 4U;
    if ((quoted->version_ihl >> 4) != 4 || quoted_hdr_len < sizeof(*quoted) ||
        len < sizeof(icmp_frag_needed_hdr_t) + quoted_hdr_len + sizeof(icmp_echo_hdr_t) ||
        quoted->protocol != IP_PROTO_ICMP || quoted->src != local_addr || quoted->dst != target_addr ||
        ntohs(quoted->id) != ip_id || (ntohs(quoted->offset) & 0x4000U) == 0 ||
        checksum(quoted, quoted_hdr_len) != 0) return PROBE_IGNORE;

    uint16_t quoted_len = ntohs(quoted->total_len);
    if (quoted_len != expected_size || quoted_len < quoted_hdr_len + sizeof(icmp_echo_hdr_t))
        return PROBE_IGNORE;
    const uint8_t *quoted_icmp = (const uint8_t *)quoted + quoted_hdr_len;
    if (quoted_icmp[0] != ICMP_TYPE_ECHO_REQUEST || quoted_icmp[1] != 0)
        return PROBE_IGNORE;
    uint16_t id, seq;
    memcpy(&id, quoted_icmp + 4, sizeof(id));
    memcpy(&seq, quoted_icmp + 6, sizeof(seq));
    if (ntohs(id) != ip_id || ntohs(seq) != sequence) return PROBE_IGNORE;

    const icmp_frag_needed_hdr_t *frag = (const icmp_frag_needed_hdr_t *)icmp;
    if (mtu) *mtu = ntohs(frag->next_hop_mtu);
    return PROBE_TOO_BIG;
}

static bool discover_with_probe(probe_fn_t probe, void *ctx, uint16_t max_mtu,
                                uint16_t *found_mtu)
{
    if (max_mtu < PMTUD_MIN_MTU) return false;
    uint16_t hint = 0;
    probe_result_t floor = probe(ctx, PMTUD_MIN_MTU, &hint);
    if (floor != PROBE_OK) return false;

    if (max_mtu == PMTUD_MIN_MTU) {
        *found_mtu = PMTUD_MIN_MTU;
        return true;
    }
    probe_result_t ceiling = probe(ctx, max_mtu, &hint);
    if (ceiling == PROBE_OK) {
        *found_mtu = max_mtu;
        return true;
    }
    if (ceiling != PROBE_TOO_BIG) return false; /* Silence is not evidence. */

    uint16_t low = PMTUD_MIN_MTU;
    uint16_t high = max_mtu; /* Exclusive failing bound established by this response. */
    if (hint >= PMTUD_MIN_MTU && hint < high) high = (uint16_t)(hint + 1);

    for (unsigned i = 0; i < PMTUD_MAX_PROBES && high > low + 1U; ++i) {
        uint16_t candidate = (uint16_t)(low + (high - low) / 2);
        hint = 0;
        probe_result_t r = probe(ctx, candidate, &hint);
        if (r == PROBE_OK) {
            low = candidate;
        } else if (r == PROBE_TOO_BIG) {
            high = candidate;
            if (hint >= PMTUD_MIN_MTU && hint < high) high = (uint16_t)(hint + 1);
        } else {
            return false;
        }
    }
    if (high != (uint16_t)(low + 1)) return false;
    *found_mtu = low;
    return true;
}

static u8_t raw_receive(void *arg, raw_pcb_t *pcb, struct pbuf *p, const ip_addr_t *src)
{
    (void)pcb;
    probe_context_t *ctx = arg;
    uint16_t mtu = 0;
    if (p->tot_len > PMTUD_MAX_MTU) return 0;
    uint8_t *buf = malloc(p->tot_len);
    if (!buf) return 0;
    u16_t copied = pbuf_copy_partial(p, buf, p->tot_len, 0);
    probe_result_t r = copied == p->tot_len
        ? parse_icmp_packet(buf, p->tot_len, ctx->src_addr, ctx->dst_addr,
                            ctx->ip_id, ctx->sequence, ctx->expected_size, &mtu)
        : PROBE_IGNORE;
    free(buf);
    if (r != PROBE_OK && r != PROBE_TOO_BIG) return 0;
    if (r == PROBE_OK && ip4_addr_get_u32(ip_2_ip4(src)) != ctx->dst_addr) return 0;
    if (!ctx->awaiting_response) return 0;
    ctx->awaiting_response = false;
    ctx->result = r;
    ctx->next_hop_mtu = mtu;
    xSemaphoreGive(ctx->event);
    pbuf_free(p);
    return 1;
}

static void setup_pcb(void *arg)
{
    probe_context_t *ctx = arg;
    if (!netif_is_up(ctx->netif) || !netif_is_link_up(ctx->netif) ||
        ip4_addr_get_u32(netif_ip4_addr(ctx->netif)) != ctx->src_addr) {
        ctx->send_error = ENETDOWN;
        return;
    }
    ctx->max_mtu = ctx->netif->mtu < PMTUD_MAX_MTU ? ctx->netif->mtu : PMTUD_MAX_MTU;
    if (ctx->max_mtu < PMTUD_MIN_MTU) {
        ctx->send_error = EINVAL;
        return;
    }
    ctx->pcb = raw_new_ip_type(IPADDR_TYPE_V4, IP_PROTO_ICMP);
    if (!ctx->pcb) {
        ctx->send_error = ENOMEM;
    } else {
        raw_bind_netif(ctx->pcb, ctx->netif);
        raw_set_flags(ctx->pcb, RAW_FLAGS_HDRINCL);
        raw_recv(ctx->pcb, raw_receive, ctx);
    }
}

static void send_probe_on_core(void *arg)
{
    send_command_t *cmd = arg;
    probe_context_t *ctx = cmd->ctx;
    ctx->expected_size = cmd->size;
    ctx->sequence = cmd->sequence;
    ctx->result = PROBE_TIMEOUT;
    ctx->next_hop_mtu = 0;
    ctx->awaiting_response = false;
    while (xSemaphoreTake(ctx->event, 0) == pdTRUE) { }
    if (!netif_is_up(ctx->netif) || !netif_is_link_up(ctx->netif) ||
        ip4_addr_get_u32(netif_ip4_addr(ctx->netif)) != ctx->src_addr) {
        cmd->error = ENETDOWN;
        return;
    }
    if (cmd->size > ctx->netif->mtu) {
        cmd->error = EMSGSIZE;
        return;
    }
    /* Packet already contains IPv4; reserve room for Ethernet/ARP output. */
    struct pbuf *p = pbuf_alloc(PBUF_LINK, cmd->packet_len, PBUF_RAM);
    if (!p || pbuf_take(p, cmd->packet, cmd->packet_len) != ERR_OK) {
        if (p) pbuf_free(p);
        cmd->error = ENOMEM;
        return;
    }
    ip_addr_t dst, src;
    ip4_addr_t dst4 = { .addr = ctx->dst_addr }, src4 = { .addr = ctx->src_addr };
    ip_addr_copy_from_ip4(dst, dst4);
    ip_addr_copy_from_ip4(src, src4);
    ctx->awaiting_response = true;
    err_t err = raw_sendto_if_src(ctx->pcb, p, &dst, ctx->netif, &src);
    pbuf_free(p);
    if (err != ERR_OK) {
        ctx->awaiting_response = false;
        cmd->error = EIO;
    }
}

static void stop_waiting_on_core(void *arg)
{
    probe_context_t *ctx = arg;
    ctx->awaiting_response = false;
}

static void remove_pcb(void *arg)
{
    probe_context_t *ctx = arg;
    if (ctx->pcb) {
        raw_remove(ctx->pcb);
        ctx->pcb = NULL;
    }
}

static probe_result_t active_probe(void *arg, uint16_t size, uint16_t *hint)
{
    probe_context_t *ctx = arg;
    for (unsigned attempt = 0; attempt <= PMTUD_TIMEOUT_RETRIES; ++attempt) {
        uint16_t sequence = (uint16_t)(ctx->sequence + 1);
        uint8_t *packet = malloc(size);
        if (!packet) {
            ctx->send_error = ENOMEM;
            return PROBE_SEND_ERROR;
        }
        size_t packet_len;
        if (!build_probe_packet(packet, size, &packet_len, ctx->src_addr, ctx->dst_addr,
                                size, ctx->ip_id, sequence)) {
            free(packet);
            ctx->send_error = EINVAL;
            return PROBE_SEND_ERROR;
        }
        send_command_t cmd = { .ctx = ctx, .size = size, .sequence = sequence,
                               .packet = packet, .packet_len = packet_len };
        err_t err = tcpip_callback_wait(send_probe_on_core, &cmd);
        free(packet);
        if (err != ERR_OK || cmd.error) {
            ctx->send_error = cmd.error ? cmd.error : EIO;
            return PROBE_SEND_ERROR;
        }
        TickType_t wait_ticks = pdMS_TO_TICKS(PMTUD_TIMEOUT_MS);
        if (wait_ticks == 0) wait_ticks = 1;
        if (xSemaphoreTake(ctx->event, wait_ticks) == pdTRUE) {
            if (hint) *hint = ctx->next_hop_mtu;
            return ctx->result;
        }
        (void)tcpip_callback_wait(stop_waiting_on_core, ctx);
    }
    return PROBE_TIMEOUT;
}

void pmtud_discover(netdiag_pmtud_result_t *out)
{
    netdiag_pmtud_result_t result = { .ran = true };
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip_info;
    if (!netif || esp_netif_get_ip_info(netif, &ip_info) != ESP_OK || ip_info.ip.addr == 0) {
        result.error = ENODEV;
        goto done;
    }

    probe_context_t ctx = {0};
    ctx.netif = esp_netif_get_netif_impl(netif);
    ctx.src_addr = ip_info.ip.addr;
    if (!ctx.netif) {
        result.error = ENODEV;
        goto done;
    }
    ip4_addr_t target;
    if (!ip4addr_aton(PMTUD_TARGET_HOST, &target)) {
        result.error = EINVAL;
        goto done;
    }
    ctx.dst_addr = ip4_addr_get_u32(&target);
    ctx.ip_id = (uint16_t)esp_random();
    ctx.sequence = (uint16_t)esp_random();
    ctx.event = xSemaphoreCreateBinary();
    if (!ctx.event) {
        result.error = ENOMEM;
        goto done;
    }

    if (tcpip_callback_wait(setup_pcb, &ctx) != ERR_OK) {
        result.error = EIO;
        goto cleanup;
    }
    if (!ctx.pcb) {
        result.error = ctx.send_error ? ctx.send_error : EIO;
        goto cleanup;
    }

    uint16_t mtu = 0;
    if (discover_with_probe(active_probe, &ctx, ctx.max_mtu, &mtu)) {
        result.ok = true;
        result.pmtu = mtu;
    } else {
        result.error = ctx.send_error ? ctx.send_error : ETIMEDOUT;
    }

cleanup:
    if (ctx.pcb) {
        while (tcpip_callback_wait(remove_pcb, &ctx) != ERR_OK) vTaskDelay(pdMS_TO_TICKS(10));
    }
    vSemaphoreDelete(ctx.event);
done:
    if (result.ok) {
        ESP_LOGI(TAG, "PMTUD to %s: %u bytes", PMTUD_TARGET_HOST, result.pmtu);
    } else if (result.ran) {
        ESP_LOGW(TAG, "PMTUD to %s failed: errno=%d", PMTUD_TARGET_HOST, result.error);
    }
    if (out) *out = result;
}

/* IPv6 routers never fragment packets. Success requires a correlated Echo Reply;
 * a smaller bound requires a correlated Packet Too Big quoting this probe.
 * Silence is inconclusive and always fails closed. */
static uint16_t read_u16_be(const uint8_t *b)
{
    return (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
}

static bool icmp6_for_probe(const uint8_t *packet, size_t length, uint16_t id,
                            uint16_t seq, const struct in6_addr *target,
                            const struct sockaddr_in6 *from,
                            bool *too_big, uint16_t *mtu)
{
    size_t off = 0;
    uint8_t next = IPPROTO_ICMPV6;
    if (length >= 40 && (packet[0] >> 4) == 6) {
        next = packet[6]; off = 40;
        while (next == 0 || next == 43 || next == 60 || next == 44) {
            if (off + 8 > length) return false;
            size_t ext_len = next == 44 ? 8 : ((size_t)packet[off + 1] + 1) * 8;
            if (ext_len > length - off) return false;
            next = packet[off]; off += ext_len;
        }
    }
    if (next != IPPROTO_ICMPV6 || off + 8 > length) return false;
    const uint8_t *icmp = packet + off;
    if (icmp[0] == 129 && read_u16_be(icmp + 4) == id && read_u16_be(icmp + 6) == seq &&
        memcmp(&from->sin6_addr, target, sizeof(*target)) == 0 && off + 12 <= length) {
        uint32_t marker; memcpy(&marker, icmp + 8, sizeof(marker));
        if (ntohl(marker) != UINT32_C(0x56364d54)) return false;
        *too_big = false; return true;
    }
    if (icmp[0] != 2 || off + 8 + 40 + 8 > length) return false;
    uint32_t advertised; memcpy(&advertised, icmp + 4, sizeof(advertised));
    advertised = ntohl(advertised);
    const uint8_t *quoted = icmp + 8;
    size_t qlen = length - off - 8;
    if ((quoted[0] >> 4) != 6 || memcmp(quoted + 24, target, sizeof(*target)) != 0) return false;
    uint8_t qnext = quoted[6]; size_t qoff = 40;
    while (qnext == 0 || qnext == 43 || qnext == 60 || qnext == 44) {
        if (qoff + 8 > qlen) return false;
        size_t ext_len = qnext == 44 ? 8 : ((size_t)quoted[qoff + 1] + 1) * 8;
        if (ext_len > qlen - qoff) return false;
        qnext = quoted[qoff]; qoff += ext_len;
    }
    if (qnext != IPPROTO_ICMPV6 || qoff + 8 > qlen || quoted[qoff] != 128 ||
        read_u16_be(quoted + qoff + 4) != id || read_u16_be(quoted + qoff + 6) != seq || advertised > UINT16_MAX)
        return false;
    *too_big = true; *mtu = (uint16_t)advertised; return true;
}

void pmtud_discover_ipv6(netdiag_pmtud_result_t *out)
{
    netdiag_pmtud_result_t result = { .ran = true };
    int sock = socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6);
    if (sock < 0) { result.error = errno; goto done6; }
    struct sockaddr_in6 target = { .sin6_family = AF_INET6 };
    if (inet_pton(AF_INET6, "2606:4700:4700::1111", &target.sin6_addr) != 1) {
        result.error = EINVAL; close(sock); goto done6;
    }
    /* CONFIG_LWIP_IP6_FRAG is disabled for this firmware, so lwIP cannot
     * turn an oversized probe into multiple fragments locally. */
    uint16_t low = 1280, high = 1500;
    uint16_t id = (uint16_t)esp_random(), seq = (uint16_t)esp_random();
    bool have_upper = false;
    for (unsigned probe = 0; probe < 12; ++probe) {
        uint16_t candidate;
        if (probe == 0) candidate = low;
        else if (probe == 1) candidate = high;
        else {
            if (!have_upper || high <= low + 1) { result.ok = have_upper; result.pmtu = low; break; }
            candidate = (uint16_t)(low + (high - low) / 2);
        }
        size_t payload = candidate - 48;
        uint8_t packet[1500 - 40] = {0};
        packet[0] = 128;
        packet[4] = (uint8_t)(id >> 8); packet[5] = (uint8_t)id;
        packet[6] = (uint8_t)(seq >> 8); packet[7] = (uint8_t)seq;
        uint32_t marker = htonl(UINT32_C(0x56364d54)); memcpy(packet + 8, &marker, sizeof(marker));
        if (sendto(sock, packet, payload + 8, 0, (struct sockaddr *)&target, sizeof(target)) != (ssize_t)(payload + 8)) {
            result.error = errno ? errno : EIO; break;
        }
        fd_set rfds; FD_ZERO(&rfds); FD_SET(sock, &rfds);
        struct timeval tv = { .tv_sec = 1 };
        bool matched = false, too_big = false; uint16_t advertised_mtu = 0;
        int64_t deadline = esp_timer_get_time() + 1000000;
        while (esp_timer_get_time() < deadline) {
            int64_t remaining = deadline - esp_timer_get_time();
            tv.tv_sec = (time_t)(remaining / 1000000); tv.tv_usec = (suseconds_t)(remaining % 1000000);
            FD_ZERO(&rfds); FD_SET(sock, &rfds);
            int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
            if (ready <= 0) break;
            uint8_t response[1600]; struct sockaddr_in6 from = {0}; socklen_t from_len = sizeof(from);
            ssize_t n = recvfrom(sock, response, sizeof(response), 0, (struct sockaddr *)&from, &from_len);
            if (n > 0 && from_len >= sizeof(from) &&
                icmp6_for_probe(response, (size_t)n, id, seq, &target.sin6_addr, &from, &too_big, &advertised_mtu)) {
                matched = true; break;
            }
        }
        if (!matched) { result.error = ETIMEDOUT; break; }
        if (!too_big) {
            low = candidate;
            if (probe == 1) { result.ok = true; result.pmtu = low; break; }
        } else {
            if (advertised_mtu < 1280 || advertised_mtu > candidate) { result.error = EPROTO; break; }
            uint16_t hinted_upper = advertised_mtu < candidate ? (uint16_t)(advertised_mtu + 1U) : candidate;
            high = hinted_upper < high ? hinted_upper : high;
            have_upper = true;
        }
        ++seq;
        if (have_upper && high <= low + 1) { result.ok = true; result.pmtu = low; break; }
        if (probe == 0 && too_big) { result.error = EHOSTUNREACH; break; }
    }
    if (!result.ok && result.error == 0) result.error = ETIMEDOUT;
    close(sock);
done6:
    if (out) *out = result;
}
