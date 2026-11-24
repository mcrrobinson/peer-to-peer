// Congestion control: feedback wire format, and the controller driven by a
// simulated bottleneck link (discrete time, 100 us ticks).
#include "net/cc/congestion_controller.h"
#include "net/cc/transport_feedback.h"
#include "video/rate_ladder.h"

#include <QTest>

#include <algorithm>
#include <deque>
#include <functional>
#include <memory>
#include <random>
#include <vector>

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
        // Video from a model encoder behind a RungSelector instead of
        // exactly the controller's rate (VideoSendStream's loop, simplified).
        struct Encoder {
            bool on = false;
            int maxKbps = 4000, minKbps = 300, width = 1280, height = 720;
            double undershoot = 1.0;   // output / rung once rate control has settled
            int64_t lagUs = 1'000'000; // rate control follows a new target this slowly
            double keyX = 4.0;         // keyframe size in P frames (sent on a size change)
            bool fill = true;          // fill probes: top up with parity before a step up
        } enc;
    };
    struct Window {
        double avgTargetBps = 0, avgQueueUs = 0, maxQueueUs = 0, lossRate = 0;
        uint64_t sent = 0, delivered = 0, ceMarked = 0;
        double p95QueueUs = 0, avgRungKbps = 0, minRungKbps = 0, videoBps = 0, padBps = 0;
        uint64_t switches = 0, skipped = 0;
    };

    explicit LinkSim(Config c) : cfg(c), cc(c.cc), rng(42)
    {
        if (cfg.enc.on) {
            sel = std::make_unique<RungSelector>(
                buildLadder(cfg.enc.maxKbps, cfg.enc.minKbps, cfg.enc.width, cfg.enc.height, cfg.fps));
            encBps = cfg.enc.undershoot * sel->rung().kbps * 1000.0;
            sel->setFillProbes(cfg.enc.fill);
        }
    }

    Config cfg;
    CongestionController cc;
    FeedbackBuilder rx;
    std::mt19937 rng;
    int64_t now = 1'000'000;
    uint64_t nextPn = 1;
    int64_t linkFreeUs = 0;
    int64_t nextFrameUs = 0, nextAudioUs = 0, nextFeedbackUs = 0, pacerNextUs = 0;
    std::deque<size_t> pacerQueue;
    struct InFlight { int64_t at; uint64_t pn; uint8_t ecn; };
    std::deque<InFlight> inFlight;
    struct Fb { int64_t at; TransportFeedback fb; };
    std::deque<Fb> feedback;
    Window w;
    double sumQueue = 0;
    uint64_t queueSamples = 0, lost = 0, targetSamples = 0;
    double sumTarget = 0;
    std::vector<int64_t> queued;
    // Model encoder state.
    std::unique_ptr<RungSelector> sel;
    double encBps = 0, sumRung = 0, minRung = 0;
    uint64_t rungSamples = 0, videoBytes = 0, padBytes = 0, skipped = 0, switches0 = 0;
    int encW = 0;
    uint64_t ccEvents = 0;

    void queueVideo(size_t bytes, bool pad)
    {
        while (bytes > 0) {
            const size_t n = std::min<size_t>(bytes, 1200);
            pacerQueue.push_back(n + 40);
            (pad ? padBytes : videoBytes) += n + 40;
            bytes -= n;
        }
    }

    void encodeFrame()
    {
        const double avail = std::max(0.0, double(cc.targetBps() - cc.streamBps(0)));
        const auto st = cc.stats(now);
        if (const uint64_t ev = st.delayEvents + st.lossEvents + st.ceEvents; ev != ccEvents) {
            ccEvents = ev;
            sel->onCongestion(now);
        }
        sel->onQueueDelay(st.queueDelayUs, now);
        sel->update(avail / 1000.0, now);
        const auto& r = sel->rung();
        sumRung += r.kbps;
        minRung = rungSamples ? std::min(minRung, double(r.kbps)) : r.kbps;
        ++rungSamples;
        const int64_t frameUs = 1'000'000 / cfg.fps;
        encBps += (cfg.enc.undershoot * r.kbps * 1000.0 - encBps) *
                  std::min(1.0, double(frameUs) / double(cfg.enc.lagUs));
        // Don't stack frames behind a backed-up pacer.
        if (const int64_t pace = cc.pacingBps(now)) {
            size_t q = 0;
            for (size_t b : pacerQueue) q += b;
            if (int64_t(double(q) * 8e6 / double(pace)) > frameUs * 3 / 2) {
                ++skipped;
                return;
            }
        }
        double bytes = encBps / 8.0 / cfg.fps * std::uniform_real_distribution<>(0.8, 1.2)(rng);
        if (r.width != encW) bytes *= cfg.enc.keyX; // re-opened at a new size: keyframe
        encW = r.width;
        queueVideo(size_t(bytes), false);
        // Fill probe: parity up to the probe rate, never above the budget.
        if (const double fill = sel->fillKbps(); fill > 0) {
            const double pad = std::min(avail, fill * 1000.0) / 8.0 / cfg.fps - bytes;
            if (pad > 0) queueVideo(size_t(pad), true);
        }
    }

    void send(size_t bytes, uint8_t stream)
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
        inFlight.push_back({linkFreeUs + cfg.delayUs, pn, uint8_t(ce ? 3 : 1)});
        sumQueue += double(queued);
        this->queued.push_back(queued);
        w.maxQueueUs = std::max(w.maxQueueUs, double(queued));
        ++queueSamples;
    }

    void step()
    {
        if (now >= nextAudioUs) {
            send(120, 0);
            nextAudioUs = now + 10'000;
        }
        if (now >= nextFrameUs && sel) {
            encodeFrame();
            nextFrameUs = now + 1'000'000 / cfg.fps;
        } else if (now >= nextFrameUs) {
            const double videoBps = std::max(0.0, double(cc.targetBps() - cc.streamBps(0)));
            size_t bytes = size_t(videoBps / 8.0 / cfg.fps);
            while (bytes > 0) {
                const size_t n = std::min<size_t>(bytes, 1200);
                pacerQueue.push_back(n + 40);
                bytes -= n;
            }
            nextFrameUs = now + 1'000'000 / cfg.fps;
        }
        const int64_t pace = cc.pacingBps(now);
        while (!pacerQueue.empty() && (pace == 0 || pacerNextUs <= now)) {
            const size_t n = pacerQueue.front();
            pacerQueue.pop_front();
            send(n, 1);
            if (pace) pacerNextUs = std::max(pacerNextUs, now - 1'000) + int64_t(double(n) * 8e6 / double(pace));
        }
        while (!inFlight.empty() && inFlight.front().at <= now) {
            rx.onPacket(inFlight.front().pn, now, inFlight.front().ecn);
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
        queued.clear();
        sumRung = 0;
        rungSamples = videoBytes = padBytes = skipped = 0;
        switches0 = sel ? sel->switches() : 0;
        const int64_t end = now + us;
        while (now < end) step();
        if (!queued.empty()) {
            std::sort(queued.begin(), queued.end());
            w.p95QueueUs = double(queued[queued.size() * 95 / 100]);
        }
        if (sel) {
            w.avgRungKbps = rungSamples ? sumRung / double(rungSamples) : 0;
            w.minRungKbps = minRung;
            w.videoBps = double(videoBytes) * 8e6 / double(us);
            w.padBps = double(padBytes) * 8e6 / double(us);
            w.switches = sel->switches() - switches0;
            w.skipped = skipped;
        }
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
    if (s.sel)
        qInfo("%s: rung avg %.0f kbps (min %.0f, now %d), video %.2f Mbps + pad %.2f Mbps (%.0f%% of the link), "
              "queue p95 %.1f ms, switches %llu, failed probes %llu, skipped %llu",
              label, w.avgRungKbps, w.minRungKbps, s.sel->rung().kbps, w.videoBps / 1e6, w.padBps / 1e6,
              100.0 * (w.videoBps + w.padBps) / double(s.cfg.rateBps), w.p95QueueUs / 1000,
              (unsigned long long)w.switches, (unsigned long long)s.sel->failedProbes(),
              (unsigned long long)w.skipped);
}

// A 2 Mbps bottleneck (10 ms each way) with a camera-like source: ladder
// from 4 Mbps, the controller's range as MediaSession sets it.
LinkSim::Config ladderLink(double undershoot)
{
    LinkSim::Config c;
    c.rateBps = 2'000'000;
    c.delayUs = 10'000;
    c.fps = 30;
    c.cc.maxBps = 4000 * 1250 + 150'000;
    c.cc.minBps = 300'000 + 80'000;
    c.enc.on = true;
    c.enc.undershoot = undershoot;
    return c;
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

    void selectorFillProbes()
    {
        RungSelector s(buildLadder(4000, 300, 1280, 720, 30)); // 4000, 2800, 1960, 1372, 960, ...
        s.setFillProbes(true);
        int64_t t = 1'000'000;
        auto feed = [&](double kbps, int64_t forUs) {
            for (int64_t end = t + forUs; t < end; t += 33'000) s.update(kbps, t);
        };
        feed(1000, 100'000);
        QCOMPARE(s.rung().kbps, 960);
        // Filling starts right after the switch.
        feed(1000, 100'000);
        QCOMPARE(s.fillKbps(), 1.1 * 1372); // probing the next rung with 10% headroom
        QCOMPARE(s.fillProbes(), 1u);
        // The budget never covers the probe: after 8 s it failed, and 1372
        // is held for 10 s (no fill meanwhile).
        feed(1200, 7'500'000);
        QVERIFY(s.fillKbps() > 0);
        feed(1200, 500'000);
        QCOMPARE(s.failedFillProbes(), 1u);
        QCOMPARE(s.fillKbps(), 0.0);
        QCOMPARE(s.rung().kbps, 960);
        feed(1600, 9'500'000);
        QCOMPARE(s.fillKbps(), 0.0);
        QCOMPARE(s.rung().kbps, 960);
        // After the hold: fill again; with the budget covering 1372 for 2 s, step.
        feed(1600, 1'000'000);
        QVERIFY(s.fillKbps() > 0);
        feed(1600, 1'500'000);
        QCOMPARE(s.rung().kbps, 1372);
        // Next probe (1960) starts right away and ends with a congestion
        // signal: held for 10 s.
        feed(1600, 100'000);
        QCOMPARE(s.fillKbps(), 1.1 * 1960);
        s.onCongestion(t);
        QCOMPARE(s.fillKbps(), 0.0);
        QCOMPARE(s.failedFillProbes(), 2u);
        feed(2500, 8'000'000); // held: no fill, no step up however big the budget
        QCOMPARE(s.rung().kbps, 1372);
        // A budget below the current rung while filling fails the probe too.
        feed(1600, 3'000'000);
        QVERIFY(s.fillKbps() > 0);
        feed(1300, 33'000);
        QCOMPARE(s.fillKbps(), 0.0);
        QCOMPARE(s.failedFillProbes(), 3u);
        // So does a queue building up (after a 20 s hold: the backoff doubled).
        feed(1600, 20'100'000);
        QVERIFY(s.fillKbps() > 0);
        s.onQueueDelay(4'000, t);
        QVERIFY(s.fillKbps() > 0);
        s.onQueueDelay(6'000, t);
        QCOMPARE(s.fillKbps(), 0.0);
        QCOMPARE(s.failedFillProbes(), 4u);
        QCOMPARE(s.failedProbes(), 0u); // no step up was taken back
    }

    // Timeouts back off too: a budget that sits between the current rung
    // and the next one is padded ever more rarely (8 s per 10, 20, 40, 80 s).
    void selectorFillTimeoutsBackOff()
    {
        RungSelector s(buildLadder(4000, 300, 1280, 720, 30));
        s.setFillProbes(true);
        int64_t t = 1'000'000;
        int64_t filling = 0;
        auto feed = [&](double kbps, int64_t forUs) {
            for (int64_t end = t + forUs; t < end; t += 33'000) {
                s.update(kbps, t);
                if (s.fillKbps() > 0) filling += 33'000;
            }
        };
        feed(1000, 100'000);
        QCOMPARE(s.rung().kbps, 960);
        filling = 0;
        feed(1200, 300'000'000);
        QCOMPARE(s.rung().kbps, 960);
        // 300 s: 8 + 10 + 8 + 20 + 8 + 40 + 8 + 80 + 8 + 80 + 8 + ... -> 6 probes.
        QVERIFY2(s.failedFillProbes() <= 6, qPrintable(QString::number(s.failedFillProbes())));
        QVERIFY2(filling < 60'000'000, qPrintable(QString::number(filling)));
    }

    // Fill probes must not slow the ladder down when capacity jumps: each
    // rung still takes about 2 s (the review measured 34 s vs 18 s here).
    void selectorFillStepUpPace_data()
    {
        QTest::addColumn<bool>("fill");
        QTest::newRow("no fill") << false;
        QTest::newRow("fill") << true;
    }
    void selectorFillStepUpPace()
    {
        QFETCH(bool, fill);
        RungSelector s(buildLadder(4000, 150, 1920, 1080, 30));
        s.setFillProbes(fill);
        int64_t t = 1'000'000;
        for (int64_t end = t + 5'000'000; t < end; t += 33'000) s.update(200, t);
        QVERIFY(s.rung().kbps <= 200);
        const int64_t start = t;
        const uint64_t sw0 = s.switches();
        while (s.index() > 0 && t - start < 60'000'000) {
            s.update(10'000, t);
            t += 33'000;
        }
        qInfo("bottom -> top: %.1f s, %llu switches", double(t - start) / 1e6,
              (unsigned long long)(s.switches() - sw0));
        QCOMPARE(s.index(), 0);
        QVERIFY2(t - start <= int64_t(s.switches() - sw0) * 2'200'000, qPrintable(QString::number(t - start)));
    }

    // An encoder that undershoots its rung (VideoToolbox doesn't pad):
    // delivered stays far below the rung, so the controller's app-limited
    // hold keeps the target below what the next rung needs and the ladder
    // locks. Fill probes top the stream up with parity before a step up.
    void ladderLockWithUndershootingEncoder_data()
    {
        QTest::addColumn<int64_t>("rate");
        QTest::addColumn<int64_t>("delay");
        QTest::addColumn<bool>("fill");
        QTest::addColumn<int>("best"); // best rung a full-rate encoder fits with 10% headroom
        QTest::newRow("2M no fill") << int64_t(2'000'000) << int64_t(10'000) << false << 1372;
        QTest::newRow("2M fill") << int64_t(2'000'000) << int64_t(10'000) << true << 1372;
        QTest::newRow("2M 40ms fill") << int64_t(2'000'000) << int64_t(40'000) << true << 1372;
        QTest::newRow("1.5M fill") << int64_t(1'500'000) << int64_t(10'000) << true << 960;
        QTest::newRow("3M fill") << int64_t(3'000'000) << int64_t(10'000) << true << 1960;
    }
    void ladderLockWithUndershootingEncoder()
    {
        QFETCH(int64_t, rate);
        QFETCH(int64_t, delay);
        QFETCH(bool, fill);
        QFETCH(int, best);
        auto c = ladderLink(0.65);
        c.rateBps = rate;
        c.delayUs = delay;
        c.enc.fill = fill;
        LinkSim s(c);
        report("undershoot 0.65: first 40 s", s, s.run(40'000'000));
        const auto w = s.run(60'000'000);
        report("undershoot 0.65: steady 60 s", s, w);
        qInfo("fill probes %llu, failed %llu", (unsigned long long)s.sel->fillProbes(),
              (unsigned long long)s.sel->failedFillProbes());
        // Motion: the encoder now spends the whole rung.
        s.cfg.enc.undershoot = 1.0;
        const auto m = s.run(20'000'000);
        report("undershoot 0.65 -> 1.0 (motion)", s, m);
        if (!fill) {
            QVERIFY(w.avgRungKbps < best); // locked below what fits
            return;
        }
        QVERIFY2(w.minRungKbps >= best, qPrintable(QString::number(w.minRungKbps)));
        QVERIFY2(w.p95QueueUs <= 25'000, qPrintable(QString::number(w.p95QueueUs)));
        QVERIFY2(w.lossRate < 0.005, qPrintable(QString::number(w.lossRate)));
        // When the encoder catches up the rung was proven: no loss, short
        // queue, no step down.
        QVERIFY2(m.minRungKbps >= best, qPrintable(QString::number(m.minRungKbps)));
        QVERIFY2(m.p95QueueUs <= 25'000, qPrintable(QString::number(m.p95QueueUs)));
        QVERIFY2(m.lossRate < 0.005, qPrintable(QString::number(m.lossRate)));
    }

    // The same link with an encoder that spends its rung: fill probes
    // must not cost queue here, and step ups that fail cost no keyframes.
    void ladderFullRateEncoder_data()
    {
        QTest::addColumn<bool>("fill");
        QTest::newRow("no fill") << false;
        QTest::newRow("fill") << true;
    }
    void ladderFullRateEncoder()
    {
        QFETCH(bool, fill);
        auto c = ladderLink(1.0);
        c.enc.fill = fill;
        LinkSim s(c);
        s.run(40'000'000);
        const auto w = s.run(60'000'000);
        report("full-rate encoder, 2M: steady 60 s", s, w);
        qInfo("fill probes %llu, failed %llu", (unsigned long long)s.sel->fillProbes(),
              (unsigned long long)s.sel->failedFillProbes());
        if (!fill) return;
        QCOMPARE(w.switches, 0u); // failed probes cost no step up / keyframe
        QVERIFY2(w.avgRungKbps >= 1300, qPrintable(QString::number(w.avgRungKbps)));
        QVERIFY2(w.p95QueueUs <= 25'000, qPrintable(QString::number(w.p95QueueUs)));
        QVERIFY2(w.lossRate < 0.005, qPrintable(QString::number(w.lossRate)));
    }
};

QTEST_GUILESS_MAIN(TestCongestion)
#include "test_congestion.moc"
