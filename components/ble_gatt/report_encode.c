#include "report.h"
#include <string.h>
#include "lwip/sockets.h"
#include "board_profile.h"
#include "ethergallop_version.h"
#include "esp_mac.h"
#include "connect.h"
#include "lldp.h"
#include "netdiag.h"
#include "route_probe.h"
#include "ptp_probe.h"
#include "report.pb.h"
#include "pb_encode.h"

_Static_assert(eg_Section_size <= REPORT_MAX, "Section exceeds BLE limit");
_Static_assert(REPORT_CONNECTION == eg_Section_connection_tag && REPORT_IDENTITY == eg_Section_identity_tag &&
                   REPORT_IPV4 == eg_Section_ipv4_tag && REPORT_IPV6 == eg_Section_ipv6_tag &&
                   REPORT_OPTIONS == eg_Section_options_tag && REPORT_LLDP == eg_Section_lldp_tag &&
                   REPORT_ROUTE == eg_Section_route_tag && REPORT_PTP == eg_Section_ptp_tag,
               "Section ID mismatch");

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

// Only fixed arrays from the local snapshots. Reject mismatched nanopb storage at build time.
#define COPY_ARRAY(dst, src)                                                                                 \
    do {                                                                                                     \
        _Static_assert(sizeof(dst) == sizeof(src), "Check report.options");                                  \
        memcpy(dst, src, sizeof(dst));                                                                       \
    } while (0)

static bool copy_bytes(pb_byte_t *dst, pb_size_t *size, size_t capacity, const char *src, size_t bound)
{
    const char *end = memchr(src, 0, bound);
    if (!end || (size_t)(end - src) > capacity) return false;
    *size = end - src;
    memcpy(dst, src, *size);
    return true;
}
#define TEXT_BYTES(dst, src) copy_bytes((dst).bytes, &(dst).size, sizeof((dst).bytes), src, sizeof(src))

static void connection(eg_Connection *out, connect_context_t ctx, const connect_dhcp_detail_t *lease,
                       const connect_ipv6_detail_t *detail)
{
    out->enabled = ctx.enabled;
    out->link_id = ctx.link_id;
    out->link_up = ctx.link_id != 0;
    out->has_ipv4 = out->has_ipv6 = true;
    out->ipv4.address_id = ctx.ipv4_id;
    out->ipv4.has_dhcp = ctx.ipv4_id && lease->valid;
    if (out->ipv4.has_dhcp) {
        eg_Lease *v4 = &out->ipv4.dhcp;
        COPY_ARRAY(v4->ip, lease->ip);
        COPY_ARRAY(v4->gateway, lease->gateway);
        COPY_ARRAY(v4->netmask, lease->netmask);
        COPY_ARRAY(v4->dns_main, lease->dns_main);
        COPY_ARRAY(v4->dns_backup, lease->dns_backup);
        v4->lease_time_s = lease->lease_time_s;
        v4->renew_time_s = lease->renew_time_s;
        v4->rebind_time_s = lease->rebind_time_s;
        v4->capport_option_present = lease->capport_option_present;
        v4->capport_option_captive = lease->capport_option_captive;
    }
    eg_Ipv6 *v6 = &out->ipv6;
    v6->address_id = ctx.ipv6_id;
    COPY_ARRAY(v6->address, detail->global_addr);
    COPY_ARRAY(v6->link_local_address, detail->link_local_addr);
    v6->has_prefix_length = ctx.ipv6_id != 0;
    v6->has_link_local_prefix_length = out->link_up && detail->link_local_valid;
    v6->prefix_length = v6->link_local_prefix_length = 64;
    v6->ra_seen = detail->ra_seen;
    COPY_ARRAY(v6->router, detail->ra_router);
    v6->router_lifetime_s = detail->ra_router_lifetime_s;
    v6->ra_managed = detail->ra_managed;
    v6->ra_other = detail->ra_other;
    v6->dhcp6_enabled = detail->dhcp6_enabled;
    COPY_ARRAY(v6->dns_main, detail->dns_main);
    COPY_ARRAY(v6->dns_backup, detail->dns_backup);
}

static bool options(eg_Options *out, uint32_t id, const connect_dhcp_detail_t *lease)
{
    _Static_assert(COUNT(out->raw_options) == CONNECT_DHCP_MAX_OPTIONS, "Check option count");
    if (lease->num_raw_options > COUNT(out->raw_options)) return false;
    out->address_id = id;
    out->raw_options_count = lease->num_raw_options;
    for (unsigned i = 0; i < out->raw_options_count; ++i) {
        eg_DhcpOption *opt = &out->raw_options[i];
        const connect_dhcp_raw_option_t *raw = &lease->raw_options[i];
        opt->code = raw->code;
        opt->original_length = raw->len;
        opt->value.size = raw->len < sizeof(raw->value) ? raw->len : sizeof(raw->value);
        COPY_ARRAY(opt->value.bytes, raw->value);
    }
    return true;
}

static bool status(netdiag_status_t value, eg_TestState *state, eg_Reason *reason)
{
    static const struct {
        eg_TestState state;
        eg_Reason reason;
    } map[] = {
        [TEST_WAITING] = {eg_TestState_WAITING, eg_Reason_REASON_UNSPECIFIED},
        [TEST_RUNNING] = {eg_TestState_RUNNING, eg_Reason_REASON_UNSPECIFIED},
        [TEST_DONE] = {eg_TestState_DONE, eg_Reason_REASON_UNSPECIFIED},
        [TEST_DNS] = {eg_TestState_FAILED, eg_Reason_DNS},
        [TEST_SETUP] = {eg_TestState_FAILED, eg_Reason_SETUP},
        [TEST_TIMEOUT] = {eg_TestState_FAILED, eg_Reason_TIMEOUT},
        [TEST_IO] = {eg_TestState_FAILED, eg_Reason_IO},
        [TEST_NO_GATEWAY] = {eg_TestState_SKIPPED, eg_Reason_NO_GATEWAY},
        [TEST_CAPTIVE] = {eg_TestState_SKIPPED, eg_Reason_CAPTIVE_PORTAL},
    };
    if ((unsigned)value >= COUNT(map) || !map[value].state) return false;
    *state = map[value].state;
    *reason = map[value].reason;
    return true;
}

static bool family(eg_Family *out, bool ipv6)
{
    netdiag_family_t src;
    netdiag_copy_family(ipv6, &src);
    switch (src.state) {
    case NETDIAG_FAMILY_NOT_APPLICABLE:
        out->state = eg_Family_State_NOT_APPLICABLE;
        return true;
    case NETDIAG_FAMILY_PENDING:
        out->state = eg_Family_State_PENDING;
        break;
    case NETDIAG_FAMILY_COMPLETE:
        out->state = eg_Family_State_COMPLETE;
        break;
    default:
        return false;
    }
    out->address_id = src.address_id;
    out->run_id = src.run_id;
    out->has_started_ms = src.run_id != 0;
    out->started_ms = src.started_ms;
    if (src.run_id) {
        if (ipv6) {
            COPY_ARRAY(out->ping_target, src.targets.ping_ipv6);
        } else {
            strcpy(out->ping_target, src.targets.ping_ipv4);
        }
        COPY_ARRAY(out->dns_tcp_host, src.targets.dns_tcp_host);
    }
    out->has_ping_gateway = out->has_ping1111 = out->has_ping_google = true;
    eg_Probes *pings[] = {[PING_GATEWAY] = &out->ping_gateway,
                          [PING_DIRECT] = &out->ping1111,
                          [PING_HOST] = &out->ping_google};
    _Static_assert(COUNT(pings) == PING_COUNT, "Check ping slots");
    for (unsigned i = 0; i < PING_COUNT; ++i) {
        const netdiag_ping_result_t *p = &src.ping[i];
        eg_Probes *ping = pings[i];
        if (!status(p->status, &ping->state, &ping->reason)) return false;
        if (p->status != TEST_DONE) continue;
        ping->sent = p->sent;
        ping->received = p->received;
        ping->loss_pct = p->loss_pct;
        ping->rtt_min_ms = p->rtt_min_ms;
        ping->rtt_avg_ms = p->rtt_avg_ms;
        ping->rtt_max_ms = p->rtt_max_ms;
        ping->jitter_ms = p->jitter_ms;
    }
    out->has_tcp_google80 = out->has_external_ip = out->has_pmtud = true;
    eg_Tcp *tcp = &out->tcp_google80;
    eg_ExternalIp *ext = &out->external_ip;
    eg_PathMtu *mtu = &out->pmtud;
    if (!status(src.tcp.status, &tcp->state, &tcp->reason) ||
        !status(src.external.status, &ext->state, &ext->reason) ||
        !status(src.pmtud.status, &mtu->state, &mtu->reason))
        return false;
    if (src.tcp.status == TEST_DONE) {
        tcp->ok = src.tcp.ok;
        tcp->port = src.tcp.port;
        tcp->connect_ms = src.tcp.connect_ms;
    }
    if (src.external.status == TEST_DONE &&
        !(ipv6 ? TEXT_BYTES(ext->address, src.external.ipv6) : TEXT_BYTES(ext->address, src.external.ipv4)))
        return false;
    if (src.pmtud.status == TEST_DONE) mtu->pmtu = src.pmtud.pmtu;
    if (src.pmtud.ran) mtu->error = src.pmtud.error;
    if (ipv6) return true;

    out->has_captive_portal = out->has_stun = true;
    eg_Portal *portal = &out->captive_portal;
    eg_Probes *stun = &out->stun;
    if (!status(src.portal_status, &portal->state, &portal->reason) ||
        !status(src.stun.status, &stun->state, &stun->reason))
        return false;
    portal->has_verdict = src.portal_status == TEST_DONE;
    if (portal->has_verdict) {
        switch (src.captive_portal) {
        case NETDIAG_CAPTIVE_UNKNOWN:
            portal->verdict = eg_Portal_Verdict_UNKNOWN;
            break;
        case NETDIAG_CAPTIVE_DETECTED:
            portal->verdict = eg_Portal_Verdict_DETECTED;
            break;
        case NETDIAG_CAPTIVE_NOT_DETECTED:
            portal->verdict = eg_Portal_Verdict_NOT_DETECTED;
            break;
        default:
            return false;
        }
    }
    if (src.stun.status == TEST_DONE) {
        stun->sent = src.stun.sent;
        stun->received = src.stun.received;
        stun->out_of_order = src.stun.out_of_order;
        stun->out_of_order_pct = src.stun.ooo_pct;
        stun->loss_pct = src.stun.loss_pct;
        stun->rtt_min_ms = src.stun.rtt_min_ms;
        stun->rtt_avg_ms = src.stun.rtt_avg_ms;
        stun->rtt_max_ms = src.stun.rtt_max_ms;
        stun->jitter_ms = src.stun.jitter_ms;
    }
    return true;
}

static bool route(eg_Route *out, const route_probe_report_t *src)
{
    static const eg_Route_Mode modes[] = {
        [ROUTE_PROBE_MODE_PING] = eg_Route_Mode_PING,
        [ROUTE_PROBE_MODE_TRACEROUTE] = eg_Route_Mode_TRACEROUTE,
        [ROUTE_PROBE_MODE_MTR] = eg_Route_Mode_MTR,
    };
    static const eg_Hop_Status statuses[] = {
        [ROUTE_PROBE_ECHO_REPLY] = eg_Hop_Status_ECHO_REPLY,
        [ROUTE_PROBE_TTL_EXCEEDED] = eg_Hop_Status_TTL_EXCEEDED,
        [ROUTE_PROBE_DEST_UNREACHABLE] = eg_Hop_Status_DESTINATION_UNREACHABLE,
        [ROUTE_PROBE_ICMP_ERROR] = eg_Hop_Status_ICMP_ERROR,
        [ROUTE_PROBE_TIMEOUT] = eg_Hop_Status_TIMEOUT,
        [ROUTE_PROBE_SEND_ERROR] = eg_Hop_Status_SEND_ERROR,
        [ROUTE_PROBE_RESOLVE_ERROR] = eg_Hop_Status_RESOLVE_ERROR,
    };
    _Static_assert(COUNT(out->hops) == ROUTE_PROBE_MAX_HOPS, "Check hop count");
    if (src->hop_count > COUNT(out->hops) || (unsigned)src->mode >= COUNT(modes) ||
        !TEXT_BYTES(out->target, src->target))
        return false;
    out->link_id = src->link_id;
    out->run_id = src->run_id;
    out->mode = modes[src->mode];
    out->family = src->family == AF_INET6  ? eg_Route_AddressFamily_IPV6
                  : src->family == AF_INET ? eg_Route_AddressFamily_IPV4
                                           : eg_Route_AddressFamily_UNKNOWN;
    out->active = src->active;
    out->round = src->round;
    out->error_code = src->error_code;
    out->hops_count = src->hop_count;
    for (unsigned i = 0; i < src->hop_count; ++i) {
        const route_probe_hop_t *hop = &src->hops[i];
        if ((unsigned)hop->status >= COUNT(statuses)) return false;
        out->hops[i].ttl = hop->ttl;
        out->hops[i].status = statuses[hop->status];
        COPY_ARRAY(out->hops[i].responder, hop->responder);
        out->hops[i].rtt_ms = hop->rtt_ms;
        out->hops[i].error_code = hop->error_code;
    }
    return true;
}

static bool ptp(eg_Ptp *out, const ptp_probe_report_t *src)
{
    static const eg_Ptp_State states[] = {
        [PTP_PROBE_LISTENING] = eg_Ptp_State_LISTENING,
        [PTP_PROBE_MASTER_OBSERVED] = eg_Ptp_State_MASTER_OBSERVED,
        [PTP_PROBE_SYNC_SEEN] = eg_Ptp_State_SYNC_SEEN,
        [PTP_PROBE_ESTIMATING] = eg_Ptp_State_ESTIMATING,
        [PTP_PROBE_STALE] = eg_Ptp_State_STALE,
        [PTP_PROBE_ERROR] = eg_Ptp_State_ERROR,
    };
    if ((unsigned)src->state >= COUNT(states)) return false;
    out->address_id = src->address_id;
    out->link_id = src->link_id;
    out->state = states[src->state];
    out->status_code = src->status_code;
    out->detected = src->ptp_detected;
    out->sample_valid = src->sample_valid;
    out->local_id.size = out->master_id.size = out->gm_id.size = 8;
    COPY_ARRAY(out->local_id.bytes, src->local_id);
    out->has_master_id = src->master_valid;
    COPY_ARRAY(out->master_id.bytes, src->master_id);
    out->has_gm_id = src->gm_valid;
    COPY_ARRAY(out->gm_id.bytes, src->gm_id);
    out->observed_best = src->observed_best;
    out->master_port_number = src->master_port_number;
    out->domain = src->domain;
    out->transport_specific = src->transport_specific;
    out->last_rx_age_ms = src->last_rx_age_ms;
    out->has_offset_ns = src->offset_valid;
    out->offset_ns = src->offset_ns;
    out->has_path_delay_ns = src->delay_valid;
    out->path_delay_ns = src->path_delay_ns;
    out->has_rate_ppb = src->rate_valid;
    out->rate_ppb = src->rate_ppb;
    out->has_local_ptp_time_ns = src->ptp_time_valid;
    out->local_ptp_time_ns = src->local_ptp_time_ns;
    out->sync_count = src->sync_count;
    out->follow_up_count = src->follow_up_count;
    out->delay_req_count = src->delay_req_count;
    out->delay_resp_count = src->delay_resp_count;
    out->announce_count = src->announce_count;
    COPY_ARRAY(out->timestamp_mode, src->timestamp_mode);
    out->has_announce = src->announce_valid;
    out->announce = (eg_Announce){
        .priority1 = src->priority1,
        .priority2 = src->priority2,
        .clock_class = src->clock_class,
        .clock_accuracy = src->clock_accuracy,
        .offset_scaled_log_variance = src->offset_scaled_log_variance,
        .steps_removed = src->steps_removed,
        .utc_offset = src->utc_offset,
        .time_traceable = src->time_traceable,
        .frequency_traceable = src->frequency_traceable,
        .ptp_timescale = src->ptp_timescale,
    };
    return true;
}

static bool populate(eg_Section *msg, report_section_t id, const char *name)
{
    static route_probe_report_t path;
    connect_dhcp_detail_t lease;
    connect_ipv6_detail_t detail;
    connect_context_t ctx = connect_snapshot(id == REPORT_CONNECTION || id == REPORT_OPTIONS ? &lease : NULL,
                                             id == REPORT_CONNECTION ? &detail : NULL);
    msg->which_payload = id;
    switch (id) {
    case REPORT_CONNECTION:
        connection(&msg->payload.connection, ctx, &lease, &detail);
        return true;
    case REPORT_IDENTITY: {
        eg_Identity *out = &msg->payload.identity;
        _Static_assert(sizeof(ETHERGALLOP_BOARD_VERSION) <= sizeof(out->board_version),
                       "Board name too long");
        _Static_assert(sizeof(ETHERGALLOP_FIRMWARE_VERSION) <= sizeof(out->firmware_version),
                       "Version too long");
        if (strlen(name) >= sizeof(out->device_name)) return false;
        strcpy(out->device_name, name);
        strcpy(out->board_version, ETHERGALLOP_BOARD_VERSION);
        strcpy(out->firmware_version, ETHERGALLOP_FIRMWARE_VERSION);
        _Static_assert(sizeof(out->ethernet_mac) == 6, "Ethernet MAC must be six bytes");
        if (esp_read_mac(out->ethernet_mac, ESP_MAC_ETH) != ESP_OK) return false;
        netdiag_targets_t targets;
        netdiag_copy_targets(&targets);
        COPY_ARRAY(out->ping_ipv4, targets.ping_ipv4);
        COPY_ARRAY(out->ping_ipv6, targets.ping_ipv6);
        COPY_ARRAY(out->dns_tcp_host, targets.dns_tcp_host);
        return true;
    }
    case REPORT_IPV4:
        return family(&msg->payload.ipv4, false);
    case REPORT_IPV6:
        return family(&msg->payload.ipv6, true);
    case REPORT_OPTIONS:
        if (!ctx.ipv4_id || !lease.valid) break;
        return options(&msg->payload.options, ctx.ipv4_id, &lease);
    case REPORT_LLDP: {
        lldp_neighbor_t neighbor;
        lldp_copy_neighbor(&neighbor);
        if (!ctx.link_id || !neighbor.valid || neighbor.link_id != ctx.link_id) break;
        eg_Neighbor *out = &msg->payload.lldp;
        out->link_id = ctx.link_id;
        out->ttl_s = neighbor.ttl_s;
        out->has_pvid = neighbor.pvid_present;
        out->pvid = neighbor.pvid;
        if (neighbor.vlan_name_len > sizeof(out->vlan_name.bytes)) return false;
        out->vlan_name.size = neighbor.vlan_name_len;
        COPY_ARRAY(out->vlan_name.bytes, neighbor.vlan_name);
        return TEXT_BYTES(out->system_name, neighbor.system_name) &&
               TEXT_BYTES(out->system_description, neighbor.system_description) &&
               TEXT_BYTES(out->port_description, neighbor.port_description);
    }
    case REPORT_ROUTE:
        if (!route_probe_copy_report(&path) || path.link_id != ctx.link_id) break;
        return route(&msg->payload.route, &path);
    case REPORT_PTP: {
        ptp_probe_report_t clock;
        if (ptp_probe_get_report(&clock) != ESP_OK) break;
        if (clock.link_id) {
            if (clock.link_id != ctx.link_id) break;
        } else if (!ctx.ipv4_id || clock.address_id != ctx.ipv4_id) {
            break;
        }
        return ptp(&msg->payload.ptp, &clock);
    }
    default:
        return false;
    }
    msg->which_payload = eg_Section_clear_tag;
    msg->payload.clear = true;
    return true;
}

size_t report_encode(report_section_t id, const char *name, const uint8_t **bytes)
{
    // One report worker owns both buffers. Keep maximum routes off its stack.
    static eg_Section msg;
    static uint8_t buffer[eg_Section_size];
    memset(&msg, 0, sizeof(msg));
    if (!populate(&msg, id, name)) return 0;
    pb_ostream_t stream = pb_ostream_from_buffer(buffer, sizeof(buffer));
    if (!pb_encode(&stream, eg_Section_fields, &msg)) return 0;
    *bytes = buffer;
    return stream.bytes_written;
}
