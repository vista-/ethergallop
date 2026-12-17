"""Check ping interface selection and simulate worker/callback ordering."""
from pathlib import Path
import subprocess
import tempfile

ping = Path('components/netdiag/ping.c').read_text()
source = """
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
typedef unsigned TickType_t;
typedef int *SemaphoreHandle_t;
enum { TEST_TIMEOUT };
typedef int ping_key_t;
typedef struct { int status; bool ran; unsigned sent; } netdiag_ping_result_t;
typedef struct ping_session ping_session_t;
static unsigned now, deleted;
#define xTaskGetTickCount() now
#define pdTRUE 1
#define ESP_LOGW(...)
static void vSemaphoreDelete(int *s) { ++deleted; free(s); }
static int xSemaphoreTake(int *s, unsigned wait) {
    assert(wait <= 100);
    return *s;
}
""" + ping[ping.index('enum { PROBES'):ping.index('static void on_ping_success')] + """
typedef struct { bool ipv6; unsigned zone; } ip_addr_t;
typedef struct { ip_addr_t target_addr; unsigned interface, count, interval_ms; } esp_ping_config_t;
#define ESP_PING_DEFAULT_CONFIG() {0}
#define IP_IS_V6(addr) ((addr)->ipv6)
#define ip_2_ip6(addr) (addr)
#define ip6_addr_zone(addr) ((addr)->zone)
static unsigned ping_interface(ip_addr_t target) {
""" + ping[ping.index('esp_ping_config_t cfg'):ping.index('ping_session_t *ctx = calloc')] + """
    return cfg.interface;
}
int main(void) {
    assert(ping_interface((ip_addr_t){true, 2}) == 2);
    assert(ping_interface((ip_addr_t){true, 0}) == 0);
    assert(ping_interface((ip_addr_t){false, 2}) == 0);
    for (unsigned late=0; late<2; ++late) {
        ping_session_t *ctx = calloc(1, sizeof(*ctx));
        ctx->done = calloc(1, sizeof(int));
        atomic_init(&ctx->refs, 2);
        ctx->budget = 100;
        ctx->started = UINT32_MAX-50;
        now = late ? 51 : 1;
        if (!late) {
            ctx->result.sent = 3;
            *ctx->done = 1;
            release_session(ctx);
        }
        netdiag_ping_result_t result;
        ping_collect(ctx, &result);
        if (late) {
            assert(deleted == 1);
            ctx->result.sent = 3;
            *ctx->done = 1;
            release_session(ctx);
        }
        assert(result.sent == (late ? 0 : 3));
        assert(deleted == late + 1);
    }
}
"""
with tempfile.TemporaryDirectory() as tmp:
    exe = tmp + '/test'
    subprocess.run(['cc', '-std=c11', '-x', 'c', '-', '-o', exe], input=source, text=True, check=True)
    subprocess.run([exe], check=True)
