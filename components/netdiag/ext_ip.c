#include <string.h>
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <errno.h>
#include "lwip/inet.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "lwip/def.h"
#include "ext_ip.h"

static const char *TAG = "netdiag/ext_ip";

#define MAX_HTTP_OUTPUT_BUFFER 256
#define EXTERNAL_API_IPV4 "http://4.ident.me"
#define EXTERNAL_API_IPV6 "http://6.ident.me"

typedef struct {
    char *buffer;
    size_t capacity;
    size_t length;
} http_buffer_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    http_buffer_t *ctx = (http_buffer_t *)evt->user_data;

    if (evt->event_id == HTTP_EVENT_ON_DATA) {
        size_t available = ctx->capacity - ctx->length - 1;
        size_t copy_len = evt->data_len;

        if (copy_len > available) {
            copy_len = available;
        }

        if (copy_len > 0) {
            memcpy(
                ctx->buffer + ctx->length,
                evt->data,
                copy_len
            );

            ctx->length += copy_len;
            ctx->buffer[ctx->length] = '\0';
        }

        // Optionally detect truncation
        if (copy_len < (size_t)evt->data_len) {
            ESP_LOGW(TAG, "HTTP response truncated");
        }
    }

    return ESP_OK;
}

int http_get(const char* host, int port, void* buffer, size_t buffer_size, size_t* len) {
    http_buffer_t response = {
        .buffer = buffer,
        .capacity = buffer_size,
        .length = 0,
    };

    esp_http_client_config_t config = {
        .url = host,
        .port = port,
        .user_data = &response,
        .event_handler = http_event_handler,
    };

    esp_http_client_handle_t client =
        esp_http_client_init(&config);

    esp_err_t err = esp_http_client_perform(client);

    if (err == ESP_OK) {
        int status = esp_http_client_get_status_code(client);
        *len = esp_http_client_get_content_length(client);

        ESP_LOGI(TAG, "HTTP status: %d", status);
        ESP_LOGI(TAG, "Content length: %d", *len);
    }

    esp_http_client_cleanup(client);

    return err;
}

void get_ext_ip(netdiag_ext_ip_result_t *out) {
    char ipv4_address[256];
    char ipv6_address[256];

    memset(ipv4_address, 0, MAX_HTTP_OUTPUT_BUFFER);
    memset(ipv6_address, 0, MAX_HTTP_OUTPUT_BUFFER);

    int status = 0;
    size_t len = 0;
    bool ipv4_ok, ipv6_ok;

    status = http_get(EXTERNAL_API_IPV4, 80, (void*)ipv4_address, sizeof(ipv4_address), &len);
    ipv4_ok = (status == ESP_OK);
    if (ipv4_ok) {
        ESP_LOGI(TAG, "External IPv4 address: %s", ipv4_address);
    } else {
        ESP_LOGW(TAG, "error getting IPv4 address: %s", esp_err_to_name(status));
    }
    status = http_get(EXTERNAL_API_IPV6, 80, (void*)ipv6_address, sizeof(ipv6_address), &len);
    ipv6_ok = (status == ESP_OK);
    if (ipv6_ok) {
        ESP_LOGI(TAG, "External IPv6 address: %s", ipv6_address);
    } else {
        ESP_LOGW(TAG, "error getting IPv6 address: %s", esp_err_to_name(status));
    }

    if (out) {
        *out = (netdiag_ext_ip_result_t){ .ran = true, .ipv4_ok = ipv4_ok, .ipv6_ok = ipv6_ok };
        // report buffers are fixed-size for BLE transport -- truncate rather
        // than overflow if a response is ever longer than expected
        strlcpy(out->ipv4, ipv4_address, sizeof(out->ipv4));
        strlcpy(out->ipv6, ipv6_address, sizeof(out->ipv6));
    }
}

void get_ext_ip_ipv6(netdiag_ext_ip_result_t *out)
{
    netdiag_ext_ip_result_t result = { .ran = true };
    struct addrinfo hints = { .ai_family = AF_INET6, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    int rc = getaddrinfo("6.ident.me", "80", &hints, &res);
    if (rc != 0) goto done;
    int sock = socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) { freeaddrinfo(res); goto done; }
    struct timeval timeout = { .tv_sec = 4 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    if (connect(sock, res->ai_addr, res->ai_addrlen) == 0) {
        static const char request[] = "GET / HTTP/1.0\r\nHost: 6.ident.me\r\nConnection: close\r\n\r\n";
        if (send(sock, request, sizeof(request) - 1, 0) == sizeof(request) - 1) {
            char response[512];
            size_t used = 0;
            ssize_t n;
            while (used < sizeof(response) - 1 && (n = recv(sock, response + used, sizeof(response) - used - 1, 0)) > 0) used += (size_t)n;
            response[used] = '\0';
            char *body = strstr(response, "\r\n\r\n");
            if (body && !strncmp(response, "HTTP/1.", 7) && strstr(response, " 200 ")) {
                body += 4;
                while (*body == ' ' || *body == '\r' || *body == '\n') ++body;
                char *end = strpbrk(body, "\r\n");
                if (end) *end = '\0';
                struct in6_addr parsed;
                if (*body && strlen(body) < sizeof(result.ipv6) && inet_pton(AF_INET6, body, &parsed) == 1) {
                    result.ipv6_ok = true;
                    strlcpy(result.ipv6, body, sizeof(result.ipv6));
                }
            }
        }
    }
    close(sock);
    freeaddrinfo(res);
done:
    if (out) *out = result;
}
