"""Exercise the production target settings and BLE dispatch with an in-memory NVS."""
from pathlib import Path
import subprocess
import tempfile

gatt = Path('components/ble_gatt/ble_gatt.c').read_text()
dispatch = gatt[gatt.index('    if (!connection_is_secure(conn_handle, NULL))', gatt.index('char command[COMMAND_MAX')):
                gatt.index('    esp_err_t err;\n    if (strcmp(command, "dhcp_flush")')]
source = r"""
#include <assert.h>
#include "targets.c"
static int refreshes;
static bool authenticated;
#define connection_is_secure(...) authenticated
#define BLE_ATT_ERR_INSUFFICIENT_AUTHEN 1
#define BLE_ATT_ERR_VALUE_NOT_ALLOWED 2
#define BLE_ATT_ERR_UNLIKELY 3
#define xTaskNotify(...) (++refreshes)
#define update_identity(...) 99
#define request_reauthentication() assert(0)
static int command(char *command)
{
""" + dispatch + r"""
    return 99;
}

int main(void)
{
    netdiag_targets_t defaults = targets, snapshot;
    assert(!strcmp(defaults.ping_ipv4, "1.1.1.1"));
    assert(!strcmp(defaults.ping_ipv6, "2606:4700:4700::1111"));
    assert(!strcmp(defaults.dns_tcp_host, "google.com"));
    assert(!netdiag_load_targets());
    assert(command("set_ping4 10.1.2.3") == 1 && !refreshes);
    authenticated = true;
    const char *invalid[] = {
        "set_ping4 ::1", "set_ping4 0.0.0.0", "set_ping4 01.2.3.4", "set_ping4 224.0.0.1",
        "set_ping4 255.255.255.255", "set_ping4 127.1", "set_ping4 192.0.2.1 ",
        "set_ping6 1.1.1.1", "set_ping6 ::", "set_ping6 fe80::1", "set_ping6 fe80::1%1",
        "set_ping6 [::1]", "set_ping6 2001::1::2", "set_ping6 12345::1", "set_ping6 ff02::1",
        "set_ping6 ::ffff:192.0.2.1", "set_dns80 ", "set_dns80 a..b", "set_dns80 1.1.1.1",
        "set_dns80 ::1", "set_dns80 -a", "set_dns80 a-.b", "set_dns80 a.", "set_dns80 a:80",
        "set_dns80 https://a", "set_dns80 a b", "set_dns80  a", "set_dns80 a\n"
    };
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) assert(command((char *)invalid[i]) == 2);
    assert(!refreshes && !memcmp(&targets, &defaults, sizeof(targets)));
    assert(!command("set_ping4 10.1.2.3"));
    assert(!command("set_ping6 fd00:abcd::1"));
    assert(!command("set_dns80 lab-1.example"));
    netdiag_copy_targets(&snapshot);
    assert(!strcmp(snapshot.ping_ipv4,"10.1.2.3") && !strcmp(snapshot.ping_ipv6,"fd00:abcd::1"));
    assert(!strcmp(snapshot.dns_tcp_host,"lab-1.example") && refreshes == 3);
    targets = defaults;
    assert(!netdiag_load_targets() && !memcmp(&targets, &snapshot, sizeof(targets)));
    commit_error = 50;
    assert(command("set_dns80 test.example") == 3 && refreshes == 3);
    assert(!strcmp(targets.dns_tcp_host, snapshot.dns_tcp_host));
    commit_error = 0;
    char host[255];
    memset(host, 'a', 254);
    host[63] = host[127] = host[191] = '.';
    host[254] = 0;
    assert(netdiag_set_target(TARGET_DNS80, host) == ESP_ERR_INVALID_ARG);
    host[253] = 0;
    assert(!netdiag_set_target(TARGET_DNS80, host));
    assert(!strcmp(snapshot.dns_tcp_host, "lab-1.example"));
    host[63] = 'a';
    host[64] = '.';
    assert(netdiag_set_target(TARGET_DNS80, host) == ESP_ERR_INVALID_ARG);
    strcpy(store[0], "invalid");
    targets = defaults;
    assert(!netdiag_load_targets() && !strcmp(targets.ping_ipv4,defaults.ping_ipv4));
    assert(!strcmp(targets.ping_ipv6,snapshot.ping_ipv6) && strlen(targets.dns_tcp_host) == 253);
    assert(!command("set_ping4 1.1.1.1") && !command("set_ping6 2606:4700:4700::1111"));
    assert(!command("set_dns80 google.com"));
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp)
    (path/'freertos').mkdir()
    (path/'freertos/FreeRTOS.h').write_text("""
#define portMUX_TYPE int
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) assert(!(*(p))++)
#define portEXIT_CRITICAL(p) assert(1 == (*(p))--)
""")
    (path/'esp_err.h').write_text('typedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_ERR_INVALID_ARG 8\n')
    (path/'nvs_flash.h').write_text("""
typedef int nvs_handle_t;
enum {NVS_READONLY, NVS_READWRITE, ESP_ERR_NVS_NOT_FOUND, ESP_ERR_NVS_INVALID_LENGTH, ESP_ERR_NVS_TYPE_MISMATCH};
static char store[3][254];
static int commit_error;
#define nvs_flash_init() 0
#define nvs_open(ns,mode,h) (*(h)=0)
#define nvs_commit(h) commit_error
#define nvs_close(h) ((void)0)
static int slot(const char *key) {return !strcmp(key,"ping4") ? 0 : !strcmp(key,"ping6") ? 1 : 2;}
static int nvs_set_str(int h, const char *key, const char *value) {
    if (!commit_error) strcpy(store[slot(key)],value);
    return 0;
}
static int nvs_get_str(int h, const char *key, char *out, size_t *len) {
    char *value = store[slot(key)];
    if (!*value) return ESP_ERR_NVS_NOT_FOUND;
    if (strlen(value) >= *len) return ESP_ERR_NVS_INVALID_LENGTH;
    *len = strlen(value)+1;
    strcpy(out,value);
    return 0;
}
""")
    (path/'test.c').write_text(source)
    subprocess.run(['cc', '-std=gnu11', '-DCONFIG_IDF_TARGET_ESP32S3=1', '-I'+tmp,
                    '-Icomponents/netdiag', '-Icomponents/netdiag/include', path/'test.c',
                    '-o', path/'test'], check=True)
    subprocess.run([path/'test'], check=True)
