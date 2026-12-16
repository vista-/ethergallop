#include "mtu_search.h"

#define PMTUD_MAX_PROBES 12U

bool discover_with_probe(probe_fn_t probe, void *ctx, uint16_t max_mtu, uint16_t *found_mtu)
{
    if (max_mtu < PMTUD_MIN_MTU) return false;
    uint16_t hint = 0;
    probe_result_t floor = probe(ctx, PMTUD_MIN_MTU, &hint);
    if (floor != PROBE_OK) return false;

    if (max_mtu == PMTUD_MIN_MTU) {
        *found_mtu = PMTUD_MIN_MTU;
        return true;
    }
    probe_result_t ceiling = probe(ctx, max_mtu, &hint);
    if (ceiling == PROBE_OK) {
        *found_mtu = max_mtu;
        return true;
    }
    if (ceiling != PROBE_TOO_BIG) return false; /* Silence is not evidence. */

    uint16_t low = PMTUD_MIN_MTU;
    uint16_t high = max_mtu; /* Exclusive failing bound established by this response. */
    if (hint >= PMTUD_MIN_MTU && hint < high) high = (uint16_t)(hint + 1);

    for (unsigned i = 0; i < PMTUD_MAX_PROBES && high > low + 1U; ++i) {
        uint16_t candidate = (uint16_t)(low + (high - low) / 2);
        hint = 0;
        probe_result_t r = probe(ctx, candidate, &hint);
        if (r == PROBE_OK) {
            low = candidate;
        } else if (r == PROBE_TOO_BIG) {
            high = candidate;
            if (hint >= PMTUD_MIN_MTU && hint < high) high = (uint16_t)(hint + 1);
        } else {
            return false;
        }
    }
    if (high != (uint16_t)(low + 1)) return false;
    *found_mtu = low;
    return true;
}
