#include "audio/drift_resampler.h"

#include <QTest>

#include <cmath>
#include <numbers>
#include <vector>

using p2p::audio::DriftResampler;

namespace {
std::vector<int16_t> sine(int n, double hz, int startSample = 0)
{
    std::vector<int16_t> v(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i)
        v[size_t(i)] = int16_t(10000.0 * std::sin(2.0 * std::numbers::pi * hz * (startSample + i) / 48000.0));
    return v;
}

// Run |seconds| of 10 ms pulls at a fixed ratio, feeding 10 ms input blocks on demand.
struct Run {
    std::vector<int16_t> out;
    int inputBlocks = 0;
};
Run run(double ratio, double seconds, double hz = 500)
{
    DriftResampler r;
    Run res;
    int fed = 0;
    const int pulls = int(seconds * 100);
    for (int p = 0; p < pulls; ++p) {
        while (r.size() < r.required(480, ratio)) {
            auto blk = sine(480, hz, fed);
            r.push(blk.data(), 480);
            fed += 480;
            ++res.inputBlocks;
        }
        int16_t out[480];
        r.pull(out, 480, ratio);
        res.out.insert(res.out.end(), out, out + 480);
    }
    return res;
}
} // namespace

class TestDriftResampler : public QObject {
    Q_OBJECT
private slots:
    void unityRatioIsIdentity()
    {
        DriftResampler r;
        auto in = sine(4800, 500);
        r.push(in.data(), int(in.size()));
        std::vector<int16_t> out(4000);
        QVERIFY(r.size() >= r.required(4000, 1.0));
        r.pull(out.data(), 4000, 1.0);
        // The history sample only feeds interpolation: at ratio 1 output == input.
        for (int i = 0; i < 4000; ++i) QCOMPARE(out[size_t(i)], in[size_t(i)]);
    }

    void consumptionTracksRatio()
    {
        // 10 s of output at +1 % / -1 % should consume ~1 % more / less input.
        const auto fast = run(1.01, 10.0);
        const auto slow = run(0.99, 10.0);
        QVERIFY2(std::abs(fast.inputBlocks - 1010) <= 2, qPrintable(QString::number(fast.inputBlocks)));
        QVERIFY2(std::abs(slow.inputBlocks - 990) <= 2, qPrintable(QString::number(slow.inputBlocks)));
    }

    void outputIsSmooth()
    {
        // At a 2 % correction the output must still be a clean sine: no
        // sample-to-sample jump larger than the sine's own max slope (+margin).
        const auto res = run(1.02, 2.0);
        const double maxSlope = 10000.0 * 2.0 * std::numbers::pi * 500.0 * 1.02 / 48000.0;
        int worst = 0;
        for (size_t i = 1; i < res.out.size(); ++i)
            worst = std::max(worst, std::abs(int(res.out[i]) - int(res.out[i - 1])));
        QVERIFY2(worst < maxSlope * 1.1, qPrintable(QString("%1 vs %2").arg(worst).arg(maxSlope)));
    }

    void unityAfterCorrectionIsBitExact()
    {
        // After a stretch of drift correction the read position is
        // fractional. The first pull at exactly 1.0 lands it on a whole
        // sample; from then on output is the input, bit for bit (no
        // interpolation low-pass).
        DriftResampler r;
        auto in = sine(48000, 5000);
        r.push(in.data(), int(in.size()));
        int16_t out[480];
        for (int p = 0; p < 10; ++p) r.pull(out, 480, 1.0137);
        r.pull(out, 480, 1.0); // landing pull
        const double start = double(in.size()) - r.buffered();
        QCOMPARE(start, std::floor(start));
        for (int p = 0; p < 20; ++p) {
            QVERIFY(r.size() >= r.required(480, 1.0));
            r.pull(out, 480, 1.0);
            for (int i = 0; i < 480; ++i) QCOMPARE(out[i], in[size_t(start) + size_t(p * 480 + i)]);
        }
    }

    void landingIsSmooth()
    {
        // The landing pull changes the rate by < 1 sample per 480: no click.
        DriftResampler r;
        auto in = sine(48000, 500);
        r.push(in.data(), int(in.size()));
        std::vector<int16_t> out;
        int16_t blk[480];
        for (int p = 0; p < 30; ++p) {
            r.pull(blk, 480, p < 10 ? 0.9871 : 1.0);
            out.insert(out.end(), blk, blk + 480);
        }
        const double maxSlope = 10000.0 * 2.0 * std::numbers::pi * 500.0 / 48000.0;
        int worst = 0;
        for (size_t i = 1; i < out.size(); ++i) worst = std::max(worst, std::abs(int(out[i]) - int(out[i - 1])));
        QVERIFY2(worst < maxSlope * 1.05, qPrintable(QString("%1 vs %2").arg(worst).arg(maxSlope)));
    }

    void accelerateCutsOnlyUnplayedAudio()
    {
        // 200 Hz (240-sample period): cutting whole periods out of the
        // untouched tail keeps the output a continuous sine, and the
        // buffered level drops by exactly what was cut.
        DriftResampler r;
        auto in = sine(4800, 200);
        r.push(in.data(), int(in.size()));
        int16_t out[480];
        r.pull(out, 480, 1.0);
        const double before = r.buffered();
        QVERIFY(r.editable() > 0 && r.editable() <= int(before));
        const auto cut = r.accelerate(720);
        QVERIFY(cut.removed > 0);
        QCOMPARE(cut.removed % 240, 0);
        QCOMPARE(r.buffered(), before - cut.removed);
        // The continuation is the sine with whole periods skipped, i.e. the
        // same values as without the cut (to within interpolation rounding).
        for (int p = 1; p < 6; ++p) {
            r.pull(out, 480, 1.0);
            for (int i = 0; i < 480; ++i) QVERIFY(std::abs(int(out[i]) - int(in[size_t(p * 480 + i)])) <= 1);
        }
    }

    void bufferedAccounting()
    {
        DriftResampler r;
        auto in = sine(960, 500);
        r.push(in.data(), 960);
        QCOMPARE(r.buffered(), 960.0); // 961 samples incl. history, pos 1
        int16_t out[480];
        r.pull(out, 480, 1.0);
        QCOMPARE(r.buffered(), 480.0);
    }
};

QTEST_GUILESS_MAIN(TestDriftResampler)
#include "test_drift_resampler.moc"
