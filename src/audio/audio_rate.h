#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace p2p::audio {

// Picks the Opus bitrate from the congestion controller's target rate.
//
// Audio comes first: it may use whatever the target leaves after the
// minimum rates of the video streams that are sending, less its own
// per-packet overhead (headers cost ~50 kbps at 100 packets/s, more than
// the speech itself). The bitrate moves between minBps and maxBps in fixed
// steps: down at once, up one step after the allowance has stayed higher
// for upHoldUs, so a noisy target doesn't make the encoder flap.
//
// With video at its floor rung this is what keeps audio from overflowing a
// slow link; on any normal link the allowance is far above maxBps and the
// bitrate stays at the maximum.
//
// Low-rate regime: when 10 ms frames would leave speech longFrameBps or
// less, it switches to 20 ms frames, which halve the packet rate and so the
// header cost, and runs at up to longFrameBps (better speech on less wire
// rate, for +10 ms of latency). It returns to 10 ms frames once the 10 ms
// allowance has stayed at shortFrameBps or more for upHoldUs. Not thread-safe.
class AudioRateController {
public:
    struct Config {
        int minBps = 12'000;
        int maxBps = 48'000;
        int64_t overheadBps = 0;        // per-packet headers on the wire at 10 ms frames, in bps
        int64_t upHoldUs = 2'000'000;
        bool longFrames = true;         // allow 20 ms frames at low rates
        int longFrameBps = 24'000;      // 20 ms frames at or below this (and capped to it)
        int shortFrameBps = 40'000;     // back to 10 ms frames when they'd get this
    };

    explicit AudioRateController(Config cfg) : cfg_(cfg)
    {
        cfg_.minBps = std::min(cfg_.minBps, cfg_.maxBps);
        current_ = cfg_.maxBps;
    }

    int bitrate() const { return current_; }
    int frameMs() const { return frameMs_; }

    // |targetBps|: congestion controller target (all streams, with headers).
    // |reservedBps|: what the sending video streams need at minimum.
    // Returns true when bitrate() or frameMs() changed.
    bool update(int64_t targetBps, int64_t reservedBps, int64_t nowUs)
    {
        const int64_t base = targetBps - reservedBps;
        const int desired10 = stepAtMost(base - cfg_.overheadBps);
        if (frameMs_ == 10 && cfg_.longFrames && desired10 <= cfg_.longFrameBps && desired10 < cfg_.maxBps) {
            frameMs_ = 20;
            current_ = longFrameBitrate(base);
            upSinceUs_ = shortSinceUs_ = -1;
            return true;
        }
        if (frameMs_ == 20) {
            if (desired10 < cfg_.shortFrameBps && desired10 < cfg_.maxBps) {
                shortSinceUs_ = -1;
            } else if (shortSinceUs_ < 0) {
                shortSinceUs_ = nowUs;
            } else if (nowUs - shortSinceUs_ >= cfg_.upHoldUs) {
                // Back to 10 ms at the same bitrate; it climbs from there.
                frameMs_ = 10;
                current_ = std::min(current_, desired10);
                upSinceUs_ = nowUs;
                shortSinceUs_ = -1;
                return true;
            }
        }
        const int desired = frameMs_ == 20 ? longFrameBitrate(base) : desired10;
        if (desired < current_) {
            current_ = desired;
            upSinceUs_ = -1;
            return true;
        }
        if (desired == current_) {
            upSinceUs_ = -1;
            return false;
        }
        if (upSinceUs_ < 0) upSinceUs_ = nowUs;
        if (nowUs - upSinceUs_ < cfg_.upHoldUs) return false;
        current_ = stepAbove(current_);
        upSinceUs_ = nowUs; // the next step up waits again
        return true;
    }

private:
    static constexpr std::array<int, 10> kSteps{12'000, 16'000, 20'000, 24'000, 32'000,
                                                40'000, 48'000, 64'000, 96'000, 128'000};

    // 20 ms frames: half the packets, so half the header cost; capped.
    int longFrameBitrate(int64_t base) const
    {
        const int cap = std::max(cfg_.minBps, std::min(cfg_.longFrameBps, cfg_.maxBps));
        return std::min(cap, stepAtMost(base - cfg_.overheadBps / 2));
    }

    // Largest step (or maxBps) within |bps|, never below minBps.
    int stepAtMost(int64_t bps) const
    {
        if (bps >= cfg_.maxBps) return cfg_.maxBps;
        int best = cfg_.minBps;
        for (int s : kSteps)
            if (s >= cfg_.minBps && s < cfg_.maxBps && s <= bps) best = s;
        return best;
    }

    int stepAbove(int bps) const
    {
        for (int s : kSteps)
            if (s > bps && s < cfg_.maxBps) return s;
        return cfg_.maxBps;
    }

    Config cfg_;
    int current_ = 0;
    int frameMs_ = 10;
    int64_t upSinceUs_ = -1;
    int64_t shortSinceUs_ = -1;
};

} // namespace p2p::audio
