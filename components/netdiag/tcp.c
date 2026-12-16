#include <errno.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "tcp.h"

void tcp_connect_test(const char *host, uint16_t port, bool ipv6, netdiag_tcp_result_t *out)
{
    struct addrinfo hints = {.ai_family = ipv6 ? AF_INET6 : AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res;
    *out = (netdiag_tcp_result_t){.status = TEST_DNS, .port = port};
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        ESP_LOGE("netdiag/tcp", "DNS resolve failed for %s", host);
        return;
    }
    if (ipv6)
        ((struct sockaddr_in6 *)res->ai_addr)->sin6_port = htons(port);
    else
        ((struct sockaddr_in *)res->ai_addr)->sin_port = htons(port);
    int sock = socket(res->ai_family, SOCK_STREAM, IPPROTO_TCP);
    out->status = TEST_SETUP;
    if (sock >= 0) {
        int64_t start = esp_timer_get_time();
        int rc = connect(sock, res->ai_addr, res->ai_addrlen);
        int error = rc == 0 ? 0 : errno;
        out->connect_ms = (esp_timer_get_time() - start) / 1000.0;
        out->ok = rc == 0;
        out->status = TEST_DONE;
        ESP_LOGI("netdiag/tcp", "IPv%d %s:%u %.1f ms, errno %d", ipv6 ? 6 : 4, host, port, out->connect_ms,
                 error);
        close(sock);
    }
    freeaddrinfo(res);
}
