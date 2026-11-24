#pragma once

#include "audio/drift_resampler.h"
#include "audio/jitter_buffer.h"
#include "audio/opus_codec.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

namespace p2p::audio {

// Receive-side playout: jitter buffer -> Opus (+DRED/LBRR/PLC) -> drift
// resampler, steered by the playout-rate controller. Time is passed in, so
// the same code runs on the device callback and on a virtual clock in tests
// (tests/test_playout_engine.cpp).
//
// insert() and stats() may be called from any thread; init() and pull()
// only from the playout (audio) thread.
class PlayoutEngine {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kFrameSamples = 480; // 10 ms

    struct Stats {
        JitterBuffer::Stats jb;
        int targetFrames = 0, levelFrames = 0;
        double jitterP95Ms = 0;
        uint64_t concealDred = 0, concealFec = 0, concealPlc = 0;
        double ratio = 1.0; // current playout rate correction
    };

    // Called on the pull() thread. |onDecoded|: a received frame was decoded
    // and starts playing at |playAtUs| (local clock, excl. device buffers).
    // |onBlock|: a decoded or concealed block, before it enters the resampler.
    std::function<void(const EncodedFrame&, int64_t playAtUs)> onDecoded;
    std::function<void(const JitterBuffer::Result&, int16_t* pcm, int n)> onBlock;

    explicit PlayoutEngine(JitterBuffer::Config jb = {});

    bool init();
    void insert(EncodedFrame f);
    // Fills |out| with |n| samples for playout at |nowUs|.
    void pull(int16_t* out, int n, int64_t nowUs);
    Stats stats() const;

private:
    void decodeOne(int64_t nowUs);
    double playoutRatio();

    mutable std::mutex jbMutex_;
    JitterBuffer jb_;

    OpusDecoderWrapper dec_;
    DriftResampler playout_;
    double smoothedBufferedSamples_ = 0;
    std::atomic<double> ratio_{1.0};
    std::atomic<uint64_t> concealDred_{0}, concealFec_{0}, concealPlc_{0};
};

} // namespace p2p::audio
