// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include "EldenRtcResources.h"

namespace elden_rtc {

constexpr unsigned ObserverStride = 0x20;
constexpr uint32_t EarliestUtc = 1577836800; // 2020-01-01

struct ObserverRoute {
    uint32_t version, features;
    unsigned matches, applicationOwned;
};

template <class Bus>
int observerChannel(Bus &bus, unsigned ppid, ObserverRoute *route = nullptr)
{
    const uint32_t version = bus.core(0);
    const uint32_t features = bus.core(4);
    const unsigned count = features & 0x7ff;
    if (route) *route = {version, features, 0, 0};
    if ((version >> 28) != 7 || !count || count > 1024) return -1;
    int first = -1, owner = -1;
    unsigned matches = 0, applicationOwned = 0;
    for (unsigned apid = 0; apid < count; ++apid) {
        const uint32_t row = bus.core(0x2000 + apid * 4);
        if (!row || ((row >> 8) & 0xfff) != ppid) continue;
        if (first < 0) first = static_cast<int>(apid);
        ++matches;
        if (!(bus.owner(apid * 4) & 7)) {
            owner = static_cast<int>(apid);
            ++applicationOwned;
        }
    }
    if (route) {
        route->matches = matches;
        route->applicationOwned = applicationOwned;
    }
    // The v7 arbiter can map several write channels to the same peripheral.
    // For observer reads, use the first match if EE0 has no mapping, as Linux
    // does. This never grants access to the write channel.
    if (applicationOwned == 1) return owner;
    return applicationOwned == 0 ? first : -1;
}

template <class Observer>
bool read(Observer &observer, unsigned channel, unsigned reg, unsigned bytes, uint32_t &value)
{
    if (channel >= 1024 || !bytes || bytes > 4 || reg > 256 - bytes) return false;
    constexpr uint32_t ExtendedRead = 1U << 27, Done = 1, Errors = 0x0e;
    const unsigned offset = channel * ObserverStride;
    observer.command(offset, ExtendedRead | (reg << 4) | (bytes - 1));
    for (unsigned i = 0; i < 1000; ++i) {
        const uint32_t status = observer.load(offset + 8);
        if (status & Done) {
            if (status & Errors) return false;
            const uint32_t raw = observer.load(offset + 0x18);
            value = bytes == 4 ? raw : raw & ((1U << (bytes * 8)) - 1U);
            return true;
        }
        observer.delay();
    }
    return false;
}

struct CalendarSample {
    uint32_t counter, offset;
};

template <class Observer>
bool calendarSample(Observer &observer, unsigned rtc, int sdam, CalendarSample &sample)
{
    uint32_t control;
    if (!read(observer, rtc, ELDEN_RTC_CTRL, 1, control) || !(control & 0x80)) return false;
    uint32_t offset = 0;
    if (sdam >= 0 && !read(observer, static_cast<unsigned>(sdam), ELDEN_RTC_SDAM_OFFSET, 4, offset)) return false;

    // Check the low byte after the counter read so a carry cannot leave a torn value.
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t counter, low;
        if (!read(observer, rtc, ELDEN_RTC_COUNTER, 4, counter) ||
            !read(observer, rtc, ELDEN_RTC_COUNTER, 1, low)) return false;
        if (low < (counter & 0xff)) continue;
        sample = {counter, offset};
        return true;
    }
    return false;
}

template <class Observer>
bool utc(Observer &observer, unsigned rtc, int sdam, uint32_t &seconds)
{
    CalendarSample sample{};
    if (!calendarSample(observer, rtc, sdam, sample)) return false;
    uint64_t utc = uint64_t(sample.counter) + sample.offset;
    if (utc < EarliestUtc || utc > UINT32_MAX) return false;
    seconds = static_cast<uint32_t>(utc);
    return true;
}

} // namespace elden_rtc
