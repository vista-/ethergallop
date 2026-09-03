#include <string.h>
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