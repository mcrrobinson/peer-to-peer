#include "audio/time_stretch.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace p2p::audio {

namespace {
double normCorr(const float* a, const float* b, int len)
{
    double ab = 0, aa = 0, bb = 0;
    for (int i = 0; i < len; ++i) {
        ab += double(a[i]) * b[i];
        aa += double(a[i]) * a[i];
        bb += double(b[i]) * b[i];
    }
    return aa > 0 && bb > 0 ? ab / std::sqrt(aa * bb) : 0.0;
}
} // namespace

TimeStretch::Cut TimeStretch::accelerate(float* x, int n, int maxRemove, const Params& p)
{
    Cut cut;
    const int minLag = int(std::lround(p.minLagMs * p.sampleRate / 1000.0));
    const int maxLag = int(std::lround(p.maxLagMs * p.sampleRate / 1000.0));
    const int hi = std::min({maxLag, maxRemove, n / 2});
    if (hi < minLag) return cut;
    // Similarity window: fixed (not the lag) and at least a max pitch period
    // where the input allows, so a lag matching only part of a period (e.g.
    // a formant ringing inside one glottal pulse) does not score.
    const int win = std::min(maxLag, n - hi);

    double energy = 0;
    for (int i = 0; i < hi + win; ++i) energy += double(x[i]) * x[i];
    cut.quiet = std::sqrt(energy / (hi + win)) < p.quietRms;

    int lag = hi;
    if (!cut.quiet) {
        // Coarse search on a ~4 kHz box-filtered copy, then refine at full rate.
        const int d = std::max(1, p.sampleRate / 4000);
        // (hi + win) / d <= 2 x maxLag at 4 kHz: 120 at the default 15 ms.
        // Fixed scratch: this runs on the audio callback.
        constexpr int kMaxDecimated = 256;
        float dec[kMaxDecimated];
        const int m = std::min((hi + win) / d, kMaxDecimated), wd = win / d;
        for (int j = 0; j < m; ++j) {
            float s = 0;
            for (int k = 0; k < d; ++k) s += x[j * d + k];
            dec[j] = s / float(d);
        }
        int bestCoarse = 0;
        double best = -2;
        for (int l = (minLag + d - 1) / d; l * d <= hi && l + wd <= m; ++l) {
            const double c = normCorr(dec, dec + l, wd);
            if (c > best) { best = c; bestCoarse = l; }
        }
        if (bestCoarse == 0) return cut;
        best = -2;
        for (int l = std::max(minLag, bestCoarse * d - d); l <= std::min(hi, bestCoarse * d + d); ++l) {
            const double c = normCorr(x, x + l, win);
            if (c > best) { best = c; lag = l; }
        }
        cut.correlation = best;
        if (best < p.minCorrelation) return cut;
    }

    // Cross-fade period [0, lag) into [lag, 2 lag), then close the gap.
    for (int i = 0; i < lag; ++i) {
        const float w = float(i) / float(lag);
        x[i] = x[i] * (1.0f - w) + x[i + lag] * w;
    }
    std::memmove(x + lag, x + 2 * lag, sizeof(float) * size_t(n - 2 * lag));
    cut.removed = lag;
    cut.lag = lag;
    return cut;
}

} // namespace p2p::audio
