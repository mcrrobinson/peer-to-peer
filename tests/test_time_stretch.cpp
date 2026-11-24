#include "audio/time_stretch.h"

#include <QTest>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>
#include <vector>

using p2p::audio::TimeStretch;

namespace {
constexpr double kRate = 48000;

// Glottal-like pulse train: each pulse excites two decaying resonances
// (~700 Hz, ~1.2 kHz). F0 glides linearly from f0a to f0b over the block.
std::vector<float> pulses(int n, double f0a, double f0b)
{
    std::vector<float> x(size_t(n), 0.0f);
    double t = 0;
    while (t < n) {
        const double f0 = f0a + (f0b - f0a) * t / n;
        for (int i = int(t); i < n; ++i) {
            const double dt = (i - t) / kRate;
            const double env = std::exp(-dt * 400.0);
            if (env < 1e-3) break;
            x[size_t(i)] += float(8000.0 * env * (std::sin(2 * std::numbers::pi * 700 * dt) +
                                                  0.5 * std::sin(2 * std::numbers::pi * 1200 * dt)));
        }
        t += kRate / f0;
    }
    return x;
}

std::vector<float> sine(int n, double hz, double amp = 8000)
{
    std::vector<float> x(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) x[size_t(i)] = float(amp * std::sin(2 * std::numbers::pi * hz * i / kRate));
    return x;
}

std::vector<float> noise(int n, double rms, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::normal_distribution<double> g(0, rms);
    std::vector<float> x(static_cast<size_t>(n));
    for (auto& v : x) v = float(g(rng));
    return x;
}

float maxStep(const std::vector<float>& x, int n)
{
    float m = 0;
    for (int i = 1; i < n; ++i) m = std::max(m, std::abs(x[size_t(i)] - x[size_t(i - 1)]));
    return m;
}

// Lag of the strongest normalised autocorrelation in [lo, hi] over x[from, from + len).
int pitchLag(const std::vector<float>& x, int from, int len, int lo, int hi)
{
    int best = 0;
    double bc = -2;
    for (int l = lo; l <= hi; ++l) {
        double ab = 0, aa = 0, bb = 0;
        for (int i = 0; i < len; ++i) {
            const double a = x[size_t(from + i)], b = x[size_t(from + i + l)];
            ab += a * b; aa += a * a; bb += b * b;
        }
        const double c = ab / std::sqrt(aa * bb + 1e-9);
        if (c > bc) { bc = c; best = l; }
    }
    return best;
}
} // namespace

class TestTimeStretch : public QObject {
    Q_OBJECT
private slots:
    void periodicSignalLosesWholePeriods()
    {
        // 200 Hz has an exact 240-sample period: cutting k periods with a
        // cross-fade between identical periods is lossless.
        auto x = sine(1440, 200);
        const auto orig = x;
        const auto cut = TimeStretch::accelerate(x.data(), 1440, 720);
        QVERIFY(cut.removed > 0);
        QCOMPARE(cut.removed % 240, 0);
        QVERIFY(cut.correlation > 0.99);
        for (int i = 0; i < 1440 - cut.removed; ++i)
            QVERIFY2(std::abs(x[size_t(i)] - orig[size_t(i)]) < 0.5f, qPrintable(QString::number(i)));
    }

    void voicedSpeechKeepsPitchAndContinuity()
    {
        // F0 gliding 118 -> 132 Hz (period ~406 -> 364 samples).
        const int n = 2400;
        auto x = pulses(n, 118, 132);
        const auto orig = x;
        const float stepIn = maxStep(orig, n);
        const auto cut = TimeStretch::accelerate(x.data(), 1440, 720);
        QVERIFY2(cut.removed > 0, qPrintable(QString::number(cut.correlation)));
        QVERIFY2(cut.correlation >= 0.9, qPrintable(QString::number(cut.correlation)));
        // One local pitch period (allowing for the glide over the window).
        QVERIFY2(cut.lag >= 360 && cut.lag <= 412, qPrintable(QString::number(cut.lag)));
        QCOMPARE(x[0], orig[0]);
        // The block is shorter by exactly the lag; the rest is the original shifted.
        for (int i = 1440 - cut.removed; i < n - cut.removed; ++i) x[size_t(i)] = orig[size_t(i + cut.removed)];
        QVERIFY2(maxStep(x, n - cut.removed) <= stepIn * 1.05f,
                 qPrintable(QString("%1 vs %2").arg(maxStep(x, n - cut.removed)).arg(stepIn)));
        // Pitch is unchanged across the splice (a resampler would shift it).
        const int lagAfter = pitchLag(x, 0, 800, 300, 480);
        const int lagBefore = pitchLag(orig, 0, 800, 300, 480);
        QVERIFY2(std::abs(lagAfter - lagBefore) <= 8, qPrintable(QString("%1 vs %2").arg(lagAfter).arg(lagBefore)));
    }

    void loudNoiseIsLeftAlone()
    {
        // Unvoiced / noise-like (and polyphonic) audio has no period to cut
        // inaudibly: leave it for the resampler.
        auto x = noise(1440, 3000, 7);
        const auto orig = x;
        const auto cut = TimeStretch::accelerate(x.data(), 1440, 720);
        QCOMPARE(cut.removed, 0);
        QVERIFY(cut.correlation < 0.9);
        QVERIFY(x == orig);
    }

    void inharmonicChordIsLeftAlone()
    {
        // Music-like: four inharmonic partials, no common period <= 15 ms.
        std::vector<float> x(1440, 0.0f);
        for (double hz : {233.0, 311.0, 377.0, 521.0}) {
            const auto s = sine(1440, hz, 2000);
            for (size_t i = 0; i < x.size(); ++i) x[i] += s[i];
        }
        const auto orig = x;
        const auto cut = TimeStretch::accelerate(x.data(), 1440, 720);
        QVERIFY2(cut.removed == 0, qPrintable(QString("lag %1 corr %2").arg(cut.lag).arg(cut.correlation)));
        QVERIFY(x == orig);
    }

    void quietAudioIsCutRegardless()
    {
        auto x = noise(1440, 20, 3);
        auto cut = TimeStretch::accelerate(x.data(), 1440, 720);
        QVERIFY(cut.quiet);
        QCOMPARE(cut.removed, 720);
        auto y = noise(1440, 20, 4);
        cut = TimeStretch::accelerate(y.data(), 1440, 300);
        QCOMPARE(cut.removed, 300); // capped by maxRemove
    }

    void limits()
    {
        auto x = sine(1440, 200);
        QCOMPARE(TimeStretch::accelerate(x.data(), 1440, 100).removed, 0); // below the 2.5 ms min lag
        QCOMPARE(TimeStretch::accelerate(x.data(), 200, 720).removed, 0);  // too short to search
        const auto cut = TimeStretch::accelerate(x.data(), 1440, 300);
        QCOMPARE(cut.removed, 240); // the one period that fits under the cap
        auto y = sine(600, 200);
        QVERIFY(TimeStretch::accelerate(y.data(), 600, 720).removed <= 300); // lag <= n / 2
    }
};

QTEST_GUILESS_MAIN(TestTimeStretch)
#include "test_time_stretch.moc"
