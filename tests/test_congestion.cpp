// Congestion control: feedback wire format, and the controller driven by a
// simulated bottleneck link (discrete time, 100 us ticks).
#include "net/cc/congestion_controller.h"
#include "net/cc/transport_feedback.h"
#include "video/rate_ladder.h"
#include "video/share_allocator.h"

#include <QTest>

#include <algorithm>
#include <deque>
#include <functional>
#include <random>
#include <unordered_map>

using namespace p2p::net::cc;
using p2p::video::buildLadder;
using p2p::video::RungSelector;

namespace {

// One direction of media over a bottleneck: a drop-tail queue drained at
// |rateBps|, then |delayUs| of propagation. Feedback comes back after
// |delayUs| without queueing. Video is generated as frame bursts at the
// controller's rate (minus audio), paced when the controller asks.
struct LinkSim {
    struct Config {
        int64_t rateBps = 10'000'000;
        int64_t delayUs = 1'000;
        int64_t queueUs = 100'000;     // drop-tail buffer, in drain time
        int64_t ceThresholdUs = 0;     // L4S step marking (0 = no ECN marks)
        double randomLoss = 0.0;
        int fps = 60;
        CongestionController::Config cc;
    };
    struct Window {
        double avgTargetBps = 0, avgQueueUs = 0, maxQueueUs = 0, lossRate = 0;
        uint64_t sent = 0, delivered = 0, ceMarked = 0;
    };

    explicit LinkSim(Config c) : cfg(c), cc(c.cc), rng(42) {}

    Config cfg;
    CongestionController cc;
    FeedbackBuilder rx;
    std::mt19937 rng;
    int64_t now = 1'000'000;
    uint64_t nextPn = 1;
    int64_t linkFreeUs = 0;
    int64_t nextFrameUs = 0, nextAudioUs = 0, nextFeedbackUs = 0, pacerNextUs = 0;
    struct Queued { size_t bytes; uint8_t stream; uint64_t tag; };
    std::deque<Queued> pacerQueue;
    size_t pacerBytes = 0;
    // Optional video source run every tick instead of the built-in one
    // (which sends exactly the controller's video rate); |onDelivered| sees
    // each video packet's tag when it reaches the receiver.
    std::function<void()> source;
    std::function<void(uint64_t tag)> onDelivered;
    struct InFlight { int64_t at; uint64_t pn; uint8_t ecn; uint64_t tag; };
    std::deque<InFlight> inFlight;
    struct Fb { int64_t at; TransportFeedback fb; };
    std::deque<Fb> feedback;
    Window w;
    double sumQueue = 0;
    uint64_t queueSamples = 0, lost = 0, targetSamples = 0;
    double sumTarget = 0;
    // Bottleneck queueing of every audio packet (callers clear it).
    std::vector<int64_t> audioQueueUs;
    // As MediaTransport::setPaceAlways: pace at the controller's rate even
    // without a congestion signal.
    bool paceAlways = false;
    int64_t pacing() const
    {
        const int64_t p = cc.pacingBps(now);
        return p == 0 && paceAlways ? cc.pacingRateBps() : p;
    }

    void enqueue(size_t bytes, uint8_t stream, uint64_t tag)
    {
        pacerQueue.push_back({bytes, stream, tag});
        pacerBytes += bytes;
    }
    // Time the pacer needs to drain what it holds (0 when not pacing).
    int64_t pacerQueueUs() const
    {
        const int64_t pace = pacing();
        return pace ? int64_t(double(pacerBytes) * 8e6 / double(pace)) : 0;
    }

    void send(size_t bytes, uint8_t stream, uint64_t tag = 0)
    {
        const uint64_t pn = nextPn++;
        cc.onPacketSent(pn, now, bytes, stream);
        ++w.sent;
        if (cfg.randomLoss > 0 && std::uniform_real_distribution<>(0, 1)(rng) < cfg.randomLoss) {
            ++lost;
            return;
        }
        const int64_t start = std::max(now, linkFreeUs);
        const int64_t queued = start - now;
        if (queued > cfg.queueUs) {
            ++lost;
            return;
        }
        linkFreeUs = start + int64_t(double(bytes) * 8e6 / double(cfg.rateBps));
        const int64_t twoPackets = int64_t(2 * 1468 * 8e6 / double(cfg.rateBps));
        const bool ce = cfg.ceThresholdUs > 0 && queued > std::max(cfg.ceThresholdUs, twoPackets);
        if (ce) ++w.ceMarked;
        if (stream == 0) audioQueueUs.push_back(queued);
        inFlight.push_back({linkFreeUs + cfg.delayUs, pn, uint8_t(ce ? 3 : 1), tag});
        sumQueue += double(queued);
        w.maxQueueUs = std::max(w.maxQueueUs, double(queued));
        ++queueSamples;
    }

    void step()
    {
        if (now >= nextAudioUs) {
            send(120, 0);
            nextAudioUs = now + 10'000;
        }
        if (source) {
            source();
        } else if (now >= nextFrameUs) {
            const double videoBps = std::max(0.0, double(cc.targetBps() - cc.streamBps(0)));
            size_t bytes = size_t(videoBps / 8.0 / cfg.fps);
            while (bytes > 0) {
                const size_t n = std::min<size_t>(bytes, 1200);
                enqueue(n + 40, 1, 0);
                bytes -= n;
            }
            nextFrameUs = now + 1'000'000 / cfg.fps;
        }
        const int64_t pace = pacing();
        while (!pacerQueue.empty() && (pace == 0 || pacerNextUs <= now)) {
            const Queued q = pacerQueue.front();
            pacerQueue.pop_front();
            pacerBytes -= q.bytes;
            const size_t n = q.bytes;
            send(n, q.stream, q.tag);
            if (pace) pacerNextUs = std::max(pacerNextUs, now - 1'000) + int64_t(double(n) * 8e6 / double(pace));
        }
        while (!inFlight.empty() && inFlight.front().at <= now) {
            rx.onPacket(inFlight.front().pn, now, inFlight.front().ecn);
            if (onDelivered && inFlight.front().tag) onDelivered(inFlight.front().tag);
            ++w.delivered;
            inFlight.pop_front();
        }
        if (now >= nextFeedbackUs && rx.hasNew()) {
            if (auto fb = rx.build(now, TransportFeedback::maxEntries(1400))) feedback.push_back({now + cfg.delayUs, *fb});
            nextFeedbackUs = now + 10'000;
        }
        while (!feedback.empty() && feedback.front().at <= now) {
            cc.onFeedback(feedback.front().fb, now);
            feedback.pop_front();
        }
        sumTarget += double(cc.targetBps());
        ++targetSamples;
        now += 100;
    }

    // Runs for |us| and returns stats for that stretch only.
    Window run(int64_t us)
    {
        w = {};
        sumQueue = sumTarget = 0;
        queueSamples = targetSamples = lost = 0;
        const int64_t end = now + us;
        while (now < end) step();
        w.avgTargetBps = targetSamples ? sumTarget / double(targetSamples) : 0;
        w.avgQueueUs = queueSamples ? sumQueue / double(queueSamples) : 0;
        w.lossRate = w.sent ? double(lost) / double(w.sent) : 0;
        return w;
    }
};

void report(const char* label, const LinkSim& s, const LinkSim::Window& w)
{
    const auto st = s.cc.stats(s.now);
    qInfo("%s: target avg %.2f Mbps (now %.2f), queue avg %.1f ms max %.1f ms, loss %.2f%%, ce %llu, "
          "events delay %llu loss %llu ce %llu, srtt %.1f ms",
          label, w.avgTargetBps / 1e6, double(st.targetBps) / 1e6, w.avgQueueUs / 1000, w.maxQueueUs / 1000,
          w.lossRate * 100, (unsigned long long)w.ceMarked, (unsigned long long)st.delayEvents,
          (unsigned long long)st.lossEvents, (unsigned long long)st.ceEvents, double(st.srttUs) / 1000);
}

// Camera + screen share over one bottleneck, with a simple encoder model per
// stream: each frame is its rung's rate / fps (x4 for a keyframe, which a
// resolution change costs), frames are skipped while the pacer holds more
// than 1.5 frame intervals, and each stream's rung follows its share of the
// controller's video budget through its own RungSelector. The screen follows
// a script of phases: idle (a ~150-byte repeat once a second), typing (a
// change every 200 ms) and motion (every frame at the rung rate); the first
// change after idle costs 3x a frame. |cameraFill| scales the camera's
// frames below its rung (VideoToolbox on a still camera scene undershoots
// its target, measured ~0.6x), which leaves the controller app limited.
struct SplitSim {
    enum class Screen { Idle, Typing, Motion };
    struct Phase { Screen mode; int64_t us; };
    // Share of the video budget for stream 0 (camera) / 1 (screen), and what
    // each stream sent: the policy under test.
    std::function<double(int stream, int64_t nowUs)> share;
    std::function<void(int stream, size_t bytes, double videoBps, int64_t nowUs)> sent = [](int, size_t, double, int64_t) {};

    struct Encoder {
        Encoder(std::vector<p2p::video::Rung> l, int f) : ladder(std::move(l)), fps(f) {}
        RungSelector ladder;
        int fps;
        int w = 0, h = 0;
        int64_t nextUs = 0;
        uint64_t frames = 0, keyframes = 0, skipped = 0;
    };
    struct Result {
        double idleCameraKbps = 0, idleCameraHeight = 0; // mean over camera frames while the screen idles
        uint64_t cameraSwitches = 0, cameraKeyframes = 0, screenSwitches = 0, skipped = 0;
        double wakeMaxMs = 0, wakeMeanMs = 0;     // first changed screen frame after idle: enqueued -> all delivered
        double screenMeanMs = 0, screenP95Ms = 0; // every changed screen frame
        int wakeLost = 0;
        double maxQueueMs = 0, lossRate = 0;
        // What video bursts do to audio at the bottleneck: its queueing, and
        // a model of audio::JitterBuffer (depth = p95 of the last 2 s + 2 ms):
        // mean depth, and packets later than it (a concealment or a boost).
        double audioP99Ms = 0, audioDepthMs = 0, audioLatePct = 0;
    };

    explicit SplitSim(int64_t linkBps, double fill = 1.0)
        : cameraFill(fill), sim(config(linkBps)), camera(buildLadder(12000, 300, 1280, 720, 30), 30),
          screen(buildLadder(10000, 300, 1920, 1080, 10), 30)
    {
        sim.source = [this] { tick(); };
        sim.onDelivered = [this](uint64_t tag) { delivered(tag); };
    }

    static LinkSim::Config config(int64_t linkBps)
    {
        LinkSim::Config c;
        c.rateBps = linkBps;
        c.delayUs = 10'000;
        c.cc.maxBps = int64_t(12000 + 10000) * 1250 + 150'000; // as MediaSession sets it
        c.cc.minBps = 300'000 + 80'000;
        return c;
    }

    Result run(const std::vector<Phase>& warmup, const std::vector<Phase>& script)
    {
        measuring = false;
        for (const auto& p : warmup) runPhase(p);
        measuring = true;
        const uint64_t camSw0 = camera.ladder.switches(), scrSw0 = screen.ladder.switches();
        const uint64_t camKey0 = camera.keyframes, skip0 = camera.skipped + screen.skipped;
        sim.w = {};
        sim.lost = 0;
        sim.audioQueueUs.clear();
        for (const auto& p : script) runPhase(p);
        Result r;
        r.idleCameraKbps = idleSamples ? idleKbpsSum / double(idleSamples) : 0;
        r.idleCameraHeight = idleSamples ? idleHeightSum / double(idleSamples) : 0;
        r.cameraSwitches = camera.ladder.switches() - camSw0;
        r.screenSwitches = screen.ladder.switches() - scrSw0;
        r.cameraKeyframes = camera.keyframes - camKey0;
        r.skipped = camera.skipped + screen.skipped - skip0;
        for (double ms : wakeMs) {
            r.wakeMaxMs = std::max(r.wakeMaxMs, ms);
            r.wakeMeanMs += ms / double(wakeMs.size());
        }
        r.wakeLost = wakes - int(wakeMs.size());
        if (!screenMs.empty()) {
            for (double ms : screenMs) r.screenMeanMs += ms / double(screenMs.size());
            auto v = screenMs;
            std::sort(v.begin(), v.end());
            r.screenP95Ms = v[size_t(double(v.size() - 1) * 0.95)];
        }
        r.maxQueueMs = sim.w.maxQueueUs / 1000;
        r.lossRate = sim.w.sent ? double(sim.lost) / double(sim.w.sent) : 0;
        audioStats(r);
        return r;
    }

    double cameraFill;
    LinkSim sim;
    Encoder camera, screen;

private:
    struct Pending { int64_t enqueuedUs; int packets; bool wake; };
    std::unordered_map<uint64_t, Pending> pending;
    uint64_t nextTag = 1;
    Screen mode = Screen::Motion;
    bool measuring = false, wakePending = false;
    double idleKbpsSum = 0, idleHeightSum = 0;
    uint64_t idleSamples = 0;
    int wakes = 0;
    std::vector<double> wakeMs, screenMs;

    void audioStats(Result& r) const
    {
        std::vector<double> ms;
        for (int64_t q : sim.audioQueueUs) ms.push_back(double(q) / 1000.0);
        if (ms.empty()) return;
        auto sorted = ms;
        std::sort(sorted.begin(), sorted.end());
        r.audioP99Ms = sorted[size_t(double(sorted.size() - 1) * 0.99)];
        constexpr size_t kWindow = 200; // 2 s of 10 ms packets
        uint64_t late = 0, n = 0;
        double depthSum = 0;
        std::vector<double> w;
        for (size_t i = kWindow; i < ms.size(); ++i) {
            w.assign(ms.begin() + std::ptrdiff_t(i - kWindow), ms.begin() + std::ptrdiff_t(i));
            std::nth_element(w.begin(), w.begin() + std::ptrdiff_t(kWindow * 95 / 100), w.end());
            const double depth = w[kWindow * 95 / 100] + 2.0;
            depthSum += depth;
            ++n;
            if (ms[i] > depth) ++late;
        }
        if (n) {
            r.audioDepthMs = depthSum / double(n);
            r.audioLatePct = 100.0 * double(late) / double(n);
        }
    }

    void runPhase(const Phase& p)
    {
        if (mode == Screen::Idle && p.mode != Screen::Idle) wakePending = true;
        mode = p.mode;
        const int64_t end = sim.now + p.us;
        while (sim.now < end) sim.step();
    }

    void delivered(uint64_t tag)
    {
        auto it = pending.find(tag);
        if (it == pending.end()) return;
        if (--it->second.packets > 0) return;
        const double ms = double(sim.now - it->second.enqueuedUs) / 1000.0;
        if (measuring) {
            screenMs.push_back(ms);
            if (it->second.wake) wakeMs.push_back(ms);
        }
        pending.erase(it);
    }

    void tick()
    {
        const int64_t now = sim.now;
        if (now >= camera.nextUs) {
            frame(camera, 0, false, 1.0, false);
            camera.nextUs = now + 1'000'000 / camera.fps;
            if (measuring && mode == Screen::Idle) {
                idleKbpsSum += camera.ladder.rung().kbps;
                idleHeightSum += camera.h;
                ++idleSamples;
            }
        }
        if (now >= screen.nextUs) {
            int64_t interval = 1'000'000 / screen.fps;
            bool repeat = false;
            switch (mode) {
            case Screen::Idle: repeat = true; interval = 1'000'000; break;
            case Screen::Typing: interval = 200'000; break;
            case Screen::Motion: break;
            }
            const bool wake = wakePending && !repeat;
            if (frame(screen, 1, repeat, wake ? 3.0 : 1.0, wake) && wake) wakePending = false;
            screen.nextUs = now + interval;
        }
    }

    bool frame(Encoder& e, int stream, bool repeat, double scale, bool wake)
    {
        const int64_t now = sim.now;
        const double videoBps = std::max(0.0, double(sim.cc.targetBps() - sim.cc.streamBps(0)));
        e.ladder.update(videoBps * share(stream, now) / 1000.0, now);
        if (sim.pacerQueueUs() > 1'500'000 / e.fps) {
            ++e.skipped;
            return false;
        }
        const auto& r = e.ladder.rung();
        const double frameBytes = double(r.kbps) * 125.0 / e.fps;
        size_t bytes = repeat ? 150 : size_t(frameBytes * scale * (stream == 0 ? cameraFill : 1.0));
        if (r.width != e.w || r.height != e.h) { // (re-)open at a new size: IDR
            e.w = r.width;
            e.h = r.height;
            bytes = size_t(std::max(double(bytes), frameBytes) * 4);
            ++e.keyframes;
            repeat = false;
        }
        ++e.frames;
        sent(stream, bytes, videoBps, now);
        const uint64_t tag = stream == 1 && !repeat ? nextTag++ : 0;
        int packets = 0;
        for (size_t left = bytes; left > 0;) {
            const size_t n = std::min<size_t>(left, 1200);
            sim.enqueue(n + 40, uint8_t(stream + 1), tag);
            left -= n;
            ++packets;
        }
        if (tag) {
            pending[tag] = {now, packets, wake};
            if (wake && measuring) ++wakes;
        }
        return true;
    }
};

void reportSplit(const char* label, const SplitSim::Result& r)
{
    qInfo("%s: camera while screen idle %.0f kbps / %.0f lines | switches camera %llu screen %llu, camera keyframes "
          "%llu, skipped %llu | screen wake frame mean %.1f max %.1f ms (lost %d), screen frames mean %.1f p95 %.1f ms "
          "| queue max %.1f ms, loss %.2f%% | audio queue p99 %.1f ms, jitter buffer %.1f ms, late %.2f%%",
          label, r.idleCameraKbps, r.idleCameraHeight, (unsigned long long)r.cameraSwitches,
          (unsigned long long)r.screenSwitches, (unsigned long long)r.cameraKeyframes, (unsigned long long)r.skipped,
          r.wakeMeanMs, r.wakeMaxMs, r.wakeLost, r.screenMeanMs, r.screenP95Ms, r.maxQueueMs, r.lossRate * 100,
          r.audioP99Ms, r.audioDepthMs, r.audioLatePct);
}

// A shared screen that mostly sits still: slide flips, some typing, a short
// video.
std::vector<SplitSim::Phase> shareScript()
{
    using S = SplitSim::Screen;
    return {{S::Idle, 30'000'000}, {S::Motion, 1'000'000}, {S::Idle, 30'000'000}, {S::Typing, 5'000'000},
            {S::Idle, 30'000'000}, {S::Motion, 10'000'000}, {S::Idle, 20'000'000}, {S::Typing, 2'000'000},
            {S::Idle, 4'000'000},  {S::Typing, 2'000'000}, {S::Idle, 20'000'000}};
}

} // namespace

class TestCongestion : public QObject {
    Q_OBJECT
private slots:
    void feedbackRoundTrip()
    {
        FeedbackBuilder b;
        b.onPacket(10, 1'000'000, 1);
        b.onPacket(12, 1'000'500, 3);
        b.onPacket(11, 1'001'000, 0); // reordered
        QVERIFY(b.hasNew());
        auto fb = b.build(1'010'000, 100);
        QVERIFY(fb);
        QCOMPARE(fb->basePn, 10u);
        QCOMPARE(fb->entries.size(), size_t(3));
        uint8_t buf[1400];
        const size_t n = fb->serialize(buf, sizeof(buf));
        QCOMPARE(n, TransportFeedback::kHeaderSize + 6);
        auto p = TransportFeedback::parse(buf, n);
        QVERIFY(p);
        QCOMPARE(p->reportUs, 1'010'000);
        QVERIFY(p->entries[0].received && p->entries[1].received && p->entries[2].received);
        QCOMPARE(p->entries[1].ecn, uint8_t(0));
        QCOMPARE(p->entries[2].ecn, uint8_t(3));
        QVERIFY(std::abs(p->entries[0].arrivalUs - 1'000'000) <= 32);
        QVERIFY(std::abs(p->entries[1].arrivalUs - 1'001'000) <= 32);
        QVERIFY(!b.hasNew());

        // Next report: a gap at 14, and the overlap repeats 10..12.
        b.onPacket(13, 1'020'000, 1);
        b.onPacket(15, 1'021'000, 1);
        fb = b.build(1'030'000, 100);
        QCOMPARE(fb->basePn, 10u);
        QCOMPARE(fb->entries.size(), size_t(6));
        QVERIFY(fb->entries[3].received);
        QVERIFY(!fb->entries[4].received);
        QVERIFY(fb->entries[5].received);

        // Capped report keeps the newest packets.
        for (uint64_t pn = 16; pn < 500; ++pn) b.onPacket(pn, 1'040'000, 1);
        fb = b.build(1'050'000, 100);
        QCOMPARE(fb->entries.size(), size_t(100));
        QCOMPARE(fb->basePn, 400u);

        QVERIFY(!TransportFeedback::parse(buf, 10));
    }

    void controllerAcksAndDetectsLoss()
    {
        CongestionController cc;
        for (uint64_t pn = 1; pn <= 20; ++pn) cc.onPacketSent(pn, 1'000'000 + int64_t(pn) * 100, 1000, 1);
        TransportFeedback fb;
        fb.reportUs = 5'000'000;
        fb.basePn = 1;
        for (uint64_t pn = 1; pn <= 20; ++pn) {
            FeedbackEntry e;
            e.pn = pn;
            e.received = pn != 5;
            e.arrivalUs = 4'990'000 + int64_t(pn) * 100;
            fb.entries.push_back(e);
        }
        cc.onFeedback(fb, 1'012'000);
        auto s = cc.stats(1'012'000);
        QCOMPARE(s.acked, 19u);
        QCOMPARE(s.lost, 1u);
        QVERIFY(s.srttUs > 0 && s.srttUs < 20'000);
        // The "lost" packet turns up in an overlapping report: reordering.
        fb.entries[4].received = true;
        cc.onFeedback(fb, 1'013'000);
        s = cc.stats(1'013'000);
        QCOMPARE(s.lost, 0u);
        QCOMPARE(s.spuriousLost, 1u);
        QCOMPARE(s.acked, 20u);
    }

    void convergesToBottleneck()
    {
        LinkSim::Config c;
        c.rateBps = 6'000'000;
        c.delayUs = 2'000;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        report("6M start", s, s.run(3'000'000));
        const auto w = s.run(10'000'000);
        report("6M steady", s, w);
        QVERIFY2(w.avgTargetBps > 0.6 * c.rateBps && w.avgTargetBps < 1.05 * c.rateBps,
                 qPrintable(QString::number(w.avgTargetBps)));
        QVERIFY2(w.avgQueueUs < 25'000, qPrintable(QString::number(w.avgQueueUs)));
        QVERIFY(w.lossRate < 0.01);
        QVERIFY(s.cc.pacingBps(s.now) > 0); // bottleneck seen: pacing on
    }

    void followsCapacityChanges()
    {
        LinkSim::Config c;
        c.rateBps = 10'000'000;
        c.delayUs = 5'000;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        s.run(8'000'000);
        s.cfg.rateBps = 3'000'000;
        auto w = s.run(2'000'000);
        report("drop to 3M (first 2 s)", s, w);
        QVERIFY2(s.cc.targetBps() < 3'300'000, qPrintable(QString::number(s.cc.targetBps())));
        w = s.run(8'000'000);
        report("3M steady", s, w);
        QVERIFY(w.avgQueueUs < 25'000);
        s.cfg.rateBps = 10'000'000;
        w = s.run(15'000'000);
        report("back to 10M (15 s)", s, w);
        QVERIFY2(s.cc.targetBps() > 6'000'000, qPrintable(QString::number(s.cc.targetBps())));
    }

    void l4sKeepsQueueShort()
    {
        LinkSim::Config c;
        c.rateBps = 6'000'000;
        c.delayUs = 2'000;
        c.ceThresholdUs = 2'000;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        s.run(3'000'000);
        const auto w = s.run(10'000'000);
        report("L4S 6M", s, w);
        QVERIFY(w.ceMarked > 0);
        QVERIFY(s.cc.stats(s.now).ceEvents > 0);
        QVERIFY2(w.avgTargetBps > 0.55 * c.rateBps, qPrintable(QString::number(w.avgTargetBps)));
        QVERIFY2(w.avgQueueUs < 10'000, qPrintable(QString::number(w.avgQueueUs)));
        QCOMPARE(w.lossRate, 0.0);
    }

    void randomLossIsNotCongestion()
    {
        LinkSim::Config c;
        c.rateBps = 100'000'000; // never the bottleneck
        c.randomLoss = 0.05;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        const auto w = s.run(10'000'000);
        report("5% random loss, fat pipe", s, w);
        QVERIFY2(s.cc.targetBps() >= 11'000'000, qPrintable(QString::number(s.cc.targetBps())));
        QVERIFY(s.cc.stats(s.now).lossRate > 0.02);
        QCOMPARE(s.cc.pacingBps(s.now), int64_t(0)); // no bottleneck: bursts
    }

    void rampsUpFromLowStart()
    {
        LinkSim::Config c;
        c.rateBps = 50'000'000;
        c.cc.maxBps = 12'000'000;
        c.cc.startBps = 500'000;
        LinkSim s(c);
        s.run(10'000'000);
        report("ramp from 0.5M", s, s.run(1'000'000));
        QVERIFY2(s.cc.targetBps() >= 11'000'000, qPrintable(QString::number(s.cc.targetBps())));
    }

    void ladderShape()
    {
        const auto l = buildLadder(12000, 300, 1920, 1080, 60);
        QVERIFY(l.size() >= 8);
        QCOMPARE(l.front().kbps, 12000);
        QCOMPARE(l.front().width, 1920);
        QCOMPARE(l.front().height, 1080);
        QCOMPARE(l.back().kbps, 300);
        for (size_t i = 1; i < l.size(); ++i) {
            QVERIFY(l[i].kbps < l[i - 1].kbps);
            QVERIFY(l[i].width <= l[i - 1].width);
            QVERIFY(l[i].width % 2 == 0 && l[i].height % 2 == 0);
        }
        QVERIFY(l.back().width < 1920); // low rates drop resolution
        // A rate fixed at or below the minimum is a one-rung ladder.
        QCOMPARE(buildLadder(300, 300, 640, 360, 30).size(), size_t(1));
    }

    void selectorHysteresis()
    {
        RungSelector s(buildLadder(8000, 300, 1280, 720, 30)); // 8000, 5600, 3920, ...
        int64_t t = 1'000'000;
        // Slightly short: waits 300 ms before stepping down.
        QVERIFY(!s.update(7500, t));
        QVERIFY(!s.update(7500, t + 200'000));
        QVERIFY(s.update(7500, t + 300'000));
        QCOMPARE(s.rung().kbps, 5600);
        // Far short: steps straight down to what fits.
        t += 1'000'000;
        QVERIFY(s.update(2000, t));
        QVERIFY(s.rung().kbps <= 2000);
        const int low = s.index();
        // Plenty of room: one rung up after 2 s, not before.
        t += 1'000'000;
        QVERIFY(!s.update(20000, t));
        QVERIFY(!s.update(20000, t + 1'900'000));
        QVERIFY(s.update(20000, t + 2'000'000));
        QCOMPARE(s.index(), low - 1);
        // Room that doesn't cover the next rung with 10% headroom: stay.
        t += 3'000'000;
        const double next = s.ladder()[size_t(s.index() - 1)].kbps;
        QVERIFY(!s.update(next * 1.05, t));
        QVERIFY(!s.update(next * 1.05, t + 5'000'000));
        QCOMPARE(s.switches(), 3u);
    }

    void selectorBacksOffFailedProbes()
    {
        RungSelector s(buildLadder(8000, 300, 1280, 720, 30)); // 8000, 5600, 3920, 2744, 1921, 1345, ...
        int64_t t = 1'000'000;
        auto feed = [&](double kbps, int64_t forUs) {
            for (int64_t end = t + forUs; t < end; t += 33'000) s.update(kbps, t);
        };
        feed(1500, 2'000'000); // settle on 1345
        QCOMPARE(s.rung().kbps, 1345);
        const auto good = s.index();
        // Room appears: probe 1921 after 2 s.
        feed(2200, 2'100'000);
        QCOMPARE(s.rung().kbps, 1921);
        // The probe overloads the link; the controller's cut overshoots to
        // 1000 for a moment (< 0.8 x 1345 but not severe): back to 1345 only.
        feed(1000, 1'000'000);
        QCOMPARE(s.index(), good);
        QCOMPARE(s.failedProbes(), 1u);
        // Room again right away: no retry of 1921 for 10 s.
        feed(2200, 9'000'000);
        QCOMPARE(s.rung().kbps, 1345);
        feed(2200, 3'500'000);
        QCOMPARE(s.rung().kbps, 1921); // retried after the 10 s hold + the usual 2 s of room
        // Fails again: now held for 20 s.
        feed(1000, 500'000);
        QCOMPARE(s.index(), good);
        feed(2200, 15'000'000);
        QCOMPARE(s.rung().kbps, 1345);
        feed(2200, 8'000'000);
        QCOMPARE(s.rung().kbps, 1921);
        // This time it holds for 10 s: success, later probes higher are allowed.
        feed(2200, 10'500'000);
        QCOMPARE(s.rung().kbps, 1921);
        QCOMPARE(s.failedProbes(), 2u);
        // A severe drop still goes straight down past the previous rung.
        feed(400, 300'000);
        QVERIFY(s.rung().kbps <= 400);
    }

    void shareAllocatorLendsIdleScreen()
    {
        using p2p::video::ShareAllocator;
        using St = ShareAllocator::Stream;
        ShareAllocator a;
        const double bps = 2'800'000;
        int64_t t = 1'000'000;
        // One stream alone gets everything.
        a.setSending(true, false, t);
        QCOMPARE(a.share(St::Camera, t), 1.0);
        // Screen starts: busy at first, the fixed split.
        a.setSending(true, true, t);
        QCOMPARE(a.share(St::Camera, t), 0.35);
        QCOMPARE(a.share(St::Screen, t), 0.65);
        // Idle repeats only: lent after the quiet spell, not before.
        for (int i = 1; i <= 4; ++i) {
            a.onSent(St::Screen, 150, bps, t + i * 1'000'000);
            QCOMPARE(a.share(St::Camera, t + i * 1'000'000 + 1), i < 3 ? 0.35 : 0.75);
            QCOMPARE(a.lending(t + i * 1'000'000 + 1), i >= 3);
        }
        t += 4'000'000;
        QCOMPARE(a.share(St::Screen, t), 0.65); // the screen's own share never sags
        // Lent: camera + the screen's reserve leave the headroom unlent.
        QCOMPARE(a.share(St::Camera, t) + 0.15, 0.9);
        // A changed frame (a slide flip): given back at once.
        a.onSent(St::Screen, 20'000, bps, t);
        QCOMPARE(a.share(St::Camera, t), 0.35);
        QVERIFY(!a.lending(t));
        QCOMPARE(a.share(St::Camera, t + 2'900'000), 0.35);
        QCOMPARE(a.share(St::Camera, t + 3'000'000), 0.75);
        t += 3'000'000;
        // Small changes the reserve carries (cursor blink): still lent.
        a.onSent(St::Screen, 600, bps, t);
        QCOMPARE(a.share(St::Camera, t), 0.75);
        // Many small changes: their rate wakes the screen.
        for (int i = 1; i <= 30; ++i) a.onSent(St::Screen, 1500, bps, t + i * 33'000);
        QCOMPARE(a.share(St::Camera, t + 1'000'000), 0.35);
        // Screen stops: the camera alone again; restarting is busy again.
        a.setSending(true, false, t + 5'000'000);
        QCOMPARE(a.share(St::Camera, t + 5'000'000), 1.0);
        QVERIFY(!a.lending(t + 5'000'000));
        a.setSending(true, true, t + 10'000'000);
        QCOMPARE(a.share(St::Camera, t + 10'000'000), 0.35);
    }

    // Camera + mostly idle screen share on a tight link: the fixed 65/35
    // split vs the allocator lending the idle screen's budget to the camera.
    // Also with a camera that undershoots its rung (as VideoToolbox does on
    // a still scene), where the controller stays app limited.
    void splitWhileScreenIdles()
    {
        for (double fill : {1.0, 0.6})
            for (int64_t link : {3'000'000, 6'000'000}) {
                const QString at = QStringLiteral(", %1 Mbps, camera fill %2").arg(double(link) / 1e6).arg(fill);
                const auto b = runSplit(link, shareScript(), Split::Static, fill);
                reportSplit(qPrintable(QStringLiteral("static split") + at), b);
                const auto u = runSplit(link, shareScript(), Split::AllocatorUnpaced, fill);
                reportSplit(qPrintable(QStringLiteral("allocator, unpaced") + at), u);
                const auto a = runSplit(link, shareScript(), Split::Allocator, fill);
                reportSplit(qPrintable(QStringLiteral("allocator") + at), a);
                // More camera while the screen idles...
                QVERIFY2(a.idleCameraKbps > 1.2 * b.idleCameraKbps, qPrintable(QString::number(a.idleCameraKbps)));
                QVERIFY(a.idleCameraHeight >= b.idleCameraHeight - 10);
                // ...without hurting the screen or the link when it wakes...
                QCOMPARE(a.lossRate, 0.0);
                QCOMPARE(a.wakeLost, 0);
                QVERIFY2(a.wakeMaxMs < b.wakeMaxMs + 25, qPrintable(QString::number(a.wakeMaxMs)));
                QVERIFY2(a.screenP95Ms < b.screenP95Ms * 1.2 + 2, qPrintable(QString::number(a.screenP95Ms)));
                QVERIFY2(a.maxQueueMs < b.maxQueueMs + 15, qPrintable(QString::number(a.maxQueueMs)));
                QVERIFY(a.skipped == 0);
                // The price: about a keyframe each way per long idle spell (5 here).
                QVERIFY2(a.cameraKeyframes <= b.cameraKeyframes + 10, qPrintable(QString::number(a.cameraKeyframes)));
                // ...or audio: the lent camera's bigger bursts, unpaced, queue
                // audio at the bottleneck (a deeper jitter buffer, late
                // packets); paced, audio is no worse than with the static split.
                if (fill == 1.0)
                    QVERIFY2(u.audioDepthMs > b.audioDepthMs + 1.0 || u.audioLatePct > b.audioLatePct + 0.2,
                             qPrintable(QString::number(u.audioDepthMs)));
                QVERIFY2(a.audioDepthMs < b.audioDepthMs + 1.5, qPrintable(QString::number(a.audioDepthMs)));
                QVERIFY2(a.audioP99Ms < b.audioP99Ms + 2.0, qPrintable(QString::number(a.audioP99Ms)));
                QVERIFY2(a.audioLatePct < b.audioLatePct + 0.2, qPrintable(QString::number(a.audioLatePct)));
            }
        // Typing alone keeps the screen busy: nothing is lent, same as before.
        using S = SplitSim::Screen;
        const std::vector<SplitSim::Phase> typing{{S::Typing, 60'000'000}};
        const auto b = runSplit(3'000'000, typing, Split::Static), a = runSplit(3'000'000, typing, Split::Allocator);
        reportSplit("typing, static", b);
        reportSplit("typing, allocator", a);
        QCOMPARE(a.cameraSwitches, b.cameraSwitches);
        QCOMPARE(a.cameraKeyframes, b.cameraKeyframes);
        QCOMPARE(a.screenMeanMs, b.screenMeanMs);
    }

private:
    enum class Split { Static, Allocator, AllocatorUnpaced };
    static SplitSim::Result runSplit(int64_t linkBps, const std::vector<SplitSim::Phase>& script, Split split,
                                     double fill = 1.0)
    {
        using p2p::video::ShareAllocator;
        using St = ShareAllocator::Stream;
        SplitSim s(linkBps, fill);
        ShareAllocator alloc;
        alloc.setSending(true, true, s.sim.now);
        if (split != Split::Static) {
            const bool pace = split == Split::Allocator;
            s.share = [&, pace](int stream, int64_t now) {
                // As VideoSendStream: the camera paces while it is lent.
                if (stream == 0) s.sim.paceAlways = pace && alloc.lending(now);
                return alloc.share(stream ? St::Screen : St::Camera, now);
            };
            s.sent = [&](int stream, size_t bytes, double videoBps, int64_t now) {
                alloc.onSent(stream ? St::Screen : St::Camera, bytes, videoBps, now);
            };
        } else {
            s.share = [](int stream, int64_t) { return stream == 0 ? 0.35 : 0.65; };
        }
        return s.run({{SplitSim::Screen::Motion, 15'000'000}}, script);
    }
};

QTEST_GUILESS_MAIN(TestCongestion)
#include "test_congestion.moc"
