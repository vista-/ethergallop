#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

enum {
    REPORT_VERSION = 3, REPORT_HEADER = 10, REPORT_MAX = 8192, REPORT_FRAME_MAX = 512,
};

typedef enum {
    REPORT_ALL = 0, REPORT_CONNECTION, REPORT_IDENTITY, REPORT_IPV4, REPORT_IPV6,
    REPORT_OPTIONS, REPORT_LLDP, REPORT_ROUTE, REPORT_PTP,
    REPORT_COUNT
} report_section_t;

bool report_request(const uint8_t *bytes, size_t size);
size_t report_frame(uint8_t *frame, uint16_t mtu, report_section_t section,
                    uint32_t revision, const uint8_t *bytes, size_t total, size_t offset);

// Called only by the report worker. Bytes valid until next call. Zero means failure.
size_t report_encode(report_section_t section, const char *name, const uint8_t **bytes);
