#include "audio/playout_engine.h"

#include <algorithm>
#include <cstring>

namespace p2p::audio {

PlayoutEngine::PlayoutEngine(JitterBuffer::Config jb) : jb_(jb) {}

bool PlayoutEngine::init()
{
    return dec_.init(kSampleRate, 1);
}

void PlayoutEngine::insert(EncodedFrame f)
{
    std::lock_guard lock(jbMutex_);
    jb_.insert(std::move(f));
}

void PlayoutEngine::pull(int16_t* out, int n, int64_t nowUs)
{
    const double ratio = playoutRatio();
    while (playout_.size() < playout_.required(n, ratio)) decodeOne(nowUs);
    playout_.pull(out, n, ratio);
}

void PlayoutEngine::decodeOne(int64_t nowUs)
{
    JitterBuffer::Result r;
    {
        std::lock_guard lock(jbMutex_);
        r = jb_.pull();
    }

    int16_t pcm[5760]; // up to 120 ms
    int n = 0;
    switch (r.action) {
    case JitterBuffer::Action::Silence:
        std::memset(pcm, 0, sizeof(int16_t) * kFrameSamples);
        n = kFrameSamples;
        break;
    case JitterBuffer::Action::Decode: {
        n = dec_.decode(r.frame.data.data(), int(r.frame.data.size()), pcm, 5760);
        if (n <= 0) n = dec_.plc(pcm, kFrameSamples);
        if (onDecoded) onDecoded(r.frame, nowUs + int64_t(playout_.buffered()) * 1'000'000 / kSampleRate);
        break;
    }
    case JitterBuffer::Action::Conceal: {
        OpusDecoderWrapper::Method m{};
        n = dec_.conceal(r.frame.data.data(), int(r.frame.data.size()), r.distance, pcm, kFrameSamples, &m);
        (m == OpusDecoderWrapper::Method::Dred ? concealDred_ : m == OpusDecoderWrapper::Method::Fec ? concealFec_
                                                                                                        : concealPlc_)
            .fetch_add(1, std::memory_order_relaxed);
        break;
    }
    case JitterBuffer::Action::Underrun:
        n = dec_.plc(pcm, kFrameSamples);
        break;
    }
    if (n <= 0) {
        std::memset(pcm, 0, sizeof(int16_t) * kFrameSamples);
        n = kFrameSamples;
    }

    if (onBlock) onBlock(r, pcm, n);
    playout_.push(pcm, n);
}

double PlayoutEngine::playoutRatio()
{
    // Steer playout speed so that buffered audio (jitter buffer + decoded
    // backlog) tracks the jitter-buffer target. A proportional controller on
    // a ~200 ms smoothed level absorbs sound-card clock drift (hundreds of
    // ppm) and drains bursts without audible frame drops. Clamped to +-2 %.
    int level = 0, target = 1;
    {
        std::lock_guard lock(jbMutex_);
        level = jb_.levelFrames();
        target = jb_.targetFrames();
    }
    const double buffered = double(level) * kFrameSamples + playout_.buffered();
    smoothedBufferedSamples_ += 0.05 * (buffered - smoothedBufferedSamples_);
    const double desired = double(target) * kFrameSamples + kFrameSamples / 2.0;
    const double ratio = std::clamp(1.0 + 0.5 * (smoothedBufferedSamples_ - desired) / kSampleRate, 0.98, 1.02);
    ratio_.store(ratio, std::memory_order_relaxed);
    return ratio;
}

PlayoutEngine::Stats PlayoutEngine::stats() const
{
    Stats s;
    {
        std::lock_guard lock(jbMutex_);
        s.jb = jb_.stats();
        s.targetFrames = jb_.targetFrames();
        s.levelFrames = jb_.levelFrames();
        s.jitterP95Ms = jb_.jitterP95Ms();
    }
    s.concealDred = concealDred_.load();
    s.concealFec = concealFec_.load();
    s.concealPlc = concealPlc_.load();
    s.ratio = ratio_.load();
    return s;
}

} // namespace p2p::audio
