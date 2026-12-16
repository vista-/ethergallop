"""Drive the firmware worker through synthetic task notifications and ATT backpressure."""
from pathlib import Path
import tempfile
import subprocess

gatt = Path('components/ble_gatt/ble_gatt.c').read_text()
masks = gatt[gatt.index('#define BIT_SECTION'):gatt.index('static TaskHandle_t s_report_task')]
worker = gatt[gatt.index('// Only the report worker'):gatt.index('static void on_connect_event')]
test = r"""
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "report.h"
#define portENTER_CRITICAL(x)
#define portEXIT_CRITICAL(x)
#define xSemaphoreTake(x,y)
#define xSemaphoreGive(x)
#define vTaskDelay(x)
#define BLE_HS_ENOMEM 1
#define BLE_HS_EAGAIN 2
#define BLE_HS_EBUSY 3
#define BLE_HS_CONN_HANDLE_NONE 65535
#define ESP_LOGW(...)
#define ESP_LOGD(...)
#define ble_gap_terminate(x,y) abort()
#define pdMS_TO_TICKS(x) (x)
typedef unsigned TickType_t;
typedef struct { bool enabled; unsigned link_id, ipv4_id, ipv6_id, last_link_id; } connect_context_t;
static connect_context_t context = {true, 3, 5, 6, 3};
static unsigned s_conn_handle=1, s_connection_generation=1, s_reauth_generation;
static unsigned s_subscription_conn_handle=1, s_authenticated_conn_handle=1;
static bool s_subscribed=true, s_authenticated=true;
static char s_device_name[]="Tester";
static unsigned step, updates, route_bytes, route_complete, v4_complete, retries;
static unsigned lldp, last_revision, last_section, seen, link_revision;
static uint32_t events;
static connect_context_t connect_snapshot(void *a, void *b) { return context; }
static bool connection_is_secure(unsigned conn, uint16_t *mtu) { *mtu=23; return s_authenticated; }
static bool fail_encode, interrupt;
size_t report_encode(report_section_t id, const char *name, const uint8_t **bytes) {
    static uint8_t result[99];
    if (fail_encode) return 0;
    *bytes = result;
    if (interrupt && id == REPORT_IPV4) s_authenticated = false;
    result[0] = 0;
    result[1] = id == REPORT_PTP ? ++updates : id == REPORT_CONNECTION ? context.link_id : id;
    return id == REPORT_ROUTE ? 99 : 2;
}
static int send_notification(uint16_t conn, void *frame, size_t n) {
    uint8_t *p = frame;
    assert(s_authenticated && s_subscribed && n > 10 && n <= 20);
    unsigned id=p[1], offset=p[6], rev=p[2];
    if (id == REPORT_ROUTE && !retries++) return BLE_HS_ENOMEM;
    if (id == REPORT_ROUTE && !route_complete) {
        assert(offset == route_bytes && rev == 1);
        route_bytes += n-10;
        if (route_bytes == 99) route_complete++;
    }
    if (id == REPORT_IPV4) v4_complete++;
    if (id == REPORT_LLDP) { assert(rev == 1); lldp++; }
    if (events == 2 && !link_revision) { assert(id == REPORT_CONNECTION); link_revision=rev; }
    last_section=id;
    last_revision=rev;
    seen |= BIT_SECTION(id);
    return 0;
}
static bool xTaskNotifyWait(unsigned clear, unsigned after, uint32_t *out, unsigned wait) {
    ++step;
    assert(step < 150);
    *out = 0;
    if (!route_complete) {
        *out = BIT_SECTION(REPORT_PTP) | BIT_SECTION(REPORT_ROUTE);
        if (route_bytes) assert(v4_complete);
        return true;
    }
    if (seen != ALL_SECTIONS || !wait) return false;
    assert(route_bytes == 99 && updates > 1);
    switch (++events) {
        case 1:
            *out = BIT_SECTION(REPORT_LLDP) << FORCE_SHIFT;
            break;
        case 2:
            assert(lldp == 2 && last_section == REPORT_LLDP && last_revision == 1);
            context.link_id = context.last_link_id = 4;
            *out = BIT_SECTION(REPORT_CONNECTION);
            break;
        case 3:
            assert(link_revision == 2);
            s_authenticated = false;
            *out = RESET_REPORT;
            break;
        case 4:
            s_authenticated = true;
            s_connection_generation++;
            *out = RESET_REPORT;
            break;
        case 5:
            assert(lldp == 3 && v4_complete == 2);
            interrupt = true;
            *out = BIT_SECTION(REPORT_IPV4) << FORCE_SHIFT;
            break;
        case 6:
            assert(!s_authenticated && v4_complete == 2);
            exit(0);
    }
    return true;
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = tmp+'/delivery'
    source = masks + test + worker + '''
    int main(void) {
        assert(prepare_section(REPORT_CONNECTION, false));
        section_cache_t *cache = &s_cache[REPORT_CONNECTION];
        fail_encode = true;
        assert(!prepare_section(REPORT_CONNECTION, true));
        assert(cache->bytes[1] == 3 && cache->revision == 1);
        fail_encode = false;
        cache->revision = UINT32_MAX;
        cache->bytes[1] = 0;
        assert(prepare_section(REPORT_CONNECTION, false) && cache->revision == 1);
        report_task(NULL);
    }'''
    subprocess.run(['cc', '-std=c11', '-Icomponents/ble_gatt', 'components/ble_gatt/report_frame.c',
                    '-x', 'c', '-', '-o', exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
