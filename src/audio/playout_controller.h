#pragma once

#include <array>
#include <cstdint>

namespace p2p::audio {

// Playout-side slack the jitter buffer's arrival-based estimate cannot see.
// The jitter target assumes frames are pulled on a steady 10 ms clock in
// step with arrivals; real device callbacks are not:
// - Callback sizes other than one frame (512 on CoreAudio, 441 at 44.1 kHz)
//   or a non-unity ratio leave a decoded remainder that walks through a
//   whole frame, so the buffered level seen per callback swings by up to a
//   frame around its mean.
// - Callbacks woken early or late pull frames before/after they are due.
// The controller steers the mean level, so the aim needs the low tail of
// both on top: (mean - p5) of the decoded remainder at callback start, plus
// p95 of how early a callback runs against its own device clock. Both are 0
// for steady 480-frame callbacks at ratio 1.0 (no margin then).
class DemandMargin {
public:
    static constexpr int kWindow = 200; // callbacks (~2 s at 10 ms)

    explicit DemandMargin(int sampleRate = 48000) : rate_(sampleRate) {}

    // Once per device callback, before pulling: |nowUs| on entry, |frames|
    // it asks for, |decodedSamples| already decoded and not yet played.
    void observe(int64_t nowUs, int frames, double decodedSamples);
    double samples() const { return margin_; }

private:
    static double lowTail(const std::array<float, kWindow>& v, int n); // mean - p5

    int rate_;
    std::array<float, kWindow> leftover_{}, early_{};
    int n_ = 0, pos_ = 0;
    int64_t lastUs_ = 0;
    int64_t played_ = 0;      // device samples since |startUs_|
    int64_t startUs_ = 0;
    double meanDevUs_ = 0;    // callback time against the device clock (EMA)
    double margin_ = 0;
};

// Playout speed control: steers buffered audio (jitter buffer + decoded
// backlog) towards the jitter-buffer target.
//
// - A proportional controller on a ~200 ms smoothed level absorbs
//   sound-card clock drift (hundreds of ppm) through the resampler,
//   clamped to +-2 %.
// - Within a dead band around the target the ratio is exactly 1.0, so the
//   resampler passes audio through untouched (no interpolation low-pass) in
//   steady state. Hysteresis: enter below enterBand, leave above exitBand.
// - Well above the target (a burst after a stall) it asks for pitch-
//   synchronous accelerate cuts, which drain tens of ms per 100 ms instead
//   of the resampler's 20 ms/s, until close to the target again.
class PlayoutController {
public:
    struct Config {
        int sampleRate = 48000;
        double smoothing = 0.05;       // EMA weight per update (one per device callback)
        double gainPerS = 0.5;         // ratio change per second of level error
        double maxCorrection = 0.02;
        double enterBandSamples = 12;  // 0.25 ms
        double exitBandSamples = 48;   // 1 ms
        // Accelerate from this far over target until back within the stop
        // level. High enough that the +10 ms a lost frame's underrun hold
        // adds is left to the resampler: cutting it as well only makes the
        // next loss underrun again.
        double accelerateStartSamples = 960; // 20 ms
        double accelerateStopSamples = 96;   // 2 ms
    };

    struct Decision {
        double ratio = 1.0;
        int accelerate = 0; // samples worth cutting now (0: none)
    };

    PlayoutController() : PlayoutController(Config{}) {}
    explicit PlayoutController(Config cfg) : cfg_(cfg) {}

    // |bufferedSamples| now, |desiredSamples| the level to aim for.
    Decision update(double bufferedSamples, double desiredSamples);
    // Audio removed outside the resampler (accelerate): the smoothed level
    // must not stay above what is actually left.
    void removed(double samples);

    double smoothed() const { return smoothed_; }

private:
    Config cfg_;
    double smoothed_ = 0;
    double last_ = 0;
    bool unity_ = false;
    bool accelerating_ = false;
};

} // namespace p2p::audio
