#include <string.h>
#include "freertos/FreeRTOS.h"
#include "netdiag_internal.h"

static netdiag_targets_t targets = {
    .ping_ipv4 = "1.1.1.1",
    .ping_ipv6 = "2606:4700:4700::1111",
    .dns_tcp_host = "google.com",
};
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;

void netdiag_copy_targets(netdiag_targets_t *out)
{
    portENTER_CRITICAL(&lock);
    *out = targets;
    portEXIT_CRITICAL(&lock);
}

#if CONFIG_IDF_TARGET_ESP32S3
#include <arpa/inet.h>
#include <sys/socket.h>
#include <ctype.h>
#include "nvs_flash.h"

// lwIP accepts abbreviated, octal and hexadecimal IPv4 input.
static bool valid_ipv4(const char *s)
{
    struct in_addr addr;
    char text[INET_ADDRSTRLEN];
    if (inet_pton(AF_INET, s, &addr) != 1 || !inet_ntop(AF_INET, &addr, text, sizeof(text)) ||
        strcmp(text, s)) return false;
    uint32_t ip = ntohl(addr.s_addr);
    return ip != INADDR_ANY && ip != INADDR_BROADCAST && !IN_MULTICAST(ip);
}

static bool valid_ipv6(const char *s)
{
    // lwIP can ignore suffixes, extra digits and repeated compression.
    const char *gap = strstr(s, "::");
    if (!*s || (*s == ':' && gap != s) || (gap && strstr(gap + 1, "::"))) return false;
    unsigned groups = 0;
    for (const char *p = s; *p;) {
        size_t digits = strspn(p, "0123456789abcdefABCDEF");
        if (p[digits] == '.') {
            if (!valid_ipv4(p)) return false;
            groups += 2;
            break;
        }
        if (digits > 4) return false;
        if (digits) ++groups;
        p += digits;
        if (!*p) break;
        if (*p != ':' || (!p[1] && (p == s || p[-1] != ':'))) return false;
        ++p;
    }
    if (gap ? groups >= 8 : groups != 8) return false;
    struct in6_addr addr;
    return inet_pton(AF_INET6, s, &addr) == 1 && !IN6_IS_ADDR_UNSPECIFIED(&addr) &&
           !IN6_IS_ADDR_MULTICAST(&addr) && !IN6_IS_ADDR_LINKLOCAL(&addr) && !IN6_IS_ADDR_V4MAPPED(&addr);
}

static bool valid_host(const char *s)
{
    struct in_addr addr;
    if (inet_aton(s, &addr)) return false;
    size_t label = 0;
    for (const char *p = s; *p; ++p) {
        if (*p == '.') {
            if (!label || p[-1] == '-') return false;
            label = 0;
        } else {
            if (*p == '-' ? !label : !isalnum((unsigned char)*p)) return false;
            if (++label > 63) return false;
        }
    }
    return label && s[strlen(s) - 1] != '-';
}

static const struct {
    const char *key;
    char *value;
    size_t capacity;
    bool (*valid)(const char *);
} settings[] = {
    [TARGET_PING4] = {"ping4", targets.ping_ipv4, sizeof(targets.ping_ipv4), valid_ipv4},
    [TARGET_PING6] = {"ping6", targets.ping_ipv6, sizeof(targets.ping_ipv6), valid_ipv6},
    [TARGET_DNS80] = {"dns80", targets.dns_tcp_host, sizeof(targets.dns_tcp_host), valid_host},
};

esp_err_t netdiag_load_targets(void)
{
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) return err;
    nvs_handle_t nvs;
    err = nvs_open("netdiag", NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i) {
        char value[sizeof(targets.dns_tcp_host)];
        size_t len = settings[i].capacity;
        err = nvs_get_str(nvs, settings[i].key, value, &len);
        if (err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH ||
            err == ESP_ERR_NVS_TYPE_MISMATCH) continue;
        if (err != ESP_OK) {
            nvs_close(nvs);
            return err;
        }
        if (len && strnlen(value, len) == len - 1 && settings[i].valid(value))
            memcpy(settings[i].value, value, len);
    }
    nvs_close(nvs);
    return ESP_OK;
}

// The NimBLE host serializes writes. Keep flash operations outside the snapshot lock.
esp_err_t netdiag_set_target(netdiag_target_t target, const char *value)
{
    if ((unsigned)target >= sizeof(settings) / sizeof(settings[0]) || !value ||
        strlen(value) >= settings[target].capacity || !settings[target].valid(value))
        return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("netdiag", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_str(nvs, settings[target].key, value);
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&lock);
        strcpy(settings[target].value, value);
        portEXIT_CRITICAL(&lock);
    }
    return err;
}
#endif
