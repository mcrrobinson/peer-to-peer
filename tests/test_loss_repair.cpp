// Sender-side loss repair: SendHistory's resend decisions, and a
// virtual-time call (real CongestionController, FeedbackBuilder,
// SendHistory, packetizer and FrameAssembler over a simulated lossy link
// with delay) comparing repair from transport feedback against NACK only.
#include "net/cc/congestion_controller.h"
#include "net/cc/transport_feedback.h"
#include "video/send_history.h"
#include "video/video_packetizer.h"

#include <QTest>

#include <algorithm>
#include <functional>
#include <map>
#include <vector>

using namespace p2p::video;
using namespace p2p::net::cc;

namespace {

std::vector<uint8_t> payload(uint32_t frameId, uint16_t index)
{
    std::vector<uint8_t> p(FragmentHeader::kSize + 100, uint8_t(index));
    FragmentHeader h;
    h.frameId = frameId;
    h.index = index;
    h.count = 8;
    h.write(p.data());
    return p;
}

std::vector<std::vector<uint8_t>> fragments(uint32_t frameId, int n)
{
    std::vector<std::vector<uint8_t>> v;
    for (int i = 0; i < n; ++i) v.push_back(payload(frameId, uint16_t(i)));
    return v;
}

uint64_t splitmix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

// One direction of a call: video frames (+ audio every 10 ms) over a link
// with |delayUs| each way and random loss on the forward path. Feedback,
// NACKs and keyframe requests come back after |delayUs|, lossless. Losses
// are a hash of (seed, packet identity), so both modes lose the same
// originals.
struct RepairSim {
    struct Config {
        int fps = 30;
        int fragments = 1;  // data fragments per frame
        double fecRate = 0; // per-frame Reed-Solomon
        int64_t delayUs = 20'000;
        double loss = 0.02;
        bool repair = true; // false: NACK only (the old behaviour)
        uint64_t seed = 1;
        int64_t durationUs = 60'000'000;
    };
    struct Result {
        uint64_t frames = 0, recovered = 0, lost = 0, resends = 0, duplicates = 0, repairs = 0, reports = 0;
        uint64_t ccLost = 0, ccLossEvents = 0;
        double recAvgMs = 0, recP95Ms = 0, recMaxMs = 0, p95Ms = 0;
    };

    explicit RepairSim(Config c) : cfg(c) {}

    Config cfg;
    CongestionController cc;
    SendHistory history;
    FeedbackBuilder fbBuilder;
    FrameAssembler assembler;
    std::multimap<int64_t, std::function<void()>> events;
    int64_t now = 1'000'000;
    uint64_t nextPn = 1, audioSeq = 0;
    uint32_t frameId = 0;
    bool forceKey = true;
    int64_t lastReportUs = 0, lastKeyRequestUs = 0;
    std::map<uint64_t, int> copies; // transmissions per fragment tag
    std::vector<double> latencies, recovered;
    Result res;

    void at(int64_t t, std::function<void()> fn) { events.emplace(t, std::move(fn)); }

    bool lose(uint64_t key) { return double(splitmix(cfg.seed * 0x1000193 ^ key) >> 11) / double(1ull << 53) < cfg.loss; }

    void sendVideo(const uint8_t* p, size_t n, uint64_t tag)
    {
        const uint64_t pn = nextPn++;
        cc.onPacketSent(pn, now, n + 68, 1, cfg.repair ? tag : 0);
        const int copy = copies[tag]++;
        if (lose(tag ^ uint64_t(copy) << 56)) return;
        std::vector<uint8_t> pkt(p, p + n);
        at(now + cfg.delayUs, [this, pn, pkt] { arrive(pn, &pkt); });
    }

    bool resend(const std::vector<uint8_t>& p, uint64_t tag)
    {
        std::vector<uint8_t> b = p;
        b[16] |= FragmentHeader::kRetransmit;
        sendVideo(b.data(), b.size(), tag);
        ++res.resends;
        return true;
    }
    SendHistory::Resend resendFn() { return [this](const auto& p, uint64_t t) { return resend(p, t); }; }

    void sendAudio()
    {
        const uint64_t pn = nextPn++;
        cc.onPacketSent(pn, now, 150, 0);
        if (!lose(1ull << 62 | audioSeq++)) at(now + cfg.delayUs, [this, pn] { arrive(pn, nullptr); });
        at(now + 10'000, [this] { sendAudio(); });
    }

    void sendFrame()
    {
        const uint32_t id = frameId++;
        const bool key = forceKey;
        forceKey = false;
        std::vector<uint8_t> data(size_t(cfg.fragments) * 1300, uint8_t(id));
        PacketizeOptions opt;
        opt.fecRate = cfg.fecRate;
        std::vector<std::vector<uint8_t>> frags;
        int fecBlock = 0, fecParity = 0;
        packetizeFrame(id, now, key, 0, data.data(), data.size(), 1400,
                       [&](const uint8_t* p, size_t n) {
                           auto h = FragmentHeader::read(p, n);
                           sendVideo(p, n, SendHistory::tag(id, h->index));
                           if (h->isParity()) return;
                           frags.emplace_back(p, p + n);
                           fecBlock = h->fecBlock;
                           fecParity = h->fecParity;
                       },
                       opt);
        history.add(id, now, std::move(frags), fecBlock, fecParity);
        at(now + 1'000'000 / cfg.fps, [this] { sendFrame(); });
    }

    void arrive(uint64_t pn, const std::vector<uint8_t>* pkt)
    {
        fbBuilder.onPacket(pn, now, 1);
        if (pkt) {
            auto h = FragmentHeader::read(pkt->data(), pkt->size());
            assembler.insert(*h, pkt->data() + FragmentHeader::kSize, pkt->size() - FragmentHeader::kSize, now);
        }
        maybeReport();
    }

    void maybeReport()
    {
        // The old rule: every 10 ms (or 200 packets), gaps or not.
        const bool due = cfg.repair ? fbBuilder.due(now, lastReportUs)
                                    : fbBuilder.hasNew() && (now - lastReportUs >= 10'000 || fbBuilder.newCount() >= 200);
        if (!due) return;
        auto fb = fbBuilder.build(now, TransportFeedback::maxEntries(1400));
        lastReportUs = now;
        if (!fb) return;
        ++res.reports;
        at(now + cfg.delayUs, [this, f = *fb] {
            std::vector<CongestionController::Repair> repairs;
            cc.onFeedback(f, now, cfg.repair ? &repairs : nullptr);
            for (const auto& r : repairs) {
                ++res.repairs;
                history.onLost(r.tag, r.sendUs, now, resendFn());
            }
        });
    }

    void receiverTick()
    {
        // As VideoReceiveStream::decodeLoop, with the RTT the control channel knows.
        const int64_t rtt = 2 * cfg.delayUs;
        FrameAssembler::NackPolicy policy;
        policy.retryUs = std::max<int64_t>(3'000, rtt * 3 / 2 + 2'000);
        const int64_t grace = std::clamp<int64_t>(policy.reorderUs + 3 * policy.retryUs + rtt / 2, 20'000, 300'000);
        policy.maxTries = std::max(3, int((grace - policy.reorderUs) / policy.retryUs));
        assembler.setReorderGraceUs(grace);
        const auto nacks = assembler.collectNacks(now, policy);
        if (!nacks.empty())
            at(now + cfg.delayUs, [this, nacks] {
                const int64_t srtt = cc.stats(now).srttUs;
                for (const auto& n : nacks) history.onNack(n.frameId, n.index, now, srtt, resendFn());
            });
        for (const auto& f : assembler.poll(now)) {
            const double ms = double(now - f.captureUs) / 1000.0;
            latencies.push_back(ms);
            if (f.recovered) recovered.push_back(ms);
        }
        if (assembler.needKeyframe() && assembler.stats().framesReleased > 0 && now - lastKeyRequestUs > 100'000) {
            lastKeyRequestUs = now;
            at(now + cfg.delayUs, [this] { forceKey = true; });
        }
        maybeReport();
        at(now + 2'000, [this] { receiverTick(); });
    }

    Result run()
    {
        at(now, [this] { sendAudio(); });
        at(now + 3'000, [this] { sendFrame(); });
        at(now, [this] { receiverTick(); });
        const int64_t end = now + cfg.durationUs;
        while (!events.empty() && events.begin()->first <= end) {
            auto it = events.begin();
            now = it->first;
            auto fn = std::move(it->second);
            events.erase(it);
            fn();
        }
        auto pct = [](std::vector<double> v, double q) {
            if (v.empty()) return 0.0;
            const size_t k = std::min(v.size() - 1, size_t(double(v.size()) * q));
            std::nth_element(v.begin(), v.begin() + long(k), v.end());
            return v[k];
        };
        res.frames = latencies.size();
        res.recovered = recovered.size();
        for (double x : recovered) res.recAvgMs += x / double(recovered.size());
        res.recP95Ms = pct(recovered, 0.95);
        res.recMaxMs = recovered.empty() ? 0 : *std::max_element(recovered.begin(), recovered.end());
        res.p95Ms = pct(latencies, 0.95);
        const auto& a = assembler.stats();
        res.lost = a.framesLost;
        res.duplicates = a.retransmitsReceived - a.retransmitsUseful;
        const auto s = cc.stats(now);
        res.ccLost = s.lost;
        res.ccLossEvents = s.lossEvents;
        return res;
    }
};

RepairSim::Result runSim(RepairSim::Config c, const char* label)
{
    const auto r = RepairSim(c).run();
    qInfo("%-28s %s: frames %llu, recovered %llu (avg %.1f p95 %.1f max %.1f ms), all p95 %.1f ms, lost %llu, "
          "resends %llu (dup %llu), repair verdicts %llu, reports %llu, cc lost %llu",
          label, c.repair ? "repair" : "nack  ", (unsigned long long)r.frames, (unsigned long long)r.recovered,
          r.recAvgMs, r.recP95Ms, r.recMaxMs, r.p95Ms, (unsigned long long)r.lost, (unsigned long long)r.resends,
          (unsigned long long)r.duplicates, (unsigned long long)r.repairs, (unsigned long long)r.reports,
          (unsigned long long)r.ccLost);
    return r;
}

std::pair<RepairSim::Result, RepairSim::Result> ab(RepairSim::Config c, const char* label)
{
    c.repair = false;
    const auto before = runSim(c, label);
    c.repair = true;
    return {before, runSim(c, label)};
}

} // namespace

class TestLossRepair : public QObject {
    Q_OBJECT
private slots:
    void lostFragmentIsResentOnce()
    {
        SendHistory h;
        h.add(5, 1'000'000, fragments(5, 3));
        std::vector<uint64_t> sent;
        auto rs = [&](const std::vector<uint8_t>&, uint64_t t) {
            sent.push_back(t);
            return true;
        };
        auto r = h.onLost(SendHistory::tag(5, 1), 1'000'000, 1'030'000, rs);
        QCOMPARE(r.sent, 1u);
        QCOMPARE(sent.back(), SendHistory::tag(5, 1));
        // The receiver's NACK for it, sent before the resend could arrive.
        r = h.onNack(5, 1, 1'045'000, 40'000, rs);
        QCOMPARE(r.sent, 0u);
        QCOMPARE(r.deduped, 1u);
        // A repeat NACK a round trip later: the resend was lost too.
        r = h.onNack(5, 1, 1'075'000, 40'000, rs);
        QCOMPARE(r.sent, 1u);
        // Whole-frame NACK: the other fragments go, the fresh resend doesn't.
        r = h.onNack(5, NackItem::kWholeFrame, 1'080'000, 40'000, rs);
        QCOMPARE(r.sent, 2u);
        QCOMPARE(r.deduped, 1u);
        QCOMPARE(sent.size(), size_t(4));
    }

    void nackFirstThenLossReportDoesNotResendAgain()
    {
        SendHistory h;
        h.add(1, 1'000'000, fragments(1, 2));
        int n = 0;
        auto rs = [&](const std::vector<uint8_t>&, uint64_t) { return ++n, true; };
        QCOMPARE(h.onNack(1, 0, 1'025'000, 40'000, rs).sent, 1u);
        // The original's loss shows in feedback afterwards: a copy is on its way.
        auto r = h.onLost(SendHistory::tag(1, 0), 1'000'100, 1'030'000, rs);
        QCOMPARE(r.sent, 0u);
        QCOMPARE(r.deduped, 1u);
        // That copy is lost as well: resend again.
        r = h.onLost(SendHistory::tag(1, 0), 1'025'050, 1'060'000, rs);
        QCOMPARE(r.sent, 1u);
        QCOMPARE(n, 2);
    }

    void repairsAreCapped()
    {
        SendHistory::Config c;
        c.maxRepairs = 2;
        SendHistory h(c);
        h.add(1, 1'000'000, fragments(1, 1));
        int n = 0;
        auto rs = [&](const std::vector<uint8_t>&, uint64_t) { return ++n, true; };
        int64_t t = 1'000'000;
        for (int i = 0; i < 5; ++i, t += 30'000) h.onLost(SendHistory::tag(1, 0), t, t + 25'000, rs);
        QCOMPARE(n, 2);
        // Too old to be of use.
        h.add(2, 1'000'000, fragments(2, 1));
        QCOMPARE(h.onLost(SendHistory::tag(2, 0), 1'000'000, 1'600'000, rs).missed, 1u);
        QCOMPARE(h.onNack(2, 0, 1'600'000, 40'000, rs).missed, 1u);
    }

    void fecCoveredLossIsNotResent()
    {
        // 8 data fragments, one block, 1 parity (index 8).
        SendHistory h;
        h.add(3, 1'000'000, fragments(3, 8), 8, 1);
        std::vector<uint64_t> sent;
        auto rs = [&](const std::vector<uint8_t>&, uint64_t t) { return sent.push_back(t), true; };
        QCOMPARE(h.onLost(SendHistory::tag(3, 2), 1'000'000, 1'030'000, rs).sent, 0u); // parity rebuilds it
        // The parity is lost too: one fragment short.
        QCOMPARE(h.onLost(SendHistory::tag(3, 8), 1'000'000, 1'031'000, rs).sent, 1u);
        QCOMPARE(sent.back(), SendHistory::tag(3, 2));
        // Another data loss: one more short.
        QCOMPARE(h.onLost(SendHistory::tag(3, 5), 1'000'000, 1'032'000, rs).sent, 1u);
        QCOMPARE(sent.back(), SendHistory::tag(3, 5));
        QCOMPARE(sent.size(), size_t(2));
    }

    // The claim: a lost one-packet frame is noticed by the receiver only
    // when the next frame arrives (+1 frame interval); transport feedback
    // shows it at the next packet of any stream (audio, 10 ms).
    void wholeFrameLossRepairedSooner()
    {
        for (uint64_t seed = 1; seed <= 3; ++seed) {
            RepairSim::Config c;
            c.seed = seed;
            const auto [before, after] = ab(c, qPrintable(QString("30fps 1 frag 20ms seed %1").arg(seed)));
            QVERIFY(before.recovered >= 20 && after.recovered >= 20);
            QVERIFY2(after.recAvgMs <= before.recAvgMs - 15,
                     qPrintable(QString("%1 vs %2").arg(after.recAvgMs).arg(before.recAvgMs)));
            QVERIFY2(after.recP95Ms < before.recP95Ms, qPrintable(QString("%1 vs %2").arg(after.recP95Ms).arg(before.recP95Ms)));
            QVERIFY(after.lost <= before.lost);
            // Spurious resends are rare: duplicates stay a small share.
            QVERIFY2(after.duplicates * 10 <= after.resends, qPrintable(QString::number(after.duplicates)));
            // The early verdict doesn't feed the rate: same losses counted.
            QVERIFY2(after.ccLost <= before.ccLost + before.ccLost / 5 + 2,
                     qPrintable(QString("%1 vs %2").arg(after.ccLost).arg(before.ccLost)));
        }
    }

    void sixtyFpsAndLongerRtt()
    {
        RepairSim::Config c;
        c.fps = 60;
        auto [b60, a60] = ab(c, "60fps 1 frag 20ms");
        QVERIFY(a60.recAvgMs < b60.recAvgMs);
        c.fps = 30;
        c.delayUs = 40'000;
        auto [b80, a80] = ab(c, "30fps 1 frag 40ms");
        QVERIFY(a80.recAvgMs < b80.recAvgMs - 10);
        QVERIFY(a80.lost <= b80.lost);
    }

    void holesInsideFramesNoWorse()
    {
        // Larger frames: the receiver's NACK already sees holes 2 ms after
        // the burst; repair must not make that worse or double the resends.
        RepairSim::Config c;
        c.fragments = 8;
        auto [before, after] = ab(c, "30fps 8 frags 20ms");
        QVERIFY2(after.recAvgMs <= before.recAvgMs + 1.0,
                 qPrintable(QString("%1 vs %2").arg(after.recAvgMs).arg(before.recAvgMs)));
        QVERIFY2(after.resends <= before.resends + before.resends / 5,
                 qPrintable(QString("%1 vs %2").arg(after.resends).arg(before.resends)));
        QVERIFY(after.lost <= before.lost);
    }

    void fecCoveredLossesCostNoResends()
    {
        RepairSim::Config c;
        c.fragments = 8;
        c.fecRate = 0.125; // one parity per 8
        auto [before, after] = ab(c, "30fps 8+1 FEC 20ms");
        QVERIFY2(after.resends <= before.resends + before.resends / 5 + 3,
                 qPrintable(QString("%1 vs %2").arg(after.resends).arg(before.resends)));
        QVERIFY(after.lost <= before.lost);
    }
};

QTEST_GUILESS_MAIN(TestLossRepair)
#include "test_loss_repair.moc"
