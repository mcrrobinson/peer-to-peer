#pragma once

namespace p2p::audio {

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
