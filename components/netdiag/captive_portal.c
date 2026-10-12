#include <string.h>
#include "esp_http_client.h"
#include "esp_log.h"
#include "connect.h"
#include "netdiag_internal.h"

static const char *TAG = "netdiag/captive";

#define CAPPORT_APPLE_URL "http://captive.apple.com/hotspot-detect.html"
#define CAPPORT_MICROSOFT_URL "http://www.msftconnecttest.com/connecttest.txt"
#define CAPPORT_HTTP_TIMEOUT_MS 5000
#define CAPPORT_RESPONSE_MAX 96

typedef struct {
    char body[CAPPORT_RESPONSE_MAX];
    size_t length;
    bool truncated;
} captive_http_response_t;

typedef enum {
    CAPPORT_PROBE_ERROR,
    CAPPORT_PROBE_EXPECTED,
    CAPPORT_PROBE_UNEXPECTED,
} captive_probe_result_t;

static esp_err_t captive_http_event_handler(esp_http_client_event_t *event)
{
    captive_http_response_t *response = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA) {
        size_t available = sizeof(response->body) - response->length;
        size_t copy_len = event->data_len < available ? event->data_len : available;
        if (copy_len) {
            memcpy(response->body + response->length, event->data, copy_len);
            response->length += copy_len;
        }
        if (copy_len < (size_t)event->data_len) response->truncated = true;
    }
    return ESP_OK;
}

static captive_probe_result_t captive_portal_probe(const char *url, const char *expected_body)
{
    captive_http_response_t response = {0};
    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = CAPPORT_HTTP_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .event_handler = captive_http_event_handler,
        .user_data = &response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Could not initialize captive-portal probe for %s", url);
        return CAPPORT_PROBE_ERROR;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = err == ESP_OK ? esp_http_client_get_status_code(client) : 0;
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Captive-portal probe failed for %s: %s", url, esp_err_to_name(err));
        return CAPPORT_PROBE_ERROR;
    }

    size_t body_length = response.length;
    while (body_length > 0 &&
           (response.body[body_length - 1] == ' ' ||
            response.body[body_length - 1] == '\t' ||
            response.body[body_length - 1] == '\r' ||
            response.body[body_length - 1] == '\n')) {
        body_length--;
    }
    bool expected = status == 200 && !response.truncated &&
                    body_length == strlen(expected_body) &&
                    memcmp(response.body, expected_body, body_length) == 0;
    ESP_LOGI(TAG, "Captive-portal probe %s: HTTP %d, %s",
             url, status, expected ? "expected response" : "unexpected response");
    return expected ? CAPPORT_PROBE_EXPECTED : CAPPORT_PROBE_UNEXPECTED;
}

netdiag_captive_status_t netdiag_detect_captive_portal(void)
{
    const connect_dhcp_detail_t *dhcp = connect_get_dhcp_detail();
    if (dhcp->valid && dhcp->capport_option_present) {
        return dhcp->capport_option_captive
                   ? NETDIAG_CAPTIVE_DETECTED
                   : NETDIAG_CAPTIVE_NOT_DETECTED;
    }

    bool probe_error = false;
    captive_probe_result_t result =
        captive_portal_probe(CAPPORT_APPLE_URL,
                             "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>");
    if (result == CAPPORT_PROBE_UNEXPECTED) return NETDIAG_CAPTIVE_DETECTED;
    probe_error |= result == CAPPORT_PROBE_ERROR;

    result = captive_portal_probe(CAPPORT_MICROSOFT_URL, "Microsoft Connect Test");
    if (result == CAPPORT_PROBE_UNEXPECTED) return NETDIAG_CAPTIVE_DETECTED;
    probe_error |= result == CAPPORT_PROBE_ERROR;

    return probe_error ? NETDIAG_CAPTIVE_UNKNOWN : NETDIAG_CAPTIVE_NOT_DETECTED;
}
