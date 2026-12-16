#include "announce.h"
#include <string.h>

static int candidate_cmp(const announce_candidate_t *a, const announce_candidate_t *b)
{
    if (a->p1 != b->p1) return a->p1 < b->p1 ? -1 : 1;
    if (a->cls != b->cls) return a->cls < b->cls ? -1 : 1;
    if (a->accuracy != b->accuracy) return a->accuracy < b->accuracy ? -1 : 1;
    if (a->variance != b->variance) return a->variance < b->variance ? -1 : 1;
    if (a->p2 != b->p2) return a->p2 < b->p2 ? -1 : 1;
    int c = memcmp(a->gm, b->gm, 8);
    if (c) return c;
    if (a->steps != b->steps) return a->steps < b->steps ? -1 : 1;
    return memcmp(a->source, b->source, 10);
}

announce_candidate_t select_announce(announce_candidate_t *table, announce_candidate_t incoming)
{
    int slot = -1, oldest = 0;
    for (int i = 0; i < ANNOUNCE_CAPACITY; ++i) {
        announce_candidate_t *entry = &table[i];
        if (entry->used && incoming.seen_us - entry->seen_us > 5000000) entry->used = false;
        if (entry->used && entry->domain == incoming.domain &&
            !memcmp(entry->source, incoming.source, sizeof(entry->source)))
            slot = i;
        if (!entry->used && slot < 0) slot = i;
        if (entry->seen_us < table[oldest].seen_us) oldest = i;
    }
    if (slot < 0) slot = oldest;
    table[slot] = incoming;
    int best = slot;
    for (int i = 0; i < ANNOUNCE_CAPACITY; ++i) {
        if (table[i].used && table[i].domain == incoming.domain && candidate_cmp(&table[i], &table[best]) < 0)
            best = i;
    }
    return table[best];
}
