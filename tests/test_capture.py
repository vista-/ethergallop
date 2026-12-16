"""Reassemble a real capture worker batch with a simulated NimBLE receiver."""
from pathlib import Path
import subprocess
import tempfile

test = r"""
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "capture_stream.h"
#define BLE_HS_ENOTCONN 1
#define BLE_HS_ENOMEM 2
#define BLE_HS_EAGAIN 3
#define BLE_HS_CONN_HANDLE_NONE 65535
#define pdMS_TO_TICKS(t) (t)
typedef unsigned TickType_t;
static unsigned ticks, mtu, offset, attempts, records;
static uint8_t bytes[402];
static unsigned xTaskGetTickCount(void) { return ticks; }
static void vTaskDelay(unsigned t) { ticks += t; assert(ticks < 2000); }
static unsigned le16(const uint8_t *p) { return p[0] + (p[1] << 8); }
struct os_mbuf { uint8_t *data; unsigned len; };
static struct os_mbuf *ble_hs_mbuf_from_flat(uint8_t *data, unsigned len) {
    static struct os_mbuf m;
    m = (struct os_mbuf){data, len};
    return &m;
}
static int ble_gatts_notify_custom(unsigned conn, unsigned handle, struct os_mbuf *m) {
    assert(conn == 1 && handle == 2 && m->len <= mtu-3 && m->len > 16);
    if (!attempts++) return BLE_HS_ENOMEM;
    const uint8_t *p = m->data;
    assert(p[0] == 1 && le16(p+2) == 42 && le16(p+4) == 0 && !le16(p+6) && !le16(p+8));
    assert(le16(p+10) == offset && le16(p+12) == sizeof(bytes) && !le16(p+14));
    unsigned end = offset + m->len - 16;
    assert(end <= sizeof(bytes));
    assert(p[1] == ((offset == 0) | ((end == sizeof(bytes)) << 1)));
    memcpy(bytes+offset, p+16, end-offset);
    offset = end;
    return 0;
}
bool capture_link_snapshot(uint16_t *conn, uint32_t *gen, uint16_t *size) {
    *conn = 1; *gen = 7; *size = mtu;
    return true;
}
bool capture_session_active(uint32_t session) { return session == 42; }
bool capture_link_still_valid(uint16_t conn, uint32_t gen, uint32_t session) {
    return conn == 1 && gen == 7 && capture_session_active(session);
}
bool capture_dequeue(capture_record_t *record, uint32_t *session) {
    if (records++) return false;
    *session = 42;
    *record = (capture_record_t){.timestamp_us=0x0807060504030201ULL, .sequence=256,
        .original_len=70000, .captured_len=384, .truncated=true, .direction=CAPTURE_DIRECTION_TX};
    for (unsigned i=0; i<384; i++) record->bytes[i] = i;
    return true;
}
void capture_account_batch(uint32_t session, uint32_t count, bool success) {
    assert(success && count == 1 && session == 42 && offset == sizeof(bytes));
    const uint8_t header[] = {0,1,0,0,1,2,3,4,5,6,7,8,255,255,128,1,1,1};
    assert(!memcmp(header, bytes, 18));
    for (unsigned i=0; i<384; i++) assert(bytes[18+i] == (uint8_t)i);
    exit(0);
}
int main(int argc, char **argv) {
    mtu = atoi(argv[1]);
    uint8_t status[32];
    capture_status_t s = {42, true, 6, 5, 1, 2, 1, 2, 32};
    encode_capture_status(status, &s);
    const uint8_t expected[32] = {1,1,[4]=42,[8]=6,[12]=5,[16]=1,[20]=2,[24]=1,[28]=2,[30]=32};
    assert(!memcmp(status, expected, sizeof(status)));
    uint16_t handle = 2;
    capture_stream_task(&handle);
    abort();
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    for name in ['esp_eth_mac.h', 'freertos/FreeRTOS.h', 'freertos/task.h', 'host/ble_hs.h', 'host/ble_gatt.h', 'os/os_mbuf.h']:
        (path/name).parent.mkdir(exist_ok=True)
        (path/name).touch()
    (path/'esp_err.h').write_text('typedef int esp_err_t;')
    (path/'esp_eth.h').write_text('typedef void *esp_eth_handle_t, esp_eth_mac_t;')
    (path/'esp_netif.h').write_text('typedef void esp_netif_t;')
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I'+tmp, '-Icomponents/ble_gatt',
                    '-Icomponents/capture/include', '-x', 'c', '-', '-o', path/'capture'],
                   input=test+'\n#include "capture_stream.c"\n', text=True, check=True)
    for mtu in (23, 517):
        subprocess.run([path/'capture', str(mtu)], check=True, timeout=5)
