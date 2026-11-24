#include "audio/drift_resampler.h"

#include <algorithm>
#include <cmath>

namespace p2p::audio {

DriftResampler::DriftResampler()
{
    buf_.reserve(48000);
    buf_.push_back(0.0f); // history sample for the first interpolation
}

void DriftResampler::push(const int16_t* pcm, int n)
{
    buf_.insert(buf_.end(), pcm, pcm + n);
}

double DriftResampler::effectiveRatio(int n, double ratio) const
{
    // Unity requested at a fractional position: stretch or squeeze this pull
    // by under a sample so the next one starts on a whole sample.
    if (ratio != 1.0 || n <= 0) return ratio;
    const double frac = pos_ - std::floor(pos_);
    if (frac == 0.0) return 1.0;
    return frac < 0.5 ? 1.0 - frac / n : 1.0 + (1.0 - frac) / n;
}

size_t DriftResampler::required(int n, double ratio) const
{
    if (n <= 0) return 0;
    const double last = pos_ + double(n - 1) * effectiveRatio(n, ratio);
    return size_t(std::floor(last)) + 3; // needs buf_[idx + 2]
}

void DriftResampler::pull(int16_t* out, int n, double ratio)
{
    const double step = effectiveRatio(n, ratio);
    if (step == 1.0 && pos_ == std::floor(pos_)) {
        const size_t idx = size_t(pos_);
        // Integral unless an accelerate cross-fade touched them: round like below.
        for (int i = 0; i < n; ++i)
            out[i] = int16_t(std::clamp(std::lround(buf_[idx + size_t(i)]), -32768L, 32767L));
        pos_ += n;
    } else {
        for (int i = 0; i < n; ++i) {
            const size_t idx = size_t(pos_);
            const float t = float(pos_ - double(idx));
            const float x0 = buf_[idx - 1], x1 = buf_[idx], x2 = buf_[idx + 1], x3 = buf_[idx + 2];
            const float y = x1 + 0.5f * t * (x2 - x0 + t * (2.0f * x0 - 5.0f * x1 + 4.0f * x2 - x3 +
                                                            t * (3.0f * (x1 - x2) + x3 - x0)));
            out[i] = int16_t(std::clamp(std::lround(y), -32768L, 32767L));
            pos_ += step;
        }
        if (ratio == 1.0) pos_ = std::round(pos_); // landed (up to rounding error)
    }
    // Drop consumed input, keeping one history sample before pos_.
    const size_t drop = std::min(size_t(pos_) - 1, buf_.size());
    buf_.erase(buf_.begin(), buf_.begin() + long(drop));
    pos_ -= double(drop);
}

int DriftResampler::editable() const
{
    // The next output reads buf_[floor(pos) - 1 .. floor(pos) + 2]; earlier
    // outputs can have read up to floor(pos) + 2.
    return std::max(0, int(buf_.size()) - (int(pos_) + 3));
}

TimeStretch::Cut DriftResampler::accelerate(int maxRemove)
{
    const int n = editable();
    if (n <= 0) return {};
    const size_t from = buf_.size() - size_t(n);
    const auto cut = TimeStretch::accelerate(buf_.data() + from, n, maxRemove);
    buf_.resize(buf_.size() - size_t(cut.removed));
    return cut;
}

} // namespace p2p::audio
