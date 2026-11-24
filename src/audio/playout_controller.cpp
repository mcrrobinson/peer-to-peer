#include "audio/playout_controller.h"

#include <algorithm>
#include <cmath>

namespace p2p::audio {

PlayoutController::Decision PlayoutController::update(double bufferedSamples, double desiredSamples)
{
    last_ = bufferedSamples;
    smoothed_ += cfg_.smoothing * (bufferedSamples - smoothed_);
    const double err = smoothed_ - desiredSamples;

    if (unity_) {
        if (std::abs(err) > cfg_.exitBandSamples) unity_ = false;
    } else if (std::abs(err) < cfg_.enterBandSamples) {
        unity_ = true;
    }

    Decision d;
    d.ratio = unity_ ? 1.0
                     : std::clamp(1.0 + cfg_.gainPerS * err / cfg_.sampleRate, 1.0 - cfg_.maxCorrection,
                                  1.0 + cfg_.maxCorrection);
    // Start only when both the smoothed and the instantaneous level are well
    // over: a single early packet is not a backlog, nor is a smoothed level
    // that a late packet is about to pull down. Once started, drain on the
    // instantaneous level (the smoothed one lags a burst by ~200 ms).
    const double now = bufferedSamples - desiredSamples;
    if (std::min(err, now) > cfg_.accelerateStartSamples) accelerating_ = true;
    const double drain = now - cfg_.accelerateStopSamples;
    if (accelerating_ && drain <= 0) accelerating_ = false;
    if (accelerating_) d.accelerate = int(drain);
    return d;
}

void PlayoutController::removed(double samples)
{
    last_ -= samples;
    smoothed_ = std::min(smoothed_, last_);
}

} // namespace p2p::audio
