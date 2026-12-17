// Fixed report sources for the host encoder test.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "connect.h"
#include "netdiag.h"
#include "lldp.h"
#include "lldp_proto.h"
#include "lldp_tlv.h"
#include <arpa/inet.h>
#include "ptp_probe.h"
#include "route_probe.h"
#include "report.h"
#include "esp_mac.h"
#include <sys/socket.h>

static unsigned pass;
static int mac_error;

int esp_read_mac(uint8_t *mac, int type)
{
    assert(type == ESP_MAC_ETH);
    if (mac_error) return mac_error;
    memcpy(mac, (uint8_t[]){0x02, 0x00, 0x0a, 0xbc, 0xde, 0xff}, 6);
    return ESP_OK;
}
#define connected (pass != 0)

static uint32_t ptp_link;

connect_context_t connect_snapshot(connect_dhcp_detail_t *lease, connect_ipv6_detail_t *ipv6)
{
    if (lease) *lease = (connect_dhcp_detail_t){.valid = connected};
    if (lease && connected) {
        strcpy(lease->ip, "192.0.2.2");
        if (pass == 2) {
            lease->num_raw_options = 16;
            for (int i = 0; i < 16; ++i)
                lease->raw_options[i] =
                    (connect_dhcp_raw_option_t){.code = 224, .len = 36, .value = {1, 0, 255}};
        }
    }
    if (ipv6) {
        *ipv6 = (connect_ipv6_detail_t){0};
        if (pass == 2) {
            ipv6->global_valid = true;
            strcpy(ipv6->global_addr, "2001:db8::1");
        }
    }
    return (connect_context_t){.enabled = true,
                               .link_id = connected,
                               .last_link_id = 1,
                               .ipv4_id = connected && !ptp_link ? 11 : 0,
                               .ipv6_id = pass == 2 ? 12 : 0};
}

void netdiag_copy_targets(netdiag_targets_t *out)
{
    *out = (netdiag_targets_t){"192.0.2.1", "2001:db8::1", "new.example"};
    if (pass == 2) {
        memset(out->dns_tcp_host, 'a', 253);
        out->dns_tcp_host[63] = out->dns_tcp_host[127] = out->dns_tcp_host[191] = '.';
    }
}

void netdiag_copy_family(bool ipv6, netdiag_family_t *out)
{
    *out = (netdiag_family_t){.state = NETDIAG_FAMILY_NOT_APPLICABLE};
    if (pass == 2) {
        *out = (netdiag_family_t){
            .address_id = ipv6 ? 12 : 11,
            .run_id = 3,
            .targets = {"192.0.2.1", "2001:db8::1", "new.example"},
            .started_ms = ipv6 ? 0 : 2600,
            .state = NETDIAG_FAMILY_COMPLETE,
            .ping = {{.status = TEST_NO_GATEWAY},
                     {.status = ipv6 ? TEST_SETUP : TEST_CAPTIVE},
                     {.status = ipv6 ? TEST_TIMEOUT : TEST_CAPTIVE}},
            .portal_status = TEST_DONE,
            .captive_portal = NETDIAG_CAPTIVE_DETECTED,
            .tcp = {.status = ipv6 ? TEST_DONE : TEST_CAPTIVE, .port = 80},
            .stun = {.status = TEST_CAPTIVE},
            .external = {.status = ipv6 ? TEST_DONE : TEST_CAPTIVE, .ipv6 = "2001:db8::2"},
            .pmtud = {.status = ipv6 ? TEST_IO : TEST_CAPTIVE, .ran = ipv6, .error = ipv6 ? -9 : 0},
        };
        return;
    }
    if (!connected || ipv6) return;
    *out = (netdiag_family_t){
        .address_id = 11,
        .started_ms = 970,
        .run_id = 2,
        .targets = {"192.0.2.2", "2001:db8::2", "old.example"},
        .state = NETDIAG_FAMILY_PENDING,
        .portal_status = TEST_DONE,
        .captive_portal = NETDIAG_CAPTIVE_NOT_DETECTED,
        .ping =
            {
                {.status = TEST_DONE, .sent = 3, .loss_pct = 100},
                {.status = TEST_RUNNING},
                {.status = TEST_DNS},
            },
    };
}

static lldp_neighbor_t neighbor;
static void lldp_publish_neighbor(const lldp_neighbor_t *value) { neighbor = *value; }
static void lldp_clear_neighbor(void) { neighbor = (lldp_neighbor_t){0}; }
#define ESP_LOGI(...)
#include "lldp_checks.h"

void lldp_copy_neighbor(lldp_neighbor_t *out) { *out = neighbor; }

static void prepare_neighbor(void)
{
    if (!connected) return;
    uint8_t frame[128];
    size_t off = 0;
    lldp_append(frame, &off, LLDP_TLV_CHASSIS_ID, (uint8_t[]){7, 'a'}, 2);
    lldp_append(frame, &off, LLDP_TLV_PORT_ID, (uint8_t[]){7, 'b'}, 2);
    lldp_append(frame, &off, LLDP_TLV_TTL, (uint8_t[]){0, 120}, 2);
    lldp_append(frame, &off, LLDP_TLV_SYSTEM_NAME, (uint8_t *)"lab\xff", 4);
    size_t mandatory = off;
    uint8_t name[40] = {0, 0x80, 0xc2, 3, 0, 1, 32, 'A', 0, 0xff};
    if (pass == 1) {
        lldp_append(frame, &off, 127, name, 39);
        process_lldpdu(frame, off);
        assert(!neighbor.pvid_present && neighbor.vlan_name_len == 32);
        assert(!memcmp(neighbor.vlan_name, name + 7, 32));
        lldp_append(frame, &off, 127, (uint8_t[]){0, 0x80, 0xc2, 3, 0, 2, 3, 'L', 'a', 'b'}, 10);
    } else {
        lldp_append(frame, &off, 127, name, 38); // shorter than declared
        name[6] = 33;
        lldp_append(frame, &off, 127, name, 40);
        process_lldpdu(frame, off);
        assert(neighbor.valid && !neighbor.vlan_name_len);
        off = mandatory;
    }
    lldp_append(frame, &off, 127, (uint8_t[]){0, 0x80, 0xc2, 1, 0, 2}, 6);
    lldp_append(frame, &off, LLDP_TLV_END, NULL, 0);
    process_lldpdu(frame, off);
}
esp_err_t ptp_probe_get_report(ptp_probe_report_t *out)
{
    *out = (ptp_probe_report_t){.address_id = ptp_link ? 0 : 11,
                                .link_id = ptp_link,
                                .state = PTP_PROBE_ESTIMATING,
                                .ptp_detected = true,
                                .timestamp_mode = "software/receive-task",
                                .offset_valid = true,
                                .ptp_time_valid = true,
                                .local_ptp_time_ns = 9007199254740993LL};
    return ESP_OK;
}
// Use the production origin and cancellation checks with a simulated queue owner.
static bool s_started = true, s_stop_requested, s_busy;
static route_probe_report_cb_t s_report_cb;
static void *s_report_cb_ctx;
static route_probe_report_t s_report;
#define xSemaphoreTake(m, t) ((void)0)
#define xSemaphoreGive(m) ((void)0)
#include "route_checks.h"

static void prepare_route(void)
{
    s_report = (route_probe_report_t){.link_id = 1,
                                      .run_id = pass == 2 ? 4 : 3,
                                      .hop_count = pass == 2 ? 64 : 1,
                                      .target = "example.org",
                                      .family = AF_INET,
                                      .mode = ROUTE_PROBE_MODE_TRACEROUTE};
    for (int i = 0; i < s_report.hop_count; i++) {
        s_report.hops[i] = (route_probe_hop_t){.ttl = i + 1, .status = ROUTE_PROBE_TIMEOUT};
    }
    s_report.valid = true;
    s_origin_last_link_id = 1;
}

int main(void)
{
    for (unsigned round = 0; round < 2; ++round) {
        s_busy = s_stop_requested = true;
        s_report = (route_probe_report_t){.mode = ROUTE_PROBE_MODE_MTR,
                                          .active = true,
                                          .round = round,
                                          .hop_count = round,
                                          .hops = {{.ttl = 1}}};
        route_probe_report_t interrupted = {.mode = ROUTE_PROBE_MODE_MTR,
                                            .family = AF_INET6,
                                            .round = round + 1,
                                            .hop_count = 30,
                                            .error_code = -9};
        complete_report(&interrupted);
        assert(!s_busy && !s_stop_requested && !s_report.active);
        assert(s_report.round == round && s_report.hop_count == round && s_report.hops[0].ttl == 1);
        assert(s_report.family == AF_INET6 && s_report.error_code == -9);
    }
    const uint8_t *bytes;
    assert(!report_encode(REPORT_ALL, "", &bytes));
    assert(!report_encode(REPORT_IDENTITY, "12345678901234567890123456789012", &bytes));
    mac_error = -1;
    assert(!report_encode(REPORT_IDENTITY, "Lab", &bytes));
    mac_error = 0;
    s_report = (route_probe_report_t){.valid = true, .run_id = 1, .error_code = -1};
    s_origin_last_link_id = 1;
    assert(!request_stop_requested());
    size_t n = report_encode(REPORT_ROUTE, "", &bytes);
    assert(n > 2 && bytes[0] == 0x3a);
    s_origin_last_link_id = 0;
    assert(request_stop_requested());
    assert(report_encode(REPORT_ROUTE, "", &bytes) == 2 && bytes[0] == 0x48);
    for (pass = 0; pass <= 2; pass++) {
        prepare_neighbor();
        prepare_route();
        for (int section = REPORT_CONNECTION; section < REPORT_COUNT; section++) {
            size_t n = report_encode(section, "Lab 🔌", &bytes);
            assert(n);
            for (size_t i = 0; i < n; i++)
                printf("%02x", bytes[i]);
            putchar(10);
        }
    }
    ptp_link = 2;
    assert(report_encode(REPORT_PTP, "", &bytes) == 2 && bytes[0] == 0x48);
    ptp_link = 1;
    n = report_encode(REPORT_PTP, "", &bytes);
    assert(n > 2);
    for (size_t i = 0; i < n; i++)
        printf("%02x", bytes[i]);
    putchar(10);
}
