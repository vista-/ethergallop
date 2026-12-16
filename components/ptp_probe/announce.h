#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    bool used;
    uint8_t source[10], gm[8], p1, cls, accuracy, p2, flags, domain;
    uint16_t variance, steps;
    int16_t utc;
    int64_t seen_us;
} announce_candidate_t;

enum { ANNOUNCE_CAPACITY = 4 };
announce_candidate_t select_announce(announce_candidate_t *table, announce_candidate_t incoming);
