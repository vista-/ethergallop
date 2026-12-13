#include <sys/socket.h>
#include <netdb.h>
#include "esp_timer.h"
#include "esp_log.h"
#include "tcp.h"

static const char *TAG = "netdiag/tcp";

/* ============================================================
 * TCP connect
 * ============================================================ */
void tcp_connect_test(const char *host, int port, netdiag_tcp_result_t *out)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "DNS resolve failed for %s", host);
        return;
    }
    ((struct sockaddr_in *)res->ai_addr)->sin_port = htons(port);

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int64_t t0 = esp_timer_get_time();
    int rc = connect(sock, res->ai_addr, res->ai_addrlen);
    int64_t t1 = esp_timer_get_time();
    freeaddrinfo(res);

    double connect_ms = (t1 - t0) / 1000.0;
    if (rc == 0) {
        ESP_LOGI(TAG, "TCP connect to %s:%d OK (%.1f ms)", host, port, connect_ms);
    } else {
        ESP_LOGE(TAG, "TCP connect to %s:%d FAILED: errno %d", host, port, errno);
    }
    close(sock);

    if (out) {
        *out = (netdiag_tcp_result_t){
            .ran = true,
            .ok = (rc == 0),
            .port = (uint16_t)port,
            .connect_ms = (float)connect_ms,
        };
    }
}

void tcp_connect_test_ipv6(const char *host, int port, netdiag_tcp_result_t *out)
{
    struct addrinfo hints = { .ai_family = AF_INET6, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE(TAG, "IPv6 DNS resolve failed for %s", host);
        return;
    }
    ((struct sockaddr_in6 *)res->ai_addr)->sin6_port = htons(port);
    int sock = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    int64_t t0 = esp_timer_get_time();
    int rc = sock >= 0 ? connect(sock, res->ai_addr, res->ai_addrlen) : -1;
    int saved_errno = errno;
    int64_t t1 = esp_timer_get_time();
    freeaddrinfo(res);
    double connect_ms = (t1 - t0) / 1000.0;
    if (rc == 0) ESP_LOGI(TAG, "IPv6 TCP connect to %s:%d OK (%.1f ms)", host, port, connect_ms);
    else ESP_LOGE(TAG, "IPv6 TCP connect to %s:%d FAILED: errno %d", host, port, saved_errno);
    if (sock >= 0) close(sock);
    if (out) *out = (netdiag_tcp_result_t){ .ran = true, .ok = (rc == 0),
        .port = (uint16_t)port, .connect_ms = (float)connect_ms };
}
