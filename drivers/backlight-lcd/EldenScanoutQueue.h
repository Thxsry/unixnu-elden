// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The 24B156 board's native_adreno_fences and display IRQ hook both expose
// untagged RB0 fence sequences. NativeAdrenoSeqAtOrAfter in NativeAdrenoRing.h
// orders these modulo 2^31, not 2^32 (bit 31 is reserved for the RB1 tag).
// Other display backends retain their existing full-width fence comparison.
static inline bool eldenDisplayFenceAtOrAfter(uint32_t completed,uint32_t target)
{
#if defined(NATIVE_LEGACY_A830_RB0_SEQ31) && NATIVE_LEGACY_A830_RB0_SEQ31
    return static_cast<int32_t>((completed-target)<<1)>=0;
#else
    return static_cast<int32_t>(completed-target)>=0;
#endif
}

// Serialized on the display work loop. A DPU submission changes the programmed
// slot immediately. The previous slot remains owned until paired completed
// frame evidence passes its release boundary.
class EldenScanoutQueue {
public:
    enum class State : uint8_t { Free, Front, Drawing, Ready, Retiring, Quarantined };
    struct Ticket {
        uint64_t id = 0;
        unsigned slot = 0;
        explicit operator bool() const { return id != 0; }
    };

    static constexpr unsigned kMaxSlots = 3;

    bool start(unsigned slots)
    {
        if (count_ || slots < 2 || slots > kMaxSlots)
            return false;
        count_ = slots;
        slots_[0].state = State::Front;
        return true;
    }

    unsigned front() const { return front_; }
    Ticket ready() const { return ready_; }

    Ticket reserve()
    {
        if (drawing_)
            return {};
        for (unsigned i = 0; i < count_; ++i) {
            if (slots_[i].state == State::Free) {
                ++next_;
                if (!next_)
                    ++next_;
                slots_[i] = {State::Drawing, next_, 0};
                drawing_ = {next_, i};
                return drawing_;
            }
        }
        return {};
    }

    Ticket drawing() const { return drawing_; }

    bool complete(Ticket ticket, bool written, bool mayStillWrite, Ticket &discarded)
    {
        if (!ticket || !drawing_ || ticket.id != drawing_.id || ticket.slot != drawing_.slot)
            return false;
        drawing_ = {};
        discarded = {};
        if (!written || mayStillWrite) {
            slots_[ticket.slot] = {mayStillWrite ? State::Quarantined : State::Free, ticket.id, 0};
            return true;
        }
        if (ready_) {
            discarded = ready_;
            slots_[ready_.slot] = {};
        }
        slots_[ticket.slot].state = State::Ready;
        ready_ = ticket;
        return true;
    }

    // lag 2 (R162): the paired signatures still showed the old image in
    // sample N+1 and the first completed destination frame at N+2. lag 1: the
    // flush applies at the fetch that ends frame N, so frame N+1 no longer
    // reads the old slot once CTL0 FLUSH reads clear.
    void submitted(uint32_t frame, unsigned lag = 2)
    {
        slots_[front_].state = State::Retiring;
        slots_[front_].releaseFrame = frame + lag;
        front_ = ready_.slot;
        slots_[front_].state = State::Front;
        ready_ = {};
    }

    // Call only after reading both link counters and verifying the controller.
    Ticket release(unsigned slot, uint32_t pairedFrame)
    {
        Slot &buffer = slots_[slot];
        if (buffer.state != State::Retiring || int32_t(pairedFrame - buffer.releaseFrame) < 0)
            return {};
        // Slot zero begins on screen with no GPU draw ticket. Its first release
        // is still a real release; it is identified in the report by slot zero.
        const Ticket old{buffer.id ? buffer.id : UINT64_MAX, slot};
        buffer = {};
        return old;
    }

    bool nextReleaseFrame(uint32_t current, uint32_t &frame) const
    {
        bool found = false;
        for (unsigned i = 0; i < count_; ++i) {
            const Slot &buffer = slots_[i];
            if (buffer.state == State::Retiring &&
                (!found || int32_t(buffer.releaseFrame - current) < int32_t(frame - current))) {
                frame = buffer.releaseFrame;
                found = true;
            }
        }
        return found;
    }

private:
    struct Slot { State state; uint64_t id; uint32_t releaseFrame; };
    Slot slots_[kMaxSlots]{};
    Ticket drawing_{}, ready_{};
    uint64_t next_ = 0;
    unsigned count_ = 0, front_ = 0;
};
