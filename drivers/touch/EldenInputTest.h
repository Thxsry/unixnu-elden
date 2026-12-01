// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include <string.h>

enum class EldenInputKind { Tap, Swipe, Key, Hold };

struct EldenInputRequest {
    EldenInputKind kind;
    uint16_t x1, y1, x2, y2;
    uint16_t holdMs;
    uint8_t keyMask;
    uint8_t sampleMs;
    bool paced120;
};

inline bool eldenInputCoordinate(const char *&cursor, uint16_t &result) {
    if (*cursor++ != ' ' || *cursor < '0' || *cursor > '9') return false;
    unsigned value = 0;
    do {
        value = value * 10 + (*cursor++ - '0');
        if (value > 32767) return false;
    } while (*cursor >= '0' && *cursor <= '9');
    result = static_cast<uint16_t>(value);
    return true;
}

inline bool eldenInputParse(const char *cursor, EldenInputRequest &out) {
    EldenInputRequest request{};
    if (strncmp(cursor, "key ", 4) == 0) {
        const char *keys[] = {"home", "power", "volup", "voldown"};
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            if (strcmp(cursor + 4, keys[i]) != 0) continue;
            request.kind = EldenInputKind::Key;
            request.keyMask = static_cast<uint8_t>(1u << i);
            out = request;
            return true;
        }
        return false;
    }
    if (strncmp(cursor, "tap ", 4) == 0) {
        request.kind = EldenInputKind::Tap;
        cursor += 3;
    } else if (strncmp(cursor, "swipe ", 6) == 0) {
        request.kind = EldenInputKind::Swipe;
        cursor += 5;
    } else if (strncmp(cursor, "hold ", 5) == 0) {
        request.kind = EldenInputKind::Hold;
        cursor += 4;
    } else {
        return false;
    }
    if (!eldenInputCoordinate(cursor, request.x1) || !eldenInputCoordinate(cursor, request.y1)) return false;
    if (request.kind == EldenInputKind::Hold) {
        uint16_t ms = 1000;
        if (*cursor && (!eldenInputCoordinate(cursor, ms) || ms < 50 || ms > 5000)) return false;
        request.holdMs = ms;
    } else if (request.kind == EldenInputKind::Swipe) {
        if (!eldenInputCoordinate(cursor, request.x2) || !eldenInputCoordinate(cursor, request.y2)) return false;
        uint16_t rate = 16;
        if (*cursor && (!eldenInputCoordinate(cursor, rate) || (rate != 8 && rate != 16 && rate != 120))) return false;
        request.paced120 = rate == 120;
        if (!request.paced120)
            request.sampleMs = static_cast<uint8_t>(rate);
    }
    if (*cursor) return false;
    out = request;
    return true;
}
