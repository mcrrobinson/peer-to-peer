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

void DemandMargin::observe(int64_t nowUs, int frames, double decodedSamples)
{
    // A gap of more than 100 ms (device restart, stall) breaks the clock.
    if (lastUs_ == 0 || nowUs - lastUs_ > 100'000 || nowUs < lastUs_) {
        startUs_ = nowUs;
        played_ = 0;
        meanDevUs_ = 0;
    }
    lastUs_ = nowUs;
    const double devUs = double(nowUs - startUs_) - double(played_) * 1e6 / rate_;
    played_ += frames;
    // Slow EMA: follows the device/system clock drift (ppm), not the jitter.
    meanDevUs_ += 0.01 * (devUs - meanDevUs_);

    leftover_[size_t(pos_)] = float(decodedSamples);
    early_[size_t(pos_)] = float(meanDevUs_ - devUs);
    pos_ = (pos_ + 1) % kWindow;
    if (n_ < kWindow) ++n_;
    if (n_ < 20) return;
    // Recomputed every 10 callbacks (two 200-element selections).
    if (pos_ % 10 != 0) return;

    std::array<float, kWindow> e = early_;
    const int k = n_ * 95 / 100;
    std::nth_element(e.begin(), e.begin() + k, e.begin() + n_);
    const double earlyUs = std::max(0.0f, e[size_t(k)]);
    margin_ = lowTail(leftover_, n_) + earlyUs * rate_ / 1e6;
}

double DemandMargin::lowTail(const std::array<float, kWindow>& v, int n)
{
    std::array<float, kWindow> c = v;
    double sum = 0;
    for (int i = 0; i < n; ++i) sum += c[size_t(i)];
    const int k = n * 5 / 100;
    std::nth_element(c.begin(), c.begin() + k, c.begin() + n);
    return std::max(0.0, sum / n - c[size_t(k)]);
}

void PlayoutController::removed(double samples)
{
    last_ -= samples;
    smoothed_ = std::min(smoothed_, last_);
}

} // namespace p2p::audio
