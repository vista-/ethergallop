#include "report.h"
#include <string.h>

bool report_request(const uint8_t *bytes, size_t size)
{
    return size == 2 && bytes[0] == REPORT_VERSION && bytes[1] < REPORT_COUNT;
}

size_t report_frame(uint8_t *frame, uint16_t mtu, report_section_t section,
                    uint32_t revision, const uint8_t *bytes, size_t total, size_t offset)
{
    if (mtu < 23 || !revision || section <= REPORT_ALL || section >= REPORT_COUNT ||
        !bytes || total > REPORT_MAX || offset >= total) return 0;
    size_t capacity = mtu - 3;
    if (capacity > REPORT_FRAME_MAX) capacity = REPORT_FRAME_MAX;
    size_t n = total - offset;
    if (n > capacity - REPORT_HEADER) n = capacity - REPORT_HEADER;
    frame[0] = REPORT_VERSION;
    frame[1] = section;
    for (unsigned i = 0; i < 4; ++i) frame[2 + i] = revision >> (8 * i);
    frame[6] = offset;
    frame[7] = offset >> 8;
    frame[8] = total;
    frame[9] = total >> 8;
    memcpy(frame + REPORT_HEADER, bytes + offset, n);
    return REPORT_HEADER + n;
}
