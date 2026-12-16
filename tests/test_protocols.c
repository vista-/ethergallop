#include <assert.h>
#include <string.h>
#include "lldp_tlv.h"
#include "announce.h"
#include "rtt.h"
#include "mtu_search.h"
#include "probe_packet.h"

static probe_result_t path(void *ctx, uint16_t size, uint16_t *hint)
{
    uint16_t limit = *(uint16_t *)ctx;
    if (limit == 0 && size != PMTUD_MIN_MTU) return PROBE_TIMEOUT;
    *hint = 0;
    return !limit || size <= limit ? PROBE_OK : PROBE_TOO_BIG;
}

int main(void)
{
    rtt_stats_t rtt = rtt_stats((double[]){4,2}, 2);
    assert(rtt.min == 2 && rtt.max == 4 && rtt.avg == 3 && rtt.jitter == 1);
    assert(!rtt_stats(NULL, 0).jitter);

    uint8_t bytes[520] = {0}, payload[511] = {1};
    size_t off = 1;
    lldp_append(bytes, &off, 127, payload, 511);
    lldp_append(bytes, &off, 0, NULL, 0);
    assert(bytes[1] == 255 && bytes[2] == 255 && off == 516);
    lldp_reader_t reader = {bytes+1, off-1};
    lldp_tlv_t tlv;
    assert(lldp_next(&reader, &tlv) && tlv.type == 127 && tlv.length == 511);
    assert(!memcmp(tlv.value, payload, sizeof(payload)));
    assert(lldp_next(&reader, &tlv) && !tlv.type && !tlv.length);
    assert(!lldp_next(&reader, &tlv));
    reader = (lldp_reader_t){bytes+1, 512};
    assert(!lldp_next(&reader, &tlv));

    announce_candidate_t candidates[ANNOUNCE_CAPACITY] = {0};
    announce_candidate_t a = {.used = true, .p1 = 2, .source = {1}};
    assert(select_announce(candidates, a).p1 == 2);
    a.source[0] = 2;
    a.p1 = 3;
    a.seen_us = 5000000;
    assert(select_announce(candidates, a).p1 == 2);
    ++a.seen_us;
    assert(select_announce(candidates, a).p1 == 3);
    a.domain = 1;
    a.p1 = 9;
    assert(select_announce(candidates, a).domain == 1);

    uint16_t found = 0;
    for (uint16_t limit = 68; limit <= 1500; ++limit)
        assert(discover_with_probe(path, &limit, 1500, &found) && found == limit);
    uint16_t silent = 0;
    assert(!discover_with_probe(path, &silent, 1500, &found));

    struct sockaddr_storage from = {0};
    received_probe_t response;
    uint8_t packet[56] = {0x60, [6] = 60, [40] = 58, [48] = 129, [52] = 1, [55] = 7};
    for (size_t n = 0; n < sizeof(packet); ++n)
        assert(!decode_response(packet, n, &from, AF_INET6, &response));
    assert(decode_response(packet, sizeof(packet), &from, AF_INET6, &response));
    assert(response.id == 256 && response.sequence == 7 && response.status == ROUTE_PROBE_ECHO_REPLY);
    packet[41] = 255;
    assert(!decode_response(packet, sizeof(packet), &from, AF_INET6, &response));
    uint8_t v4[28] = {0x45, [9] = 1, [25] = 42};
    assert(decode_response(v4, sizeof(v4), &from, AF_INET, &response) && response.id == 42);
    v4[0] = 0x4f;
    assert(!decode_response(v4, sizeof(v4), &from, AF_INET, &response));
}
