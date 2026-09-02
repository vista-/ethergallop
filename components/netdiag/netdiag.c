#include <sys/socket.h>
#include <netdb.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "connect.h"
#include "netdiag.h"
#include "netdiag_internal.h"
#include "ping.h"
#include "tcp.h"
#include "stun.h"
#include "ext_ip.h"

static const char *TAG = "netdiag";

volatile bool s_link_up = false;

/* ============================================================
 * The actual test sequence -- unchanged from before, just renamed
 * and made internal now that it's triggered by events instead of
 * called directly.
 * ============================================================ */
static void netdiag_run_once(void)
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    esp_netif_ip_info_t ip_info;
    if (netif && esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.gw.addr != 0) {
        ip_addr_t gw = IPADDR4_INIT(ip_info.gw.addr);
        char gw_str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &(gw), gw_str, INET_ADDRSTRLEN);
        ping_host(gw_str);
    } else {
        ESP_LOGW(TAG, "No gateway address available -- skipping gateway ping");
    }

    ping_host("1.1.1.1");
    ping_host("google.com");

    // Give the pings above a moment to finish before opening the TCP test
    vTaskDelay(pdMS_TO_TICKS(3000));

    tcp_connect_test("google.com", 80);

    stun_udp_loss_probe();

    get_ext_ip();
}

/* ============================================================
 * Event-driven trigger
 * ============================================================ */
static SemaphoreHandle_t s_trigger;

static void connect_event_handler(connect_event_t event, void *ctx)
{
    switch (event) {
        case CONNECT_EVENT_GOT_IP:
            xSemaphoreGive(s_trigger); // wake netdiag_task for a fresh pass
            break;
        case CONNECT_EVENT_LINK_UP:
            s_link_up = true;
            break;
        case CONNECT_EVENT_LINK_DOWN:
            s_link_up = false;
            // Deliberately no action beyond the flag itself here --
            // ping/TCP sub-tests are already short/bounded and will
            // finish on their own. The STUN loop checks this flag
            // directly (see stun_udp_loss_probe()) since it's the one
            // long-running test where "keep going for minutes after
            // the cable was pulled" is actually worth avoiding.
            break;
        default:
            break;
    }
}

static void netdiag_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(s_trigger, portMAX_DELAY);
        ESP_LOGI(TAG, "IP acquired -- running diagnostic pass");
        netdiag_run_once();
    }
}

/* ============================================================
 * Public API
 * ============================================================ */
void netdiag_start(void)
{
    s_trigger = xSemaphoreCreateBinary();
    xTaskCreate(netdiag_task, "netdiag", 8192, NULL, 5, NULL);
    connect_register_event_cb(connect_event_handler, NULL);
    // If a lease is already held at registration time, the replay in
    // connect_register_event_cb() fires GOT_IP immediately, which
    // gives the semaphore right away and triggers an initial pass.
}