#include "lwip/def.h" // htons
#include "esp_log.h"
#include "rfc2544_engine.h"
#include "oam_proto.h"
#include "oam.h"

static const char *TAG = "rfc2544/oam";

bool rfc2544_oam_trigger_remote_loopback(void)
{
    // flags=0 skips the discovery-phase state (Local/Remote
    // Evaluating/Stable bits) 802.3ah normally negotiates via
    // Information PDUs before loopback control is expected -- this
    // is a one-shot direct command aimed at test-mode loopback
    // responders, not a full OAM peer implementation.
    oam_loopback_pdu_t pdu = {
        .hdr = {
            .subtype = OAM_SUBTYPE,
            .flags = htons(0x0000),
            .code = OAM_CODE_LOOPBACK,
        },
        .command = OAM_LOOPBACK_ENABLE,
    };
    ESP_LOGI(TAG, "Sending OAM Loopback Control (Enable) to trigger remote loopback");
    return rfc2544_engine_send_raw(OAM_ETHERTYPE, OAM_SLOW_PROTOCOLS_MAC, &pdu, sizeof(pdu));
}
