"""Run the production lwIP hook and portal policy against a two-part packet."""
from pathlib import Path
import subprocess
import tempfile


def function(file, signature):
    source = Path(file).read_text()
    start = source.index(signature)
    return source[start:source.index('\n}', start)+2]


header = Path('components/connect/include/connect.h').read_text()
source = """
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <string.h>
#define portENTER_CRITICAL(x)
#define portEXIT_CRITICAL(x)
struct dhcp;
struct pbuf { const char *a, *b; int split, size; };
static int pbuf_copy_partial(struct pbuf *p, void *v, int n, int off) {
    int i = 0;
    for (; i < n && off < p->size; ++i, ++off)
        ((char *)v)[i] = off < p->split ? p->a[off] : p->b[off-p->split];
    return i;
}
static int pbuf_memcmp(struct pbuf *p, int off, const void *v, int n) {
    char copy[256];
    return pbuf_copy_partial(p, copy, n, off) != n || memcmp(copy, v, n);
}
""" + header[header.index('#define CONNECT_DHCP_MAX_OPTIONS'):header.index('} connect_dhcp_detail_t;')+len('} connect_dhcp_detail_t;')] + """
#pragma pack(pop)
static connect_dhcp_detail_t s_dhcp_detail;
static bool s_have_ip;
static int losses;
#define CONNECT_EVENT_IP_LOST 1
static void dispatch_event(int event) { assert(event == CONNECT_EVENT_IP_LOST); ++losses; }
""" + function('components/connect/connect.c', 'static void clear_lease_locked(') + function(
    'components/connect/connect.c', 'static void publish_address_cleared(') + """

static void connect_copy_dhcp_detail(connect_dhcp_detail_t *d) { *d = s_dhcp_detail; }
typedef enum { NETDIAG_CAPTIVE_UNKNOWN, NETDIAG_CAPTIVE_DETECTED, NETDIAG_CAPTIVE_NOT_DETECTED } netdiag_captive_status_t;
typedef enum { CAPPORT_PROBE_ERROR, CAPPORT_PROBE_EXPECTED, CAPPORT_PROBE_UNEXPECTED } captive_probe_result_t;
#define CAPPORT_APPLE_URL "a"
#define CAPPORT_MICROSOFT_URL "m"
static int calls;
static captive_probe_result_t captive_portal_probe(const char *url, const char *body) {
    calls++;
    return CAPPORT_PROBE_EXPECTED;
}
""" + function('components/connect/connect.c', 'void lwip_dhcp_on_extra_option(') + '\n' + function(
    'components/netdiag/captive_portal.c', 'netdiag_captive_status_t netdiag_detect_captive_portal(') + """
int main(void) {
    char data[] = "_urn:ietf:params:capport:unrestricted";
    struct pbuf p = {data, data+20, 20, 37};
    s_dhcp_detail.valid = true;
    lwip_dhcp_on_extra_option(NULL, 0, 114, 36, &p, 1);
    assert(netdiag_detect_captive_portal() == NETDIAG_CAPTIVE_NOT_DETECTED);
    assert(s_dhcp_detail.raw_options[0].len == 36);
    assert(!memcmp(s_dhcp_detail.raw_options[0].value, data+1, 32));
    s_dhcp_detail.num_raw_options = CONNECT_DHCP_MAX_OPTIONS;
    data[36] = 'x';
    lwip_dhcp_on_extra_option(NULL, 0, 114, 36, &p, 1);
    data[36] = 'd';
    lwip_dhcp_on_extra_option(NULL, 0, 114, 36, &p, 1);
    assert(netdiag_detect_captive_portal() == NETDIAG_CAPTIVE_DETECTED);
    for (int n=35; n<=37; n++) {
        p.size = 36;
        s_dhcp_detail = (connect_dhcp_detail_t){.valid=true};
        lwip_dhcp_on_extra_option(NULL, 0, 114, n, &p, 1);
        assert(netdiag_detect_captive_portal() == NETDIAG_CAPTIVE_DETECTED);
    }
    assert(!calls);
    s_have_ip = true;
    publish_address_cleared(false);
    assert(losses == 1 && !s_have_ip && !s_dhcp_detail.valid && !s_dhcp_detail.num_raw_options);
    lwip_dhcp_on_extra_option(NULL, 0, 114, 35, &p, 1);
    publish_address_cleared(false);
    assert(losses == 1 && s_dhcp_detail.num_raw_options == 1);
    publish_address_cleared(true);
    assert(losses == 2 && !s_dhcp_detail.num_raw_options);
    s_dhcp_detail = (connect_dhcp_detail_t){.valid=true};
    assert(netdiag_detect_captive_portal() == NETDIAG_CAPTIVE_NOT_DETECTED && calls == 2);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = tmp + '/test'
    subprocess.run(['cc', '-std=c11', '-x', 'c', '-', '-o', exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
