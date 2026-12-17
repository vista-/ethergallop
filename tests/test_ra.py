"""Replay advertisements against the production IPv6 gateway state."""
from pathlib import Path
import subprocess
import tempfile

connect = Path('components/connect/connect.c').read_text()
source = """
#include <arpa/inet.h>
#include <assert.h>
#include <string.h>
#include "connect.h"
#include "icmp6_ra_proto.h"

static connect_ipv6_detail_t s_ipv6_detail;
static uint32_t now, s_ra_expiry_tick;
#define xTaskGetTickCount() now
#define pdMS_TO_TICKS(ms) ((ms) / 10)
""" + connect[connect.index('static bool update_ra_locked'):connect.index('static void ra_task')] + """
int main(void) {
    connect_ipv6_detail_t *d = &s_ipv6_detail;
    icmp6_ra_hdr_t offer = {.router_lifetime = htons(1800)};
    icmp6_ra_hdr_t withdrawal = {0};
    assert(update_ra_locked(&offer, "fe80::1", 2));
    assert(d->ra_seen && s_ra_expiry_tick == 180000);

    now = 1100;
    assert(!update_ra_locked(&withdrawal, "fe80::2", 2));
    assert(!update_ra_locked(&withdrawal, "fe80::1", 3));
    withdrawal.flags = ND_RA_FLAG_M | ND_RA_FLAG_O;
    assert(update_ra_locked(&withdrawal, "fe80::2", 2));
    assert(d->ra_managed && d->ra_other);
    assert(d->ra_router_valid && !strcmp(d->ra_router, "fe80::1"));
    assert(d->ra_router_scope_id == 2 && d->ra_router_lifetime_s == 1800);
    assert(s_ra_expiry_tick == 180000);

    offer.flags = withdrawal.flags;
    assert(!update_ra_locked(&offer, "fe80::1", 2));
    assert(s_ra_expiry_tick == 181100);
    assert(update_ra_locked(&offer, "fe80::2", 2));
    assert(!update_ra_locked(&withdrawal, "fe80::1", 2));
    assert(update_ra_locked(&withdrawal, "fe80::2", 2));
    assert(!d->ra_router_valid && !d->ra_router[0]);
    assert(!d->ra_router_scope_id && !d->ra_router_lifetime_s);
    assert(d->ra_seen && d->ra_managed && d->ra_other);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    Path(tmp, 'esp_err.h').write_text('typedef int esp_err_t;')
    Path(tmp, 'esp_eth.h').write_text('typedef void *esp_eth_handle_t;')
    exe = Path(tmp, 'test')
    subprocess.run(['cc', '-I'+tmp, '-Icomponents/connect/include', '-Icomponents/net_headers/include',
                    '-x', 'c', '-', '-o', exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
