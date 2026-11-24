#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

namespace p2p::video {

// Splits the controller's video budget between the camera and the screen
// while both send. The screen's share is fixed (it never waits for budget
// when its picture changes, and its rung does not sag while it idles); what
// an idle screen leaves unused is lent to the camera:
//  * busy screen (or only just started): camera gets 1 - screenShare;
//  * idle screen: camera gets 1 - reserve - lendHeadroom, the reserve
//    covering the idle screen's repeats and small changes.
// The video budget is the controller's target minus audio, and video
// leaves as unpaced line-rate bursts unless the controller saw congestion
// recently; audio is never paced and queues behind those bursts at the
// bottleneck. The static camera share kept its bursts small, so lending
// costs audio delay variation (a jitter-buffer step, late packets) unless
// the lent camera is paced: lending() says when the caller should pace, and
// lendHeadroom is never lent, so camera + reserve stays short of the
// target.
// The screen counts as busy for |quietUs| after any frame that would take
// the reserve more than |burstUs| to carry, or while its rate over the last
// second (x |headroom|) exceeds the reserve. Asymmetric: the camera gives
// the budget back on its next frame after a change, and borrows it again
// only after a quiet spell (then its rate ladder's 2 s up-step hysteresis).
// Thread-safe; times are the caller's clock in microseconds.
class ShareAllocator {
public:
    enum class Stream { Camera, Screen };
    struct Config {
        double screenShare = 0.65;  // of the video budget while both send and the screen is busy
        double reserve = 0.15;      // kept for an idle screen
        double lendHeadroom = 0.10; // never lent: margin for bursts, packet overhead, audio jitter
        double headroom = 1.3;      // on the idle screen's measured rate
        int64_t burstUs = 50'000;   // a frame larger than the reserve carries in this wakes the screen
        int64_t quietUs = 3'000'000; // idle this long before lending
        int64_t rateWindowUs = 1'000'000;
    };

    ShareAllocator() = default;
    explicit ShareAllocator(Config c) : cfg_(c) {}

    // Which streams send now. A screen that (re)starts counts as busy.
    void setSending(bool camera, bool screen, int64_t nowUs);
    // |bytes| of one encoded frame; |videoBps| the video budget it was sized for.
    void onSent(Stream s, size_t bytes, double videoBps, int64_t nowUs);
    // Share of the video budget |s| may use now.
    double share(Stream s, int64_t nowUs);
    // The camera is using a lent budget: pace video, or its bigger frames
    // burst into the bottleneck ahead of audio.
    bool lending(int64_t nowUs) const;

private:
    bool screenIdle(int64_t nowUs) const;

    Config cfg_;
    mutable std::mutex m_;
    bool camera_ = false, screen_ = false;
    int64_t busyUntilUs_ = 0;
    struct Sent { int64_t at; size_t bytes; };
    std::deque<Sent> screenSent_; // the last rateWindowUs
    size_t windowBytes_ = 0;
};

} // namespace p2p::video
