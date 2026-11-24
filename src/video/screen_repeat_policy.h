#pragma once

// When a damage-driven screen source re-sends its last picture. A screen
// that stops changing sends nothing new, so whatever happened to the last
// change -- skipped by the sender (pacer backlog) or lost whole on the way
// (the receiver only notices a lost frame from a later one) -- would stay
// stale until the next repeat. Repeats come soon after a change (+50,
// +150, +400 ms: cheap, they code as near-empty P-frames, and each is a
// probe that exposes a tail loss), then once a second. A picture the
// consumer skipped is offered again every |skipRetryUs| until one is
// taken (the consumer says so from inside its callback). Pure logic on caller-supplied times (unit-tested in
// test_screen_repeat.cpp); not thread-safe.
#include <cstdint>
#include <utility>
#include <vector>

namespace p2p::video {

struct RepeatSchedule {
    std::vector<int64_t> afterChangeUs{50'000, 150'000, 400'000}; // ascending, from the last new picture
    int64_t idleUs = 1'000'000;  // then, from the last delivery
    // A skipped picture again after this; 0 = never (only on schedule).
    // Longer than a frame interval: while the screen keeps changing, the
    // next new picture comes first and the retry would only take its slot.
    int64_t skipRetryUs = 50'000;

    // The flat once-a-second repeat the sources used before.
    static RepeatSchedule flat() { return {{}, 1'000'000, 0}; }
};

class RepeatPolicy {
public:
    explicit RepeatPolicy(RepeatSchedule s = {}) : s_(std::move(s)) {}

    // A picture went to the consumer at |now|: a new one (|fresh|) or a
    // repeat. A repeat of a picture that was skipped counts as new: it is
    // the first time the consumer gets it.
    void delivered(int64_t now, bool fresh)
    {
        if (fresh || skipPending_) {
            lastChangeUs_ = now;
            step_ = 0;
        }
        skipPending_ = false;
        lastDeliveredUs_ = now;
        any_ = true;
        while (step_ < s_.afterChangeUs.size() && s_.afterChangeUs[step_] <= now - lastChangeUs_) ++step_;
    }
    // The consumer could not take what was just delivered (from inside
    // its callback, after delivered()).
    void skipped()
    {
        if (s_.skipRetryUs > 0) skipPending_ = true;
    }

    // When the next repeat is due (absolute, same clock); INT64_MAX before
    // the first picture.
    int64_t nextDueUs() const
    {
        if (!any_) return INT64_MAX;
        if (skipPending_) return lastDeliveredUs_ + s_.skipRetryUs;
        if (step_ < s_.afterChangeUs.size()) return lastChangeUs_ + s_.afterChangeUs[step_];
        return lastDeliveredUs_ + s_.idleUs;
    }
    bool due(int64_t now) const { return now >= nextDueUs(); }
    bool skipPending() const { return skipPending_; }

private:
    RepeatSchedule s_;
    int64_t lastChangeUs_ = 0, lastDeliveredUs_ = 0;
    size_t step_ = 0;
    bool skipPending_ = false;
    bool any_ = false;
};

} // namespace p2p::video
