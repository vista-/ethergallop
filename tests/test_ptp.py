"""Replay untagged Ethernet and UDP packets through the S3 estimator."""
from pathlib import Path
import subprocess
import tempfile

probe = Path('components/ptp_probe/ptp_probe_s3.c').read_text()
source = """
#include <arpa/inet.h>
#include <assert.h>
#include <limits.h>
#define ESP_LOGW(...)
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>
#include "announce.h"
#include "connect.h"
#include "ptp_probe.h"
#define portENTER_CRITICAL(lock)
#define portEXIT_CRITICAL(lock)
enum { ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_NOT_SUPPORTED };
static int64_t now = 10000005;
#define esp_timer_get_time() now
""" + probe[probe.index('#define PTP_EVENT_PORT'):probe.index('static const char *TAG')] + """
""" + probe[probe.index('static ptp_probe_report_t'):probe.index('static int open_ptp_tap')].replace(
    'static TaskHandle_t s_task;', '') + probe[probe.index('static void send_delay_req'):probe.index('static void ptp_task')] + """
int main(void) {
    connect_context_t link = {.link_id = 7}, ip = {.link_id = 7, .ipv4_id = 11};
    int fds[FD_COUNT] = {-1, -1, -1};
    s_mac[0] = 2;
    s_local_id[0] = 9;
    update_context(fds, (connect_context_t){0}, link);
    uint8_t frame[78] = {1, 0x1b, 0x19, 0, 0, 0, 4, 0, 0, 0, 0, 1, 0x88, 0xf7};
    uint8_t *p = frame + 14;
    p[1] = 2;
    p[3] = 44;
    p[4] = 3;
    p[6] = 2;
    p[20] = 5;
    p[29] = 1;
    p[31] = 6;
    assert(!parse_ptp(frame, 13, now, link, true));
    assert(!parse_ptp(frame, 57, now, link, true));
    frame[0] = 3;
    assert(!parse_ptp(frame, 60, now, link, true));
    frame[0] = 1;
    frame[13] = 0xcc;
    assert(!parse_ptp(frame, 60, now, link, true));
    frame[13] = 0xf7;
    p[0] = 0x10;
    assert(parse_ptp(frame, 60, now, link, true));
    assert(!s_domain_selected && s_report.status_code == ESP_ERR_NOT_SUPPORTED);
    p[0] = 0;
    assert(parse_ptp(frame, 60, now, link, true));
    expire_observation(link, now);
    assert(s_report.state == PTP_PROBE_SYNC_SEEN && !s_have_follow);
    assert(s_report.link_id == 7 && !s_report.address_id);
    update_context(fds, link, ip);
    p[0] = 8;
    p[42] = 3;
    p[43] = 232; // T1 = 1000 ns
    assert(parse_ptp(p, 44, now, ip, false) && !s_have_follow);
    assert(parse_ptp(frame, 60, now, ip, true) && s_have_follow);
    int pipefd[2];
    assert(pipe(pipefd) == 0);
    now += 2;
    send_delay_req(pipefd[1]);
    close(pipefd[1]);
    uint8_t request[64];
    assert(read(pipefd[0], request, sizeof(request)) == 60);
    close(pipefd[0]);
    assert(!memcmp(request, frame, 6) && !memcmp(request + 6, s_mac, 6));
    assert(be16(request + 12) == 0x88f7 && be16(request + 14) == 0x0102);
    assert(be16(request + 16) == 44 && request[18] == 3 && !memcmp(request + 34, s_local_id, 8));
    assert(be16(request + 42) == 1 && be16(request + 44) == 1 && be16(request + 46) == 0x017f);
    assert(!be16(request + 58));
    update_context(fds, ip, link);
    assert(s_have_delay);
    p[0] = 9;
    p[3] = 54;
    p[31] = 1;
    p[42] = 13;
    p[43] = 72; // T4 = 3400 ns
    memcpy(p + 44, request + 34, 10);
    assert(parse_ptp(p, 54, now, ip, false) && !s_report.delay_valid);
    assert(parse_ptp(frame, 68, now, link, true));
    assert(s_report.state == PTP_PROBE_ESTIMATING && s_report.path_delay_ns == 200);
    assert(s_anchor_ptp_ns == 1200 && !s_report.rate_valid);
    p[0] = 0;
    p[3] = 44;
    p[20] = 7;
    assert(parse_ptp(frame, 60, now, link, true));
    assert(!s_report.delay_valid && !s_have_follow && !s_anchor_us);
    update_context(fds, link, ip);
    expire_observation(ip, now + 5000000);
    assert(s_report.state == PTP_PROBE_STALE && !s_report.master_valid && !s_anchor_us);
    p[0] = 0;
    p[6] = 0;
    p[3] = 44;
    assert(parse_ptp(p, 44, now, ip, false) && s_have_follow);
    assert(s_report.address_id == 11 && !s_report.link_id);
    p[0] = 11;
    p[3] = 64;
    assert(parse_ptp(frame, 78, now, ip, true) && !s_report.announce_valid);
    update_context(fds, ip, link);
    assert(parse_ptp(frame, 78, now, link, true) && s_report.announce_valid);
    update_context(fds, link, (connect_context_t){0});
    assert(!s_report.link_id && !s_report.master_valid && !s_have_sync && !s_have_delay);
    assert(s_report.sync_count == 3 && s_report.delay_req_count == 1);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    Path(tmp, 'esp_err.h').write_text('typedef int esp_err_t;')
    Path(tmp, 'esp_eth.h').write_text('typedef void *esp_eth_handle_t;')
    exe = Path(tmp, 'ptp')
    subprocess.run(['cc', '-I'+tmp, '-Icomponents/connect/include', '-Icomponents/ptp_probe/include',
                    '-Icomponents/ptp_probe', 'components/ptp_probe/announce.c',
                    '-x', 'c', '-', '-o', exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
