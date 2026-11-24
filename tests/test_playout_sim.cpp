// Deterministic playout simulation: jitter buffer + playout controller +
// drift resampler driven in virtual time by a seeded network model, with a
// synthetic voiced signal in place of the Opus decoder. Mirrors
// AudioPipeline::process()/decodeOne() (minus codec, APM and stats).
#include "audio/audio_pipeline.h"
#include "audio/drift_resampler.h"
#include "audio/jitter_buffer.h"
#include "audio/playout_controller.h"

#include <QTest>

#include <algorithm>
#include <map>
#include <cmath>
#include <numbers>
#include <random>
#include <vector>

using namespace p2p::audio;

namespace {
constexpr int kRate = 48000;
constexpr int kFrame = 480;
constexpr int64_t kFrameUs = 10'000;
// Same constants as AudioPipeline.
constexpr double kDesiredOverTarget = AudioPipeline::kDesiredOverTargetSamples;
constexpr int kAccelerateInput = AudioPipeline::kAccelerateInputSamples;

// Speech-like test signal at sender sample |n|: 12 harmonics of an F0
// gliding 100..220 Hz, in 300 ms "syllables" with 80 ms pauses.
double voicedAt(int64_t n)
{
    const double t = double(n) / kRate;
    const double w = 2.0 * std::numbers::pi * 0.7;
    const double phase = 2.0 * std::numbers::pi * (160.0 * t - 60.0 / w * (std::cos(w * t) - 1.0)); // integral of F0
    double s = 0;
    for (int h = 1; h <= 12; ++h) s += std::sin(h * phase) / h;
    const double p = std::fmod(t, 0.38);
    return 6000.0 * (p < 0.30 ? std::sin(std::numbers::pi * p / 0.30) : 0.0) * s;
}

int16_t voiced(int64_t n)
{
    static const std::vector<int16_t> table = [] {
        std::vector<int16_t> t(size_t(kRate) * 40);
        for (size_t i = 0; i < t.size(); ++i) t[i] = int16_t(voicedAt(int64_t(i)));
        return t;
    }();
    return table[size_t(n) % table.size()];
}

struct SimConfig {
    uint32_t seed = 1;
    double seconds = 20;
    double baseDelayMs = 5;
    double jitterMeanMs = 0.5;  // exponential extra delay per packet
    double skewPpm = 0;          // sender clock fast by this much
    double lossRate = 0;
    double stallAtS = -1;        // network stall: everything sent in
    double stallMs = 0;          // [stallAt, stallAt + stallMs) arrives together at its end
    double callbackPhaseMs = 3.3;
    // The playout control before sample-resolution targets: desired level
    // = whole target frames + half a frame, no dead band, no accelerate.
    bool legacy = false;
};

struct SimResult {
    double latencyMeanMs = 0, latencyP95Ms = 0;
    double concealPct = 0;       // concealed + underrun pulls / all pulls after start
    uint64_t dropped = 0;        // hard jitter-buffer trims (audible)
    double unityPct = 0;         // callbacks played at ratio exactly 1.0
    double drainMs = -1;         // after a stall: time until latency is back within 5 ms of settled
    double removedMs = 0;        // accelerate total
    uint64_t cuts = 0;
};

struct Arrival {
    int64_t atUs;
    uint32_t seq;
    int64_t captureUs;
};

SimResult simulate(const SimConfig& c)
{
    std::mt19937 rng(c.seed);
    std::exponential_distribution<double> jitter(c.jitterMeanMs > 0 ? 1.0 / c.jitterMeanMs : 1e9);
    std::uniform_real_distribution<double> uni(0, 1);

    const int frames = int(c.seconds * 100);
    std::vector<Arrival> arrivals;
    for (int k = 0; k < frames; ++k) {
        const int64_t capUs = int64_t(double(k) * kFrameUs / (1.0 + c.skewPpm * 1e-6));
        const double readyMs = double(capUs) / 1000.0 + 10.0; // frame filled
        double atMs = readyMs + c.baseDelayMs + jitter(rng);
        if (c.stallAtS >= 0 && readyMs >= c.stallAtS * 1000.0 && readyMs < c.stallAtS * 1000.0 + c.stallMs)
            atMs = std::max(atMs, c.stallAtS * 1000.0 + c.stallMs + c.baseDelayMs);
        if (uni(rng) < c.lossRate) continue;
        arrivals.push_back({int64_t(atMs * 1000.0), uint32_t(k), capUs});
    }
    std::stable_sort(arrivals.begin(), arrivals.end(), [](const Arrival& a, const Arrival& b) { return a.atUs < b.atUs; });

    JitterBuffer jb;
    DriftResampler rs;
    PlayoutController::Config pc;
    if (c.legacy) {
        pc.enterBandSamples = pc.exitBandSamples = 0;
        pc.accelerateStartSamples = 1e12;
    }
    PlayoutController ctl(pc);
    struct Lat { int64_t atUs; double ms; };
    std::vector<Lat> lat;
    uint64_t pulls = 0, bad = 0, unity = 0, callbacks = 0, removed = 0, cuts = 0;
    int64_t playSample = 0; // synthetic PLC continues the signal

    size_t next = 0;
    const int64_t endUs = int64_t(c.seconds * 1e6) - 200'000;
    for (int64_t now = int64_t(c.callbackPhaseMs * 1000.0); now < endUs; now += kFrameUs) {
        while (next < arrivals.size() && arrivals[next].atUs <= now) {
            EncodedFrame f;
            f.seq = arrivals[next].seq;
            f.timestamp = f.seq * kFrame;
            f.captureUs = arrivals[next].captureUs;
            f.arrivalUs = arrivals[next].atUs;
            f.data = {1};
            jb.insert(std::move(f));
            ++next;
        }

        // --- mirrors AudioPipeline::decodeOne()
        auto decodeOne = [&] {
            const auto r = jb.pull();
            int16_t pcm[kFrame];
            const int64_t base = r.action == JitterBuffer::Action::Decode ? int64_t(r.frame.timestamp) : playSample;
            for (int i = 0; i < kFrame; ++i)
                pcm[i] = r.action == JitterBuffer::Action::Silence ? 0 : voiced(base + i);
            playSample = base + kFrame;
            if (r.action != JitterBuffer::Action::Silence) {
                ++pulls;
                if (r.action != JitterBuffer::Action::Decode) ++bad;
            }
            if (r.action == JitterBuffer::Action::Decode) {
                const double playAt = double(now) + rs.buffered() * 1e6 / kRate;
                lat.push_back({now, (playAt - double(r.frame.captureUs)) / 1000.0});
            }
            rs.push(pcm, kFrame);
        };
        // --- mirrors AudioPipeline::playoutDecision() and process()
        const double buffered = double(jb.levelFrames()) * kFrame + rs.buffered();
        const double desired = c.legacy ? double(jb.targetFrames()) * kFrame + kFrame / 2.0
                                        : double(jb.targetSamples()) + kDesiredOverTarget;
        const auto d = ctl.update(buffered, desired);
        if (d.accelerate > 0) {
            while (rs.editable() < kAccelerateInput && jb.levelFrames() >= 2) decodeOne();
            const auto cut = rs.accelerate(d.accelerate);
            ctl.removed(cut.removed);
            removed += uint64_t(cut.removed);
            cuts += cut.removed > 0;
        }
        while (rs.size() < rs.required(kFrame, d.ratio)) decodeOne();
        int16_t out[kFrame];
        rs.pull(out, kFrame, d.ratio);
        if (jb.stats().decoded > 0) {
            ++callbacks;
            if (d.ratio == 1.0) ++unity;
        }
    }

    SimResult res;
    std::vector<double> v;
    const int64_t warmUs = 2'000'000;
    for (const auto& l : lat)
        if (l.atUs >= warmUs) v.push_back(l.ms);
    if (!v.empty()) {
        double sum = 0;
        for (double x : v) sum += x;
        res.latencyMeanMs = sum / double(v.size());
        std::sort(v.begin(), v.end());
        res.latencyP95Ms = v[std::min(v.size() - 1, v.size() * 95 / 100)];
    }
    res.concealPct = pulls ? 100.0 * double(bad) / double(pulls) : 0;
    res.dropped = jb.stats().dropped;
    res.unityPct = callbacks ? 100.0 * double(unity) / double(callbacks) : 0;
    res.removedMs = double(removed) * 1000.0 / kRate;
    res.cuts = cuts;

    if (c.stallAtS >= 0) {
        const int64_t burstUs = int64_t((c.stallAtS * 1000.0 + c.stallMs + c.baseDelayMs) * 1000.0);
        // Settled level: 3.0-4.5 s after the burst (before the late boost decays at ~5 s).
        double sum = 0;
        int n = 0;
        for (const auto& l : lat)
            if (l.atUs >= burstUs + 3'000'000 && l.atUs < burstUs + 4'500'000) { sum += l.ms; ++n; }
        const double settled = n ? sum / n : 0;
        int64_t last = burstUs;
        for (const auto& l : lat)
            if (l.atUs >= burstUs && l.atUs < burstUs + 4'500'000) {
                if (l.ms > settled + 5.0) last = l.atUs;
            }
        res.drainMs = double(last - burstUs) / 1000.0;
    }
    return res;
}

QString fmt(const char* name, const SimResult& r)
{
    return QString("%1: latency mean %2 p95 %3 ms | conceal %4% | drops %5 | ratio==1 %6% | drain %7 ms | accel %8 ms in %9 cuts")
        .arg(name, -12)
        .arg(r.latencyMeanMs, 0, 'f', 2)
        .arg(r.latencyP95Ms, 0, 'f', 2)
        .arg(r.concealPct, 0, 'f', 2)
        .arg(r.dropped)
        .arg(r.unityPct, 0, 'f', 1)
        .arg(r.drainMs, 0, 'f', 0)
        .arg(r.removedMs, 0, 'f', 0)
        .arg(r.cuts);
}

struct Avg {
    double lat = 0, p95 = 0, conceal = 0, unity = 0, drain = 0, removed = 0;
    uint64_t drops = 0, cuts = 0;
    int n = 0;
    void add(const SimResult& r)
    {
        lat += r.latencyMeanMs; p95 += r.latencyP95Ms; conceal += r.concealPct; unity += r.unityPct;
        drain += r.drainMs; drops += r.dropped; removed += r.removedMs; cuts += r.cuts; ++n;
    }
    SimResult mean() const
    {
        SimResult r;
        r.latencyMeanMs = lat / n; r.latencyP95Ms = p95 / n; r.concealPct = conceal / n;
        r.unityPct = unity / n; r.drainMs = drain / n; r.dropped = drops;
        r.removedMs = removed / n; r.cuts = cuts / uint64_t(n);
        return r;
    }
};

Avg runSeeds(SimConfig c, int seeds)
{
    Avg a;
    for (int s = 1; s <= seeds; ++s) {
        c.seed = uint32_t(s);
        c.callbackPhaseMs = 0.7 + 8.6 * double(s % 7) / 7.0;
        a.add(simulate(c));
    }
    return a;
}
struct Scenario {
    const char* name;
    SimConfig c;
};

std::vector<Scenario> scenarios()
{
    std::vector<Scenario> v;
    auto add = [&](const char* name, double jitterMs, auto&& tweak) {
        SimConfig c;
        c.jitterMeanMs = jitterMs;
        tweak(c);
        v.push_back({name, c});
    };
    add("lan", 0.3, [](SimConfig&) {});
    add("wifi-p95-5", 1.5, [](SimConfig&) {});   // exponential: p95 = 3 x mean
    add("wifi-p95-8", 2.7, [](SimConfig&) {});
    add("wan-p95-15", 5.0, [](SimConfig&) {});
    add("skew+300", 1.0, [](SimConfig& c) { c.skewPpm = 300; });
    add("skew-300", 1.0, [](SimConfig& c) { c.skewPpm = -300; });
    add("loss5", 1.0, [](SimConfig& c) { c.lossRate = 0.05; });
    add("stall60", 0.3, [](SimConfig& c) { c.stallAtS = 8; c.stallMs = 60; });
    add("stall150", 0.3, [](SimConfig& c) { c.stallAtS = 8; c.stallMs = 150; });
    return v;
}

constexpr int kSeeds = 8;
} // namespace

class TestPlayoutSim : public QObject {
    Q_OBJECT
    std::map<QString, SimResult> legacy_, now_;

    const SimResult& legacy(const char* n) const { return legacy_.at(n); }
    const SimResult& now(const char* n) const { return now_.at(n); }

private slots:
    void initTestCase()
    {
        for (auto s : scenarios()) {
            s.c.legacy = true;
            legacy_[s.name] = runSeeds(s.c, kSeeds).mean();
            s.c.legacy = false;
            now_[s.name] = runSeeds(s.c, kSeeds).mean();
            qInfo().noquote() << fmt(s.name, legacy_[s.name]) << "(legacy)";
            qInfo().noquote() << fmt(s.name, now_[s.name]);
        }
    }

    void steadyStateLatencyIsLower()
    {
        // Sub-frame target and a 1 ms (not half-frame) decoded-backlog aim:
        // ~1.5-3.5 ms lower mean delay at the same jitter. Less slack does
        // cost some concealment at high jitter (~+0.1-0.2 points); the bound
        // guards against more (e.g. accelerating away the +10 ms a loss's
        // underrun hold adds: +1 point at 5 % loss).
        for (const char* n : {"lan", "wifi-p95-5", "wifi-p95-8", "skew+300", "skew-300"}) {
            QVERIFY2(now(n).latencyMeanMs < legacy(n).latencyMeanMs - 1.0,
                     qPrintable(QString("%1: %2 vs %3").arg(n).arg(now(n).latencyMeanMs).arg(legacy(n).latencyMeanMs)));
        }
        for (const char* n : {"lan", "wifi-p95-5", "wifi-p95-8", "wan-p95-15", "skew+300", "skew-300", "loss5"}) {
            QVERIFY2(now(n).concealPct < legacy(n).concealPct + 0.4,
                     qPrintable(QString("%1: %2% vs %3%").arg(n).arg(now(n).concealPct).arg(legacy(n).concealPct)));
        }
    }

    void steadyStatePlaysAtUnity()
    {
        // The dead band keeps the resampler bit-exact most of the time on a
        // quiet link (before: never).
        QCOMPARE(legacy("lan").unityPct, 0.0);
        QVERIFY2(now("lan").unityPct > 60, qPrintable(QString::number(now("lan").unityPct)));
        QVERIFY2(now("skew+300").unityPct > 20, qPrintable(QString::number(now("skew+300").unityPct)));
    }

    void stallBacklogDrainsFast()
    {
        // 60 ms stall: the resampler alone needs seconds; accelerate cuts
        // bring latency back within 5 ms of settled in a few hundred ms.
        QVERIFY2(legacy("stall60").drainMs > 2000, qPrintable(QString::number(legacy("stall60").drainMs)));
        QVERIFY2(now("stall60").drainMs < 500, qPrintable(QString::number(now("stall60").drainMs)));
        // 150 ms stall: no more hard (unfaded) frame drops. (Its drain time
        // is set by the jitter estimate, which the burst inflates for the
        // 2 s window, in both versions.)
        QVERIFY(legacy("stall150").dropped > 0);
        QCOMPARE(now("stall150").dropped, uint64_t(0));
        QVERIFY(now("stall150").latencyMeanMs < legacy("stall150").latencyMeanMs - 10);
    }
};

QTEST_GUILESS_MAIN(TestPlayoutSim)
#include "test_playout_sim.moc"
