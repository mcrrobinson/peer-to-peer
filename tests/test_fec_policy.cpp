// FEC policy: table tests, and a virtual-clock Monte Carlo of one video
// direction (sender -> lossy bottleneck -> FrameAssembler with the
// receiver's NACK timing -> NACK / Recover back) comparing FEC policies
// on overhead, late frames and freezes.

#include "net/media_transport.h"
#include "video/video_packetizer.h"
#include "video/video_stream.h"

#include <QTest>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <optional>
#include <queue>
#include <random>

using namespace p2p::video;

namespace {

struct SimParams {
    int64_t rttUs = 20'000;
    int fps = 30;
    int kbps = 2000;
    double loss = 0.01;  // mean packet loss, forward and back
    double burst = 1.0;  // mean loss run length (Gilbert model), 1 = random
    double linkFactor = 3.0; // bottleneck rate / media rate
    uint64_t seed = 1;
    int seconds = 60;
};

struct SimResult {
    uint64_t frames = 0, decoded = 0, late = 0, lost = 0, recoveries = 0, keyframes = 0;
    double p50 = 0, p95 = 0, p99 = 0, overhead = 0, freezeMsPerMin = 0;
};

// FEC parity share for one frame.
using RateFn = std::function<double(const FecPolicyInput&)>;

double legacyRate(const FecPolicyInput& in) { return autoFecRate(in.loss, in.keyframe); }

double policyRate(const FecPolicyInput& in) { return fecPolicyRate(in); }

// Gilbert two-state loss: the bad state loses everything.
struct Gilbert {
    std::mt19937_64 rng;
    double g2b, b2g;
    bool bad = false;
    Gilbert(uint64_t seed, double loss, double burst) : rng(seed)
    {
        b2g = 1.0 / std::max(1.0, burst);
        g2b = loss >= 1 ? 1 : loss * b2g / (1 - loss);
    }
    bool lose()
    {
        std::uniform_real_distribution<double> u(0, 1);
        bad = bad ? u(rng) >= b2g : u(rng) < g2b;
        return bad;
    }
};

SimResult simulate(const SimParams& sp, const RateFn& rate)
{
    using Payload = std::vector<uint8_t>;
    const int64_t frameUs = 1'000'000 / sp.fps;
    const int64_t oneWay = sp.rttUs / 2;
    const double linkBps = sp.kbps * 1000.0 * sp.linkFactor;
    const size_t nominal = size_t(sp.kbps * 1000 / 8 / sp.fps);
    const size_t maxPayload = p2p::net::wire::kMaxPayload;
    std::mt19937_64 rng(sp.seed * 7919 + 1);
    Gilbert fwd(sp.seed * 31 + 3, sp.loss, sp.burst);
    std::mt19937_64 backRng(sp.seed * 131 + 5);
    std::uniform_real_distribution<double> u(0, 1);

    // Events in virtual time.
    struct Event {
        int64_t at;
        uint64_t seq;
        int kind; // 0 = fragment at the receiver, 1 = NACK at the sender, 2 = Recover, 3 = PLI
        Payload data;
        bool operator>(const Event& o) const { return at != o.at ? at > o.at : seq > o.seq; }
    };
    std::priority_queue<Event, std::vector<Event>, std::greater<>> events;
    uint64_t seq = 0;
    int64_t linkFree = 0;
    uint64_t sentBytes = 0, nominalBytes = 0;
    auto sendForward = [&](int64_t now, Payload p) {
        sentBytes += p.size();
        const int64_t depart = std::max(now, linkFree) + int64_t(double(p.size()) * 8e6 / linkBps);
        linkFree = depart;
        if (fwd.lose()) return;
        events.push({depart + oneWay, seq++, 0, std::move(p)});
    };
    auto sendBack = [&](int64_t now, int kind, Payload p) {
        if (u(backRng) < sp.loss) return;
        events.push({now + oneWay, seq++, kind, std::move(p)});
    };

    // Sender.
    struct Sent {
        int64_t at;
        std::vector<Payload> fragments;
    };
    std::map<uint32_t, Sent> history;
    std::map<uint32_t, int64_t> captureOf;
    uint32_t nextId = 0;
    bool forceKey = true;
    std::optional<uint32_t> recoverFrom;
    SimResult r;
    auto sendFrame = [&](int64_t now) {
        bool key = forceKey;
        forceKey = false;
        uint8_t refBack = 1;
        bool recovery = false;
        if (!key && recoverFrom) {
            const uint32_t back = nextId - *recoverFrom;
            if (back >= 1 && back <= 255) {
                refBack = uint8_t(back);
                recovery = true;
                ++r.recoveries;
            } else {
                key = true;
            }
        }
        recoverFrom.reset();
        if (key) ++r.keyframes;
        const double jitter = 0.8 + 0.4 * u(rng);
        const size_t base = size_t(double(nominal) * jitter);
        const size_t size = key ? base * 4 : recovery ? base * 5 / 4 : base;
        nominalBytes += base;
        Payload frame(size, uint8_t(nextId));
        PacketizeOptions opt;
        opt.refBack = refBack;
        FecPolicyInput in;
        in.loss = sp.loss;
        in.srttUs = sp.rttUs;
        in.frameUs = frameUs;
        in.packetUs = int64_t(double(maxPayload) * 8e6 / linkBps);
        in.keyframe = key;
        in.recovery = recovery;
        opt.fecRate = rate(in);
        const uint32_t id = nextId++;
        captureOf[id] = now;
        Sent& s = history[id];
        s.at = now;
        packetizeFrame(
            id, now, key, 1, frame.data(), frame.size(), maxPayload,
            [&](const uint8_t* p, size_t n) {
                Payload pl(p, p + n);
                auto h = FragmentHeader::read(p, n);
                if (!h->isParity()) s.fragments.push_back(pl);
                sendForward(now, std::move(pl));
            },
            opt);
        while (!history.empty() && now - history.begin()->second.at > 1'000'000) history.erase(history.begin());
    };
    auto onNack = [&](int64_t now, const Payload& d) {
        for (size_t off = 0; off + 6 <= d.size(); off += 6) {
            const uint32_t id = uint32_t(d[off]) << 24 | uint32_t(d[off + 1]) << 16 | uint32_t(d[off + 2]) << 8 | d[off + 3];
            const uint16_t index = uint16_t(d[off + 4] << 8 | d[off + 5]);
            auto it = history.find(id);
            if (it == history.end() || now - it->second.at > 500'000) continue;
            auto resend = [&](Payload p) {
                p[16] |= FragmentHeader::kRetransmit;
                sendForward(now, std::move(p));
            };
            if (index == NackItem::kWholeFrame)
                for (const auto& f : it->second.fragments) resend(f);
            else if (index < it->second.fragments.size())
                resend(it->second.fragments[index]);
        }
    };

    // Receiver: the decode loop's timing, as in VideoReceiveStream.
    FrameAssembler a;
    int64_t firstFragment = 0, lastRequest = -1'000'000;
    int recoverTries = 0;
    std::vector<int64_t> latencies;
    std::vector<int64_t> shown;
    const ReceiverTiming timing = receiverTiming(sp.rttUs);
    auto receiverTick = [&](int64_t now) {
        a.setReorderGraceUs(timing.graceUs);
        const auto nacks = a.collectNacks(now, timing.nack);
        if (!nacks.empty()) {
            Payload d;
            for (const auto& n : nacks) {
                d.insert(d.end(), {uint8_t(n.frameId >> 24), uint8_t(n.frameId >> 16), uint8_t(n.frameId >> 8),
                                   uint8_t(n.frameId), uint8_t(n.index >> 8), uint8_t(n.index)});
            }
            sendBack(now, 1, std::move(d));
        }
        for (const auto& f : a.poll(now)) {
            ++r.decoded;
            latencies.push_back(now - captureOf[f.id]);
            shown.push_back(now);
        }
        const bool needKey = a.needKeyframe();
        const bool synced = a.stats().framesReleased > 0;
        if (needKey && firstFragment && (synced || now - firstFragment >= a.reorderGraceUs()) &&
            now - lastRequest >= std::max<int64_t>(100'000, sp.rttUs * 6 / 5 + 10'000)) {
            lastRequest = now;
            const auto good = a.lastReleased();
            if (good && recoverTries < 3) {
                ++recoverTries;
                sendBack(now, 2, {uint8_t(*good >> 24), uint8_t(*good >> 16), uint8_t(*good >> 8), uint8_t(*good)});
            } else {
                sendBack(now, 3, {});
            }
        }
        if (!needKey) recoverTries = 0;
    };

    const int64_t end = int64_t(sp.seconds) * 1'000'000;
    int64_t nextFrame = 0, nextTick = 0;
    while (true) {
        const int64_t evAt = events.empty() ? INT64_MAX : events.top().at;
        const int64_t t = std::min({evAt, nextFrame, nextTick});
        if (t > end + 1'000'000) break;
        if (t == evAt) {
            Event e = std::move(const_cast<Event&>(events.top()));
            events.pop();
            if (e.kind == 0) {
                auto h = FragmentHeader::read(e.data.data(), e.data.size());
                a.insert(*h, e.data.data() + FragmentHeader::kSize, e.data.size() - FragmentHeader::kSize, e.at);
                if (!firstFragment) firstFragment = e.at;
            } else if (e.kind == 1) {
                onNack(e.at, e.data);
            } else if (e.kind == 2) {
                recoverFrom = uint32_t(e.data[0]) << 24 | uint32_t(e.data[1]) << 16 | uint32_t(e.data[2]) << 8 | e.data[3];
            } else {
                forceKey = true;
            }
        } else if (t == nextFrame) {
            if (t <= end) {
                sendFrame(t);
                ++r.frames;
            }
            nextFrame += frameUs;
        } else {
            receiverTick(t);
            nextTick += 1'000;
        }
    }

    // Late: shown more than 50 ms after the path delay, or never (the run
    // drains for 1 s after the last frame).
    const int64_t deadline = oneWay + 50'000;
    uint64_t onTime = 0;
    std::vector<int64_t> sorted = latencies;
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&](double q) {
        return sorted.empty() ? 0.0 : double(sorted[std::min(sorted.size() - 1, size_t(q * double(sorted.size())))]) / 1000.0;
    };
    r.p50 = pct(0.5);
    r.p95 = pct(0.95);
    r.p99 = pct(0.99);
    for (int64_t l : latencies) onTime += l <= deadline;
    r.late = r.frames - std::min(r.frames, onTime);
    r.lost = r.frames - std::min(r.frames, r.decoded);
    double freeze = 0;
    for (size_t i = 1; i < shown.size(); ++i) {
        const int64_t gap = shown[i] - shown[i - 1];
        if (gap > frameUs * 3 / 2) freeze += double(gap - frameUs) / 1000.0;
    }
    r.freezeMsPerMin = freeze * 60.0 / sp.seconds;
    r.overhead = double(sentBytes) / double(nominalBytes) - 1.0;
    return r;
}

struct Summary {
    double overhead = 0, late = 0, lost = 0, freeze = 0, p95 = 0, p99 = 0;
};

Summary runSeeds(SimParams sp, const RateFn& rate, int seeds)
{
    Summary s;
    for (int i = 1; i <= seeds; ++i) {
        sp.seed = uint64_t(i);
        const SimResult r = simulate(sp, rate);
        s.overhead += r.overhead / seeds;
        s.late += double(r.late) / double(r.frames) / seeds;
        s.lost += double(r.lost) / seeds;
        s.freeze += r.freezeMsPerMin / seeds;
        s.p95 += r.p95 / seeds;
        s.p99 += r.p99 / seeds;
    }
    return s;
}

QString line(const char* name, const SimParams& sp, const Summary& s)
{
    return QStringLiteral("%1 rtt %2 ms %3 kbps loss %4% burst %5: overhead %6% late %7% lost %8 freeze %9 ms/min p95 %10 p99 %11")
        .arg(name)
        .arg(sp.rttUs / 1000)
        .arg(sp.kbps)
        .arg(sp.loss * 100, 0, 'f', 1)
        .arg(sp.burst, 0, 'f', 0)
        .arg(s.overhead * 100, 0, 'f', 1)
        .arg(s.late * 100, 0, 'f', 2)
        .arg(s.lost, 0, 'f', 1)
        .arg(s.freeze, 0, 'f', 0)
        .arg(s.p95, 0, 'f', 0)
        .arg(s.p99, 0, 'f', 0);
}

} // namespace

FecPolicyInput input(double loss, int64_t srttUs, int fps, bool key = false, bool recovery = false, int64_t packetUs = 0)
{
    FecPolicyInput in;
    in.packetUs = packetUs;
    in.loss = loss;
    in.srttUs = srttUs;
    in.frameUs = 1'000'000 / fps;
    in.keyframe = key;
    in.recovery = recovery;
    return in;
}

class TestFecPolicy : public QObject {
    Q_OBJECT
private slots:
    void policyTable()
    {
        // Clean path: never FEC.
        QCOMPARE(fecPolicyRate(input(0.0, 80'000, 30)), 0.0);
        QCOMPARE(fecPolicyRate(input(0.001, 2'000, 30, true)), 0.0);
        // LAN (repair within half a frame interval): P frames NACK only;
        // keyframes and recovery frames keep the loss rate.
        QCOMPARE(fecPolicyRate(input(0.01, 2'000, 30)), 0.0);
        QCOMPARE(fecPolicyRate(input(0.01, 2'000, 30, false, false, 1'900)), 0.0); // 2 Mbps, 6 Mbps link
        QCOMPARE(fecPolicyRate(input(0.01, 2'000, 30, true)), autoFecRate(0.01, true));
        QCOMPARE(fecPolicyRate(input(0.01, 2'000, 30, false, true)), autoFecRate(0.01, true));
        // ... not at low rates, where noticing the hole takes 3 fragment gaps
        // (600 kbps on a 1.8 Mbps link: 6.2 ms per packet -> ~32 ms repair) ...
        QCOMPARE(fecPolicyRate(input(0.01, 2'000, 30, false, false, 6'200)), autoFecRate(0.01, false));
        // ... nor at 60 fps (9 ms repair > 8.3 ms) ...
        QCOMPARE(fecPolicyRate(input(0.01, 2'000, 60)), autoFecRate(0.01, false));
        // ... nor once the loss takes the resends too.
        QCOMPARE(fecPolicyRate(input(0.015, 2'000, 30)), 0.0);
        QCOMPARE(fecPolicyRate(input(0.02, 2'000, 30)), autoFecRate(0.02, false));
        QCOMPARE(fecPolicyRate(input(0.15, 2'000, 30)), autoFecRate(0.15, false));
        // 10 ms at 60 fps: 21 ms repair > 16.7 ms frame -> FEC (x1.26).
        QVERIFY(fecPolicyRate(input(0.01, 10'000, 60)) > autoFecRate(0.01, false));
        // 20 ms at 30 fps: 36 ms repair, about a frame interval -> x1.08.
        QCOMPARE(fecPolicyRate(input(0.02, 20'000, 30)), autoFecRate(0.02, false) * 36000.0 / 33333.0);
        // Long RTT: scaled with the repair time in frames, at most x3 and 50%.
        QCOMPARE(fecPolicyRate(input(0.01, 80'000, 30)), 3 * autoFecRate(0.01, false));
        QCOMPARE(fecPolicyRate(input(0.1, 200'000, 30)), 0.5);
        QCOMPARE(fecPolicyRate(input(0.1, 200'000, 30, true)), 0.6);
        // No RTT yet, or no NACK: the loss-only rate.
        QCOMPARE(fecPolicyRate(input(0.02, 0, 30)), autoFecRate(0.02, false));
        FecPolicyInput noNack = input(0.02, 2'000, 30);
        noNack.nack = false;
        QCOMPARE(fecPolicyRate(noNack), autoFecRate(0.02, false));
        // The sender paces while P frames get more than the loss-only rate:
        // not on LAN (keyframes' parity doesn't count), not without loss or
        // NACK, yes once the repair takes longer than a frame interval.
        QVERIFY(!fecPolicyAddsParity(input(0.01, 2'000, 30, true)));
        QVERIFY(!fecPolicyAddsParity(input(0.02, 2'000, 30)));
        QVERIFY(!fecPolicyAddsParity(input(0.001, 80'000, 30)));
        QVERIFY(!fecPolicyAddsParity(noNack));
        QVERIFY(fecPolicyAddsParity(input(0.02, 20'000, 30)));
        QVERIFY(fecPolicyAddsParity(input(0.02, 40'000, 30, false, false, 2'900))); // dsl
        QVERIFY(fecPolicyAddsParity(input(0.01, 80'000, 30)));
    }

    // LAN, 1% random loss: NACK alone repairs every P frame well inside a
    // frame interval, so the parity (>= 1 per block, ~14% on 7-packet
    // frames) is waste.
    void monteCarloLanSavesOverhead()
    {
        SimParams sp;
        sp.rttUs = 2'000;
        sp.loss = 0.01;
        sp.seconds = 30;
        const Summary old = runSeeds(sp, legacyRate, 3), now = runSeeds(sp, policyRate, 3);
        qInfo().noquote() << line("legacy", sp, old);
        qInfo().noquote() << line("policy", sp, now);
        QVERIFY(now.overhead < old.overhead - 0.08);
        QVERIFY(now.late <= old.late + 0.001);
        QVERIFY(now.lost <= old.lost);
        QVERIFY(now.p99 < 1000.0 / sp.fps); // a repair still lands before the next frame
        // The cost: a lossy P frame waits for its resend (~+6 ms p95). Few
        // of those read as a stall (gap > 1.5 frame intervals).
        QVERIFY(now.freeze <= old.freeze + 30);
    }

    // Where NACK alone can't keep up on LAN the policy must keep the old
    // FEC: low rates (3 fragment gaps before a hole is noticed), 60 fps,
    // heavier or bursty loss.
    void monteCarloLanKeepsFecWhereNackIsSlow()
    {
        struct Case {
            int kbps;
            double loss, burst;
            int fps;
        };
        for (const Case c : {Case{600, 0.01, 1, 30}, Case{600, 0.02, 1, 30}, Case{1500, 0.02, 1, 30},
                             Case{2000, 0.02, 3, 30}, Case{2000, 0.05, 3, 30}, Case{2000, 0.08, 1, 30},
                             Case{4000, 0.01, 1, 60}}) {
            SimParams sp;
            sp.rttUs = 2'000;
            sp.kbps = c.kbps;
            sp.loss = c.loss;
            sp.burst = c.burst;
            sp.fps = c.fps;
            sp.seconds = 30;
            const Summary old = runSeeds(sp, legacyRate, 3), now = runSeeds(sp, policyRate, 3);
            qInfo().noquote() << line("legacy", sp, old) << c.fps << "fps";
            qInfo().noquote() << line("policy", sp, now) << c.fps << "fps";
            QVERIFY(now.overhead > old.overhead - 0.01);
            QVERIFY(now.lost <= old.lost * 1.15 + 0.5);
            QVERIFY(now.freeze <= old.freeze * 1.15 + 20);
        }
    }

    // 20 ms RTT at 60 fps: the repair is two frame intervals, so the rate
    // doubles; it must not cost latency.
    void monteCarlo60FpsMidRtt()
    {
        SimParams sp;
        sp.rttUs = 20'000;
        sp.fps = 60;
        sp.kbps = 4000;
        sp.loss = 0.01;
        sp.seconds = 30;
        const Summary old = runSeeds(sp, legacyRate, 3), now = runSeeds(sp, policyRate, 3);
        qInfo().noquote() << line("legacy60", sp, old);
        qInfo().noquote() << line("policy60", sp, now);
        QVERIFY(now.late <= old.late + 0.001);
        QVERIFY(now.freeze <= old.freeze * 1.15 + 20);
        QVERIFY(now.overhead < old.overhead + 0.1);
    }

    // 80 ms RTT, 2% random loss: every frame left to NACK stalls ~1.2 RTT;
    // more parity buys most of that back.
    void monteCarloLongRttCutsLateFrames()
    {
        SimParams sp;
        sp.rttUs = 80'000;
        sp.kbps = 4000;
        sp.loss = 0.02;
        sp.seconds = 30;
        const Summary old = runSeeds(sp, legacyRate, 3), now = runSeeds(sp, policyRate, 3);
        qInfo().noquote() << line("legacy", sp, old);
        qInfo().noquote() << line("policy", sp, now);
        QVERIFY(now.late < old.late / 4);
        QVERIFY(now.freeze < old.freeze / 4);
        QVERIFY(now.p99 < old.p99);
        QVERIFY(now.overhead < 0.35);
    }

    // P2P_FEC_SWEEP=1: the full grid, both policies (~30 min).
    void sweep()
    {
        if (qEnvironmentVariableIsEmpty("P2P_FEC_SWEEP")) QSKIP("set P2P_FEC_SWEEP=1 for the full table");
        for (int64_t rtt : {2'000, 20'000, 80'000})
            for (int kbps : {600, 2000, 4000})
                for (double loss : {0.005, 0.01, 0.02, 0.05, 0.08})
                    for (double burst : {1.0, 3.0}) {
                        SimParams sp;
                        sp.rttUs = rtt;
                        sp.kbps = kbps;
                        sp.loss = loss;
                        sp.burst = burst;
                        qInfo().noquote() << line("legacy", sp, runSeeds(sp, legacyRate, 5));
                        qInfo().noquote() << line("policy", sp, runSeeds(sp, policyRate, 5));
                    }
        for (int64_t rtt : {2'000, 10'000, 20'000, 80'000}) {
            SimParams sp;
            sp.rttUs = rtt;
            sp.fps = 60;
            sp.kbps = 4000;
            sp.loss = 0.01;
            qInfo().noquote() << line("legacy60", sp, runSeeds(sp, legacyRate, 5));
            qInfo().noquote() << line("policy60", sp, runSeeds(sp, policyRate, 5));
        }
    }
};

QTEST_GUILESS_MAIN(TestFecPolicy)
#include "test_fec_policy.moc"
