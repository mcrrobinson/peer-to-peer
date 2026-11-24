// Trace-driven playout simulation on a virtual clock: real Opus frames, a
// link with jitter / loss, sender clock skew, and the receiver's device
// pulling 10 ms every 10 ms. Measures what the listener gets: playout delay
// (capture -> hand-off), concealed slots per lost packet, hard trims.
#include "audio/opus_codec.h"
#include "audio/playout_engine.h"

#include <QTest>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>
#include <vector>

using namespace p2p::audio;

namespace {

constexpr int kRate = PlayoutEngine::kSampleRate;
constexpr int kFrame = PlayoutEngine::kFrameSamples;
constexpr int64_t kFrameUs = 10'000;

struct LinkSim {
    int seconds = 60;
    double lossRate = 0.10;   // random (Bernoulli) loss
    double jitterMeanUs = 2000; // exponential extra delay on top of the base
    int64_t baseDelayUs = 5000;
    double skewPpm = 20;       // sender clock fast (+) / slow (-) vs the receiver
    int64_t pullPhaseUs = 3000; // device callback offset vs the sender's frame grid
    uint32_t seed = 1;
};

struct SimResult {
    double meanMs = 0, p95Ms = 0, maxMs = 0;
    double firstMeanMs = 0, lastMeanMs = 0; // first / last 10 s
    uint64_t lost = 0, plcSlots = 0, doubleConcealed = 0, dropped = 0, underruns = 0, concealed = 0, skipped = 0;
    double plcPerLoss() const { return lost ? double(plcSlots) / double(lost) : 0; }
};

// Encoded once: a 500 Hz tone through the call's Opus settings (LBRR on).
const std::vector<std::vector<uint8_t>>& encodedTone(int frames)
{
    static std::vector<std::vector<uint8_t>> out;
    if (int(out.size()) >= frames) return out;
    out.clear();
    OpusEncoderWrapper enc;
    OpusEncoderWrapper::Config cfg;
    cfg.dredFrames = 0;
    if (!enc.init(cfg)) return out;
    int16_t pcm[kFrame];
    uint8_t buf[1500];
    int phase = 0;
    for (int k = 0; k < frames; ++k) {
        for (int i = 0; i < kFrame; ++i, ++phase)
            pcm[i] = int16_t(8000.0 * std::sin(2.0 * std::numbers::pi * 500.0 * phase / kRate));
        const int n = enc.encode(pcm, kFrame, buf, int(sizeof(buf)));
        out.emplace_back(buf, buf + std::max(n, 0));
    }
    return out;
}

SimResult simulate(const LinkSim& L)
{
    const int frames = L.seconds * 100;
    const auto& opus = encodedTone(frames + 10);

    struct Pkt {
        int64_t arrivalUs;
        EncodedFrame f;
    };
    std::mt19937 rng(L.seed);
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    std::vector<Pkt> pkts;
    pkts.reserve(size_t(frames));
    SimResult r;
    for (int k = 0; k < frames; ++k) {
        const int64_t captureUs = int64_t(std::llround(double(k) * kFrameUs / (1.0 + L.skewPpm * 1e-6)));
        const double jitter = -L.jitterMeanUs * std::log(1.0 - u01(rng));
        const bool lost = u01(rng) < L.lossRate;
        if (lost) {
            ++r.lost;
            continue;
        }
        Pkt p;
        p.arrivalUs = captureUs + kFrameUs + L.baseDelayUs + int64_t(jitter); // sent once captured
        p.f.seq = uint32_t(k);
        p.f.timestamp = uint32_t(k) * kFrame;
        p.f.captureUs = captureUs; // sender clock offset taken as known
        p.f.data = opus[size_t(k)];
        p.f.arrivalUs = p.arrivalUs;
        pkts.push_back(std::move(p));
    }
    std::stable_sort(pkts.begin(), pkts.end(), [](const Pkt& a, const Pkt& b) { return a.arrivalUs < b.arrivalUs; });

    PlayoutEngine eng;
    if (!eng.init()) return r;
    const int64_t warmupUs = 2'000'000;
    const int64_t endUs = int64_t(L.seconds) * 1'000'000;
    std::vector<double> delays, first, last;
    eng.onDecoded = [&](const EncodedFrame& f, int64_t playAtUs) {
        if (playAtUs < warmupUs) return;
        const double d = double(playAtUs - f.captureUs) / 1000.0;
        delays.push_back(d);
        if (playAtUs < warmupUs + 10'000'000) first.push_back(d);
        if (playAtUs >= endUs - 10'000'000) last.push_back(d);
    };
    // Follow which sender slot each output block stands for, to catch a slot
    // concealed twice (once while underrunning, again once found lost).
    int64_t slot = -1, underranSlot = -1;
    eng.onBlock = [&](const JitterBuffer::Result& res, int16_t*, int) {
        switch (res.action) {
        case JitterBuffer::Action::Decode: slot = int64_t(res.frame.seq) + 1; break;
        case JitterBuffer::Action::Conceal: {
            ++r.plcSlots;
            const int64_t s = int64_t(res.frame.seq) - res.distance;
            if (s == underranSlot) ++r.doubleConcealed;
            slot = s + 1;
            break;
        }
        case JitterBuffer::Action::Underrun:
            ++r.plcSlots;
            underranSlot = slot;
            break;
        case JitterBuffer::Action::Silence: break;
        }
    };

    size_t next = 0;
    int16_t out[kFrame];
    for (int64_t t = L.pullPhaseUs; t < endUs + 200'000; t += kFrameUs) {
        while (next < pkts.size() && pkts[next].arrivalUs <= t) eng.insert(std::move(pkts[next++].f));
        eng.pull(out, kFrame, t);
    }

    const auto st = eng.stats();
    r.dropped = st.jb.dropped;
    r.underruns = st.jb.underruns;
    r.concealed = st.jb.concealed;
    r.skipped = st.jb.lostAfterUnderrun;
    auto mean = [](const std::vector<double>& v) {
        double s = 0;
        for (double x : v) s += x;
        return v.empty() ? 0.0 : s / double(v.size());
    };
    r.meanMs = mean(delays);
    r.firstMeanMs = mean(first);
    r.lastMeanMs = mean(last);
    if (!delays.empty()) {
        std::vector<double> v = delays;
        std::sort(v.begin(), v.end());
        r.p95Ms = v[std::min(v.size() - 1, v.size() * 95 / 100)];
        r.maxMs = v.back();
    }
    return r;
}

void report(const char* name, const LinkSim& L, const SimResult& r)
{
    qInfo("%s seed %u skew %+.0f ppm phase %lld ms: delay mean %.1f p95 %.1f max %.1f ms (first 10 s %.1f, last 10 s %.1f) | "
          "lost %llu, PLC slots %llu (%.3f per loss; underrun %llu conceal %llu skip %llu, twice %llu) | trims %llu",
          name, L.seed, L.skewPpm, (long long)(L.pullPhaseUs / 1000), r.meanMs, r.p95Ms, r.maxMs, r.firstMeanMs,
          r.lastMeanMs, (unsigned long long)r.lost, (unsigned long long)r.plcSlots, r.plcPerLoss(),
          (unsigned long long)r.underruns, (unsigned long long)r.concealed, (unsigned long long)r.skipped,
          (unsigned long long)r.doubleConcealed, (unsigned long long)r.dropped);
}

} // namespace

class TestPlayoutEngine : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { QVERIFY(!encodedTone(6010).empty()); }

    void cleanLinkPlaysEverything()
    {
        LinkSim L;
        L.lossRate = 0;
        const SimResult r = simulate(L);
        report("clean", L, r);
        QCOMPARE(r.dropped, 0u);
        QCOMPARE(r.concealed, 0u);
        QVERIFY2(r.lastMeanMs < r.firstMeanMs + 2, "delay must not creep");
    }

    // 60 s, 10% random loss, ~2 ms jitter (exponential), +-20 ppm sender
    // skew, several device-callback phases. A lost packet must cost one
    // concealed slot and no lasting delay: compared with the same link
    // without loss, mean delay may rise by at most 3 ms.
    void randomLossKeepsDelayBounded_data()
    {
        QTest::addColumn<uint32_t>("seed");
        QTest::addColumn<double>("skew");
        QTest::addColumn<int>("phaseMs");
        for (uint32_t seed = 1; seed <= 5; ++seed) {
            QTest::addRow("seed%u+20ppm", seed) << seed << 20.0 << 3;
            QTest::addRow("seed%u-20ppm", seed) << seed << -20.0 << 3;
        }
        for (int phase : {0, 6, 8})
            QTest::addRow("seed1+20ppm-phase%d", phase) << 1u << 20.0 << phase;
    }
    void randomLossKeepsDelayBounded()
    {
        QFETCH(uint32_t, seed);
        QFETCH(double, skew);
        QFETCH(int, phaseMs);
        LinkSim L;
        L.seed = seed;
        L.skewPpm = skew;
        L.pullPhaseUs = phaseMs * 1000;
        const SimResult r = simulate(L);
        report("loss10", L, r);
        LinkSim C = L;
        C.lossRate = 0; // same jitter draws, nothing lost
        const SimResult c = simulate(C);
        report("  clean", C, c);

        QVERIFY(r.lost > 400);
        QCOMPARE(r.doubleConcealed, 0u);
        QCOMPARE(r.dropped, 0u);
        QVERIFY2(r.meanMs < c.meanMs + 3.0, qPrintable(QStringLiteral("%1 vs clean %2").arg(r.meanMs).arg(c.meanMs)));
    }
};

QTEST_GUILESS_MAIN(TestPlayoutEngine)
#include "test_playout_engine.moc"
