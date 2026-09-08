#include "lwip/def.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>

#include "rfc2544_engine.h"
#include "oam_proto.h"
#include "oam.h"

static const char *TAG = "rfc2544/oam";

/*
 * Ethernet header:
 *
 *   dst MAC       0..5
 *   src MAC       6..11
 *   EtherType    12..13
 *
 * OAM starts at byte 14:
 *
 *   subtype       14
 *   flags         15..16
 *   code          17
 *   TLVs          18...
 */
#define OAM_HEADER_LEN 4
#define OAM_INFO_MIN_LEN \
    (ETH_HEADER_LEN + OAM_HEADER_LEN + sizeof(oam_information_tlv_t))

static oam_information_tlv_t s_peer_local;
static uint8_t s_peer_mac[6];
static volatile bool s_peer_info_valid = false;


/*
 * Our local Information TLV.
 */
static oam_information_tlv_t make_local_info(void)
{
    oam_information_tlv_t tlv = {
        .type = OAM_INFO_TLV_LOCAL,
        .length = OAM_INFO_TLV_LENGTH,
        .version = OAM_VERSION,
        .revision = htons(0),
        .state = 0x00,

        /*
         * We advertise active OAM + remote loopback support.
         */
        .oam_configuration =
            OAM_CONFIG_ACTIVE |
            OAM_CONFIG_LOOPBACK,

        /*
         * Maximum OAMPDU size.
         */
        .oampdu_configuration = htons(1518),

        .oui = { 0x00, 0x00, 0x00 },
        .vendor_specific = { 0x00, 0x00, 0x00, 0x00 },
    };

    return tlv;
}


/*
 * Send an Information OAMPDU containing only our Local TLV.
 *
 * This is what we send while waiting for Juniper's Local TLV.
 */
static bool send_local_information(uint16_t flags)
{
    oam_information_pdu_t pdu = {
        .hdr = {
            .subtype = OAM_SUBTYPE,
            .flags = htons(flags),
            .code = OAM_CODE_INFORMATION,
        },
        .local = make_local_info(),
    };

    ESP_LOGI(TAG, "Sending OAM Information (local)");

    return rfc2544_engine_send_raw(
        OAM_ETHERTYPE,
        OAM_SLOW_PROTOCOLS_MAC,
        &pdu,
        sizeof(oam_pdu_hdr_t) + sizeof(oam_information_tlv_t));
}


/*
 * Send Information with both Local and Remote TLVs.
 *
 * The Remote TLV is Juniper's previously received Local TLV,
 * copied exactly except for the Information Type field.
 */
static bool send_local_remote_information(uint16_t flags)
{
    oam_information_pdu_t pdu = {
        .hdr = {
            .subtype = OAM_SUBTYPE,
            .flags = htons(flags),
            .code = OAM_CODE_INFORMATION,
        },

        .local = make_local_info(),

        .remote = s_peer_local,
    };

    pdu.remote.type = OAM_INFO_TLV_REMOTE;

    ESP_LOGI(TAG, "Sending OAM Information (local + remote)");

    return rfc2544_engine_send_raw(
        OAM_ETHERTYPE,
        OAM_SLOW_PROTOCOLS_MAC,
        &pdu,
        sizeof(pdu));
}


/*
 * Receive an OAM frame.
 *
 * We deliberately only understand Information OAMPDUs here.
 * No Event/Variable/Organization-specific parser is needed.
 */
bool rfc2544_oam_handle_rx(
    const uint8_t *frame,
    size_t len)
{
    if (frame == NULL || len < OAM_INFO_MIN_LEN) {
        return false;
    }

    /*
     * EtherType must be Slow Protocols / OAM.
     */
    uint16_t ethertype =
        ((uint16_t)frame[12] << 8) |
        frame[13];

    if (ethertype != OAM_ETHERTYPE) {
        return false;
    }

    const uint8_t *oam = frame + ETH_HEADER_LEN;

    if (oam[0] != OAM_SUBTYPE) {
        return false;
    }

    /*
     * Code is:
     *
     *   subtype = byte 0
     *   flags   = bytes 1..2
     *   code    = byte 3
     */
    if (oam[3] != OAM_CODE_INFORMATION) {
        return false;
    }

    const uint8_t *tlv = oam + OAM_HEADER_LEN;

    /*
     * The first TLV in a normal Information OAMPDU is the
     * Local Information TLV.
     */
    if (tlv[0] != OAM_INFO_TLV_LOCAL) {
        ESP_LOGW(TAG, "OAM Information PDU has no Local Information TLV");
        return false;
    }

    if (tlv[1] != OAM_INFO_TLV_LENGTH) {
        ESP_LOGW(TAG, "Invalid OAM Information TLV length: %u", tlv[1]);
        return false;
    }

    memcpy(&s_peer_local, tlv, sizeof(s_peer_local));

    /*
     * Save the peer MAC from the Ethernet source address.
     */
    memcpy(s_peer_mac, frame + 6, sizeof(s_peer_mac));

    s_peer_info_valid = true;

    ESP_LOGI(
        TAG,
        "Learned OAM peer %02x:%02x:%02x:%02x:%02x:%02x",
        s_peer_mac[0],
        s_peer_mac[1],
        s_peer_mac[2],
        s_peer_mac[3],
        s_peer_mac[4],
        s_peer_mac[5]);

    ESP_LOGI(
        TAG,
        "Peer OAM config=0x%02x revision=%u",
        s_peer_local.oam_configuration,
        ntohs(s_peer_local.revision));

    return true;
}


/*
 * Minimal discovery + remote loopback trigger.
 *
 * We don't implement the entire IEEE discovery state machine.
 * We perform the minimum exchange required to establish peer
 * information before issuing Loopback Control.
 */
bool rfc2544_oam_trigger_remote_loopback(void)
{
    s_peer_info_valid = false;

    /*
     * Start discovery by advertising our Local Information.
     *
     * Local Evaluating is appropriate while we are evaluating
     * the remote OAM state.
     */
    if (!send_local_information(OAM_FLAG_LOCAL_EVALUATING)) {
        ESP_LOGW(TAG, "Failed to send initial OAM Information");
        return false;
    }

    /*
     * Juniper normally sends Information PDUs periodically.
     *
     * Wait for one rather than trying to manufacture its
     * Remote Information TLV ourselves.
     */
    const TickType_t timeout =
        pdMS_TO_TICKS(3000);

    const TickType_t start = xTaskGetTickCount();

    while (!s_peer_info_valid) {
        if ((xTaskGetTickCount() - start) >= timeout) {
            ESP_LOGW(TAG, "Timed out waiting for peer OAM Information");
            return false;
        }

        vTaskDelay(pdMS_TO_TICKS(50));
    }

    /*
     * We now know the peer's Local Information.
     *
     * Send it back as our Remote Information TLV.
     */
    if (!send_local_remote_information(
            OAM_FLAG_LOCAL_EVALUATING)) {
        ESP_LOGW(TAG, "Failed to send OAM Local+Remote Information");
        return false;
    }

    /*
     * Give Juniper a little time to process the Remote Information
     * and advance its discovery state.
     */
    vTaskDelay(pdMS_TO_TICKS(200));

    /*
     * Now advertise Local Stable.
     *
     * The peer has seen our Local Information and we have seen
     * its Local Information.
     */
    if (!send_local_remote_information(
            OAM_FLAG_LOCAL_STABLE |
            OAM_FLAG_REMOTE_STABLE)) {
        ESP_LOGW(TAG, "Failed to send OAM stable Information");
        return false;
    }

    vTaskDelay(pdMS_TO_TICKS(200));

    /*
     * Finally request remote loopback.
     */
    oam_loopback_pdu_t loopback = {
        .hdr = {
            .subtype = OAM_SUBTYPE,
            .flags = htons(
                OAM_FLAG_LOCAL_STABLE |
                OAM_FLAG_REMOTE_STABLE),
            .code = OAM_CODE_LOOPBACK,
        },
        .command = OAM_LOOPBACK_ENABLE,
    };

    ESP_LOGI(TAG, "Sending OAM Loopback Control (Enable)");

    return rfc2544_engine_send_raw(
        OAM_ETHERTYPE,
        OAM_SLOW_PROTOCOLS_MAC,
        &loopback,
        sizeof(loopback));
}