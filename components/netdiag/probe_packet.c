#include "probe_packet.h"
#include <arpa/inet.h>

#define ICMP_HEADER_SIZE 8
#define IPV4_MIN_HEADER_SIZE 20
#define ICMP_ECHO_REQUEST 8
#define ICMP_ECHO_REPLY 0
#define ICMP_DEST_UNREACHABLE 3
#define ICMP_TIME_EXCEEDED 11
#define ICMP6_ECHO_REQUEST 128
#define ICMP6_ECHO_REPLY 129
#define ICMP6_DEST_UNREACHABLE 1
#define ICMP6_TIME_EXCEEDED 3

// Require a complete ICMP header beyond the supported IPv6 extension chain.
bool icmp6_offset(const uint8_t *packet, size_t length, size_t *offset)
{
    if (length < 40 || (packet[0] >> 4) != 6) return false;
    size_t off = 40;
    uint8_t next = packet[6];
    while (next == 0 || next == 43 || next == 60 || next == 44) {
        if (length - off < 8) return false;
        size_t size = next == 44 ? 8 : ((size_t)packet[off + 1] + 1) * 8;
        if (size > length - off) return false;
        next = packet[off];
        off += size;
    }
    if (next != IPPROTO_ICMPV6 || length - off < ICMP_HEADER_SIZE) return false;
    *offset = off;
    return true;
}

bool decode_response(const uint8_t *packet, size_t packet_len, const struct sockaddr_storage *from,
                     int family, received_probe_t *response)
{
    if (family == AF_INET6) {
        const uint8_t *icmp = packet;
        size_t icmp_len = packet_len;
        /* Some lwIP configurations include the outer IPv6 header, others expose ICMPv6 only. */
        if (packet_len >= 40 && (packet[0] >> 4) == 6) {
            size_t off;
            if (!icmp6_offset(packet, packet_len, &off)) return false;
            icmp = packet + off;
            icmp_len = packet_len - off;
        }
        if (icmp_len < ICMP_HEADER_SIZE) return false;
        uint8_t type = icmp[0];
        if (type == ICMP6_ECHO_REPLY) {
            response->id = read_u16_be(icmp + 4);
            response->sequence = read_u16_be(icmp + 6);
            response->status = ROUTE_PROBE_ECHO_REPLY;
        } else if (type == ICMP6_TIME_EXCEEDED || type == ICMP6_DEST_UNREACHABLE) {
            const uint8_t *quoted = icmp + ICMP_HEADER_SIZE;
            size_t quoted_len = icmp_len - ICMP_HEADER_SIZE;
            if (quoted_len < 40 || (quoted[0] >> 4) != 6) return false;
            size_t off;
            if (!icmp6_offset(quoted, quoted_len, &off) || quoted[off] != ICMP6_ECHO_REQUEST) return false;
            response->id = read_u16_be(quoted + off + 4);
            response->sequence = read_u16_be(quoted + off + 6);
            response->status = type == ICMP6_TIME_EXCEEDED && icmp[1] == 0 ? ROUTE_PROBE_TTL_EXCEEDED
                               : type == ICMP6_DEST_UNREACHABLE            ? ROUTE_PROBE_DEST_UNREACHABLE
                                                                           : ROUTE_PROBE_ICMP_ERROR;
        } else
            return false;
        if (!inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)from)->sin6_addr, response->responder,
                       sizeof(response->responder)))
            response->responder[0] = '\0';
        return true;
    }
    if (packet_len < IPV4_MIN_HEADER_SIZE + ICMP_HEADER_SIZE) return false;
    if ((packet[0] >> 4) != 4 || packet[9] != IPPROTO_ICMP) return false;

    size_t outer_header_len = (packet[0] & 0x0f) * 4;
    if (outer_header_len < IPV4_MIN_HEADER_SIZE || packet_len < outer_header_len + ICMP_HEADER_SIZE)
        return false;

    const uint8_t *icmp = packet + outer_header_len;
    uint8_t type = icmp[0];
    if (type == ICMP_ECHO_REPLY) {
        response->id = read_u16_be(icmp + 4);
        response->sequence = read_u16_be(icmp + 6);
        response->status = ROUTE_PROBE_ECHO_REPLY;
    } else if (type == ICMP_TIME_EXCEEDED || type == ICMP_DEST_UNREACHABLE) {
        const uint8_t *quoted_ip = icmp + ICMP_HEADER_SIZE;
        size_t quoted_len = packet_len - outer_header_len - ICMP_HEADER_SIZE;
        if (quoted_len < IPV4_MIN_HEADER_SIZE || (quoted_ip[0] >> 4) != 4 || quoted_ip[9] != IPPROTO_ICMP)
            return false;
        size_t quoted_header_len = (quoted_ip[0] & 0x0f) * 4;
        if (quoted_header_len < IPV4_MIN_HEADER_SIZE || quoted_len < quoted_header_len + ICMP_HEADER_SIZE)
            return false;
        const uint8_t *quoted_icmp = quoted_ip + quoted_header_len;
        if (quoted_icmp[0] != ICMP_ECHO_REQUEST) return false;
        response->id = read_u16_be(quoted_icmp + 4);
        response->sequence = read_u16_be(quoted_icmp + 6);
        response->status = type == ICMP_TIME_EXCEEDED && icmp[1] == 0 ? ROUTE_PROBE_TTL_EXCEEDED
                           : type == ICMP_DEST_UNREACHABLE            ? ROUTE_PROBE_DEST_UNREACHABLE
                                                                      : ROUTE_PROBE_ICMP_ERROR;
    } else {
        return false;
    }

    if (!inet_ntop(AF_INET, &((const struct sockaddr_in *)from)->sin_addr, response->responder,
                   sizeof(response->responder))) {
        response->responder[0] = '\0';
    }
    return true;
}
