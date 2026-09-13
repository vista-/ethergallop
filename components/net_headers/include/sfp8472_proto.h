#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Two-wire I2C addresses per SFF-8472 -- fixed by the spec, not
// board-specific (unlike the GPIOs used to reach them).
#define SFP_I2C_ADDR_ID  0x50 // "A0h": serial ID / base info page
#define SFP_I2C_ADDR_DOM 0x51 // "A2h": diagnostic monitoring page

#define SFP_IDENTIFIER_SFP 0x03 // SFF-8024 Table 4-1: SFP/SFP+/SFP28

/* Byte 92 (Diagnostic Monitoring Type) bit masks, SFF-8472 Table 8-6 */
#define SFP_DIAG_MON_DDM_IMPLEMENTED 0x40
#define SFP_DIAG_MON_INTERNALLY_CAL  0x20
#define SFP_DIAG_MON_EXTERNALLY_CAL  0x10
#define SFP_DIAG_MON_RX_POWER_AVG    0x08
#define SFP_DIAG_MON_ADDR_CHANGE_REQ 0x04

/* SFF-8472 Table 3-1/3-2/8-4: first 96 bytes of the A0h page --
 * identification, vendor strings, and the diagnostic-monitoring
 * capability byte. Bytes 96-255 (vendor-specific/reserved) aren't
 * modeled since nothing here reads them. */
typedef struct {
    uint8_t identifier;          // 0  -- SFF-8024 Table 4-1
    uint8_t ext_identifier;      // 1
    uint8_t connector;           // 2  -- SFF-8024 Table 4-3
    uint8_t transceiver[8];      // 3-10  -- compliance codes, SFF-8472 Table 5-3
    uint8_t encoding;            // 11
    uint8_t br_nominal;          // 12 -- nominal bit rate, 100 Mbit/s units (0xFF -> see byte 66)
    uint8_t rate_identifier;     // 13
    uint8_t length_smf_km;       // 14 -- single-mode fiber, km units
    uint8_t length_smf_100m;     // 15 -- single-mode fiber, 100m units
    uint8_t length_om2_10m;      // 16 -- OM2 (50um), 10m units
    uint8_t length_om1_10m;      // 17 -- OM1 (62.5um), 10m units
    uint8_t length_copper_1m;    // 18 -- copper/DAC/active cable, 1m units
    uint8_t length_om3_10m;      // 19 -- OM3 (50um), 10m units
    char vendor_name[16];        // 20-35 -- ASCII, space-padded, not NUL-terminated on the wire
    uint8_t transceiver_ext;     // 36
    uint8_t vendor_oui[3];       // 37-39
    char vendor_pn[16];          // 40-55
    char vendor_rev[4];          // 56-59
    uint8_t wavelength_or_cc[2]; // 60-61 -- wavelength (nm, optical) or cable compliance (copper)
    uint8_t reserved62;          // 62
    uint8_t cc_base;             // 63 -- checksum of bytes 0-62
    uint8_t options[2];          // 64-65
    uint8_t br_max;              // 66
    uint8_t br_min;              // 67
    char vendor_sn[16];          // 68-83
    char date_code[8];           // 84-91
    uint8_t diag_monitoring_type; // 92 -- SFP_DIAG_MON_* masks above
    uint8_t enhanced_options;    // 93
    uint8_t sff8472_compliance;  // 94
    uint8_t cc_ext;              // 95
} __attribute__((packed)) sfp_id_t;

/* SFF-8472 Table 9-11: real-time diagnostics, A2h page offsets
 * 96-113. All multi-byte fields are big-endian on the wire, same
 * convention as every other protocol struct in this component --
 * apply ntohs() at the point of use, don't read members raw. */
typedef struct {
    int16_t temperature;   // 96-97,   1/256 degC
    uint16_t vcc;           // 98-99,   100uV units
    uint16_t tx_bias;       // 100-101, 2uA units
    uint16_t tx_power;      // 102-103, 0.1uW units (internally-calibrated assumption -- see caveat in sfp_dom.c)
    uint16_t rx_power;      // 104-105, 0.1uW units (ditto)
    uint8_t reserved_106_109[4];
    uint8_t status_control;    // 110
    uint8_t reserved_111;
    uint16_t alarm_warn_flags; // 112-113 -- condensed; see SFF-8472 Table 9-12 for the full bit layout
} __attribute__((packed)) sfp_dom_realtime_t;

#ifdef __cplusplus
}
#endif
