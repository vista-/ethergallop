"""Inject late ping callbacks into the real per-family publication path."""
from pathlib import Path
import tempfile
import subprocess

source = Path('components/netdiag/netdiag.c').read_text()
state = source[source.index('static netdiag_family_t s_reports'):source.index('static ping_session_t *launch_ping')]
test = r"""
#include <assert.h>
#include "ping.h"
#include "connect.h"

#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_STATE 2
#define ESP_OK 0
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) assert(!*(lock)); ++*(lock)
#define portEXIT_CRITICAL(lock) assert(*(lock)); --*(lock)

static connect_context_t context = {.ipv4_id = 1, .ipv6_id = 2};
connect_context_t connect_snapshot(connect_dhcp_detail_t *lease, connect_ipv6_detail_t *v6)
{
    return context;
}
"""
main = r"""
static void changed(void *ctx) { assert(!s_lock); }
int main(void)
{
    assert(netdiag_register_report_cb(changed, NULL) == ESP_OK);
    netdiag_family_t v4 = {.address_id=1,.run_id=1,.portal_status=TEST_RUNNING},
                     v6 = {.address_id=2,.run_id=1}, view;
    ping_key_t key = {.run_id=1};
    netdiag_ping_result_t result = {.status=TEST_DONE,.sent=3,.received=3};
    v4.ping[0].status = TEST_RUNNING;
    assert(publish(false, &v4) && publish(true, &v6));
    netdiag_ping_finished(key, &result);
    netdiag_copy_family(false, &view);
    assert(view.state == NETDIAG_FAMILY_PENDING && view.portal_status == TEST_RUNNING);
    assert(view.ping[0].received == 3);
    v6.state = NETDIAG_FAMILY_COMPLETE;
    v4.portal_status = TEST_DONE;
    assert(publish(true, &v6) && publish(false, &v4));
    assert(v4.ping[0].received == 3);
    context.ipv4_id = 0;
    netdiag_copy_family(false, &view);
    assert(view.state == NETDIAG_FAMILY_NOT_APPLICABLE && !view.ping[0].sent);
    context.ipv4_id = 3;
    assert(!publish(false, &v4));
    v4 = (netdiag_family_t){.run_id=2,.address_id=3};
    v4.ping[0].status = TEST_RUNNING;
    assert(publish(false, &v4));
    netdiag_ping_finished(key, &result);
    netdiag_copy_family(false, &view);
    assert(view.ping[0].status == TEST_RUNNING && !view.ping[0].sent);
    netdiag_copy_family(true, &view);
    assert(view.state == NETDIAG_FAMILY_COMPLETE && view.address_id == 2);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = tmp+'/progress'
    Path(tmp, 'esp_err.h').write_text('typedef int esp_err_t;\n')
    Path(tmp, 'esp_eth.h').write_text('typedef void *esp_eth_handle_t;\n')
    subprocess.run(['cc', '-std=c11', '-I'+tmp, '-Icomponents/netdiag/include',
                    '-Icomponents/netdiag', '-Icomponents/connect/include', '-x', 'c', '-', '-o', exe],
                   input='#include <stddef.h>\n'+test+state+main, text=True, check=True)
    subprocess.run([exe], check=True)
