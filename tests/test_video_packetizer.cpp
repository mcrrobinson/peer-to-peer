#include "video/video_packetizer.h"

#include <QTest>

#include <algorithm>
#include <map>
#include <random>
#include <set>

using namespace p2p::video;

namespace {
struct Frag {
    FragmentHeader h;
    std::vector<uint8_t> data;
};

std::vector<uint8_t> payload(size_t n, uint8_t seed)
{
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = uint8_t(seed + i * 7);
    return v;
}

std::vector<Frag> split(uint32_t id, const std::vector<uint8_t>& data, bool key, size_t mtu = 1400,
                        double fecRate = 0, int fecBlock = 32, uint8_t refBack = 1)
{
    std::vector<Frag> out;
    PacketizeOptions opt;
    opt.refBack = refBack;
    opt.fecRate = fecRate;
    opt.fecBlockSize = fecBlock;
    packetizeFrame(
        id, int64_t(id) * 1000, key, 1, data.data(), data.size(), mtu,
        [&](const uint8_t* p, size_t n) {
            auto h = FragmentHeader::read(p, n);
            QVERIFY(h);
            out.push_back({*h, std::vector<uint8_t>(p + FragmentHeader::kSize, p + n)});
        },
        opt);
    return out;
}

std::vector<Frag> dataOnly(const std::vector<Frag>& f)
{
    std::vector<Frag> out;
    for (const auto& x : f)
        if (!x.h.isParity()) out.push_back(x);
    return out;
}

void feed(FrameAssembler& a, const std::vector<Frag>& frags, int64_t t = 0)
{
    for (const auto& f : frags) a.insert(f.h, f.data.data(), f.data.size(), t);
}

// NACK loop in virtual time over a Gilbert-Elliott link that also drops
// resends: 60 fps frames of 4-12 fragments, one audio packet per 10 ms on
// the same link, feedback lossless. Receiver timing as VideoReceiveStream.
struct NackSim {
    double loss = 0.05, burst = 4;
    int64_t owdUs = 10'000;
    bool protect = false; // resend parity (resendParity())
    uint32_t seed = 1;
    int frames = 2400;

    struct Result {
        uint64_t frames = 0, lost = 0, repaired = 0, secondRound = 0;
        uint64_t dataPkts = 0, resentPkts = 0, resendParityPkts = 0, corrupt = 0;
        double repairedMeanMs = 0, repairedP95Ms = 0;
    };

    Result run() const
    {
        std::mt19937 rng(seed);
        auto u = [&] { return double(rng()) / 4294967296.0; }; // same numbers with any standard library
        bool bad = false;
        auto drop = [&] {
            const double toGood = 1.0 / burst, toBad = toGood * loss / (1.0 - loss);
            bad = bad ? u() >= toGood : u() < toBad;
            return bad;
        };
        using Pkt = std::vector<uint8_t>;
        struct Ev {
            int kind; // 0 deliver to receiver, 1 NACKs at sender, 2 frame, 3 audio, 4 receiver tick, 5 key request
            Pkt pkt;
            std::vector<NackItem> nacks;
        };
        std::multimap<int64_t, Ev> q;
        Result r;
        auto send = [&](int64_t t, const uint8_t* p, size_t n) {
            if (!drop()) q.emplace(t + owdUs, Ev{0, Pkt(p, p + n), {}});
        };
        std::map<uint32_t, std::vector<Pkt>> history;
        std::map<uint32_t, int64_t> sentAt;
        std::map<uint32_t, size_t> sizes;
        std::map<std::pair<uint32_t, uint16_t>, int> asked;
        std::set<uint32_t> repaired, second;
        std::vector<double> repairedMs;
        FrameAssembler a;
        bool wantKey = false;
        int64_t keyAskedUs = -1'000'000;
        uint32_t nextId = 0;
        const int64_t rtt = 2 * owdUs;
        FrameAssembler::NackPolicy pol;
        pol.retryUs = std::max<int64_t>(3'000, rtt * 3 / 2 + 2'000);
        const int64_t grace = std::clamp<int64_t>(pol.reorderUs + 3 * pol.retryUs + rtt / 2, 20'000, 300'000);
        pol.maxTries = std::max(3, int((grace - pol.reorderUs) / pol.retryUs));
        a.setReorderGraceUs(grace);

        for (int i = 0; i < frames; ++i) q.emplace(int64_t(i) * 16'667, Ev{2, {}, {}});
        const int64_t end = int64_t(frames) * 16'667 + 500'000;
        for (int64_t t = 0; t < end; t += 10'000) q.emplace(t + 3'000, Ev{3, {}, {}});
        for (int64_t t = 0; t < end; t += 2'000) q.emplace(t + 1'000, Ev{4, {}, {}});

        while (!q.empty()) {
            auto node = q.extract(q.begin());
            const int64_t t = node.key();
            Ev& e = node.mapped();
            switch (e.kind) {
            case 0: {
                auto h = FragmentHeader::read(e.pkt.data(), e.pkt.size());
                if (h) a.insert(*h, e.pkt.data() + FragmentHeader::kSize, e.pkt.size() - FragmentHeader::kSize, t);
                break;
            }
            case 1: {
                std::map<uint32_t, std::vector<const Pkt*>> byFrame;
                for (const auto& n : e.nacks) {
                    auto it = history.find(n.frameId);
                    if (it == history.end()) continue;
                    for (size_t k = 0; k < it->second.size(); ++k)
                        if (n.index == NackItem::kWholeFrame || n.index == k) byFrame[n.frameId].push_back(&it->second[k]);
                }
                for (const auto& [id, frags] : byFrame) {
                    for (const Pkt* f : frags) {
                        Pkt b = *f;
                        b[16] |= FragmentHeader::kRetransmit;
                        send(t, b.data(), b.size());
                        ++r.resentPkts;
                    }
                    if (protect)
                        for (const auto& p : resendParity(frags)) {
                            send(t, p.data(), p.size());
                            ++r.resendParityPkts;
                        }
                }
                break;
            }
            case 2: {
                const uint32_t id = nextId++;
                const size_t size = 250 * (4 + rng() % 9) - rng() % 200;
                const auto data = payload(size, uint8_t(id));
                PacketizeOptions opt;
                const bool key = id == 0 || wantKey;
                wantKey = false;
                auto& hist = history[id];
                sentAt[id] = t;
                sizes[id] = size;
                int64_t ts = t;
                packetizeFrame(
                    id, t, key, 1, data.data(), data.size(), 300, // small fragments: the loss pattern is what matters
                    [&](const uint8_t* p, size_t n) {
                        hist.emplace_back(p, p + n);
                        send(ts, p, n);
                        ts += 100; // ~1 ms frame spread
                        ++r.dataPkts;
                    },
                    opt);
                history.erase(history.begin(), history.lower_bound(id > 60 ? id - 60 : 0));
                break;
            }
            case 3: {
                uint8_t audio[100] = {};
                drop(); // shares the link's loss state
                (void)audio;
                break;
            }
            case 4: {
                for (const auto& n : a.collectNacks(t, pol)) {
                    e.nacks.push_back(n);
                    repaired.insert(n.frameId);
                    if (++asked[{n.frameId, n.index}] >= 2) second.insert(n.frameId);
                }
                if (!e.nacks.empty()) q.emplace(t + owdUs, Ev{1, {}, std::move(e.nacks)});
                for (const auto& f : a.poll(t)) {
                    ++r.frames;
                    if (f.data != payload(sizes[f.id], uint8_t(f.id))) ++r.corrupt;
                    if (repaired.count(f.id)) repairedMs.push_back(double(t - sentAt[f.id]) / 1000.0);
                }
                // Keyframe on loss (the request repeats: the keyframe may be lost too).
                if (a.needKeyframe() && t - keyAskedUs >= rtt + 20'000) {
                    keyAskedUs = t;
                    q.emplace(t + owdUs, Ev{5, {}, {}});
                }
                break;
            }
            case 5: wantKey = true; break;
            }
        }
        r.lost = a.stats().framesLost;
        r.repaired = repaired.size();
        r.secondRound = second.size();
        if (!repairedMs.empty()) {
            std::sort(repairedMs.begin(), repairedMs.end());
            double sum = 0;
            for (double v : repairedMs) sum += v;
            r.repairedMeanMs = sum / double(repairedMs.size());
            r.repairedP95Ms = repairedMs[size_t(double(repairedMs.size() - 1) * 0.95)];
        }
        return r;
    }
};
} // namespace

class TestVideoPacketizer : public QObject {
    Q_OBJECT
private slots:
    void headerRoundTrip()
    {
        FragmentHeader h{0xdeadbeef, 3, 9, 123456789012, FragmentHeader::kKeyframe, 2, 1920, 1080};
        h.encodeDelay10Us = 4321;
        h.refBack = 7;
        uint8_t b[FragmentHeader::kSize];
        h.write(b);
        auto r = FragmentHeader::read(b, sizeof(b));
        QVERIFY(r);
        QCOMPARE(r->frameId, h.frameId);
        QCOMPARE(r->index, h.index);
        QCOMPARE(r->count, h.count);
        QCOMPARE(r->captureUs, h.captureUs);
        QCOMPARE(r->flags, h.flags);
        QCOMPARE(r->codec, h.codec);
        QCOMPARE(r->width, h.width);
        QCOMPARE(r->height, h.height);
        QCOMPARE(r->encodeDelay10Us, h.encodeDelay10Us);
        QCOMPARE(r->refBack, h.refBack);
        b[5] = 9; // index == count
        QVERIFY(!FragmentHeader::read(b, sizeof(b)));
        QVERIFY(!FragmentHeader::read(b, 5));
    }

    void fragmentsFitAndAreBalanced()
    {
        const auto data = payload(10000, 1);
        const auto frags = split(1, data, true);
        QCOMPARE(frags.size(), size_t(8)); // ceil(10000 / 1380)
        size_t lo = SIZE_MAX, hi = 0;
        for (const auto& f : frags) {
            QVERIFY(f.data.size() + FragmentHeader::kSize <= 1400);
            lo = std::min(lo, f.data.size());
            hi = std::max(hi, f.data.size());
        }
        QVERIFY(hi - lo <= 1);
    }

    void reassemblesOutOfOrder()
    {
        FrameAssembler a;
        const auto data = payload(50000, 3);
        auto frags = split(10, data, true);
        std::mt19937 rng(42);
        std::shuffle(frags.begin(), frags.end(), rng);
        feed(a, frags);
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].data, data);
        QVERIFY(out[0].keyframe);
        QCOMPARE(out[0].captureUs, int64_t(10000));
    }

    void waitsForKeyframeAtStart()
    {
        FrameAssembler a;
        feed(a, split(5, payload(100, 0), false));
        QVERIFY(a.poll(0).empty());
        QVERIFY(a.needKeyframe());
        feed(a, split(6, payload(100, 0), true));
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].id, 6u);
        QVERIFY(!a.needKeyframe());
    }

    void releasesInDecodeOrder()
    {
        FrameAssembler a;
        feed(a, split(1, payload(3000, 1), true));
        feed(a, split(3, payload(3000, 3), false)); // arrives before 2
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        feed(a, split(2, payload(3000, 2), false));
        out = a.poll(1000);
        QCOMPARE(out.size(), size_t(2));
        QCOMPARE(out[0].id, 2u);
        QCOMPARE(out[1].id, 3u);
    }

    void lostFrameRequestsKeyframeAfterGrace()
    {
        FrameAssembler a;
        feed(a, split(1, payload(3000, 1), true));
        QCOMPARE(a.poll(0).size(), size_t(1));
        auto f2 = split(2, payload(3000, 2), false);
        f2.pop_back(); // frame 2 incomplete for good
        feed(a, f2);
        feed(a, split(3, payload(3000, 3), false), 1000);
        QVERIFY(a.poll(1000).empty());   // inside grace period
        QVERIFY(!a.needKeyframe());
        QVERIFY(a.poll(25'000).empty()); // grace expired: frame 2 lost, 3 undecodable
        QVERIFY(a.needKeyframe());
        QCOMPARE(a.stats().framesLost, 1u);

        feed(a, split(4, payload(3000, 4), true), 30'000);
        auto out = a.poll(30'000);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].id, 4u);
    }

    void neverResyncsOnOldFramesAfterLoss()
    {
        // Frames 1 (key) .. 3 shown, 4 lost: while waiting for a keyframe, a
        // late copy of keyframe 1 (a slow resend) must not be shown again,
        // nor NACKed.
        FrameAssembler a;
        auto f1 = split(1, payload(3000, 1), true);
        feed(a, f1);
        feed(a, split(2, payload(3000, 2), false));
        feed(a, split(3, payload(3000, 3), false));
        QCOMPARE(a.poll(0).size(), size_t(3));
        feed(a, split(5, payload(3000, 5), false), 1000);
        a.poll(1000);
        QVERIFY(a.poll(100'000).empty()); // 4 declared lost
        QVERIFY(a.needKeyframe());
        feed(a, {f1[0]}, 100'000);
        feed(a, f1, 100'000);
        QVERIFY(a.poll(100'000).empty());
        QVERIFY(a.collectNacks(150'000, {}).empty());

        feed(a, split(6, payload(3000, 6), true), 200'000);
        auto out = a.poll(200'000);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].id, 6u);
    }

    void laterKeyframeSkipsGapImmediately()
    {
        FrameAssembler a;
        feed(a, split(1, payload(100, 1), true));
        a.poll(0);
        feed(a, split(5, payload(100, 5), true)); // 2..4 never arrive
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].id, 5u);
        QCOMPARE(a.stats().framesLost, 3u);
    }

    // After a loss the sender predicts from the last frame we released:
    // decoding resumes there, without a keyframe.
    void resumesFromRecoveryFrame()
    {
        FrameAssembler a;
        feed(a, split(1, payload(3000, 1), true, 1400, 0, 32, 0));
        feed(a, split(2, payload(3000, 2), false));
        QCOMPARE(a.poll(0).size(), size_t(2));
        QCOMPARE(*a.lastReleased(), 2u);
        // 3 never arrives; 4 predicts from it (undecodable).
        feed(a, split(4, payload(3000, 4), false), 1000);
        QVERIFY(a.poll(1000).empty());
        QVERIFY(a.poll(25'000).empty());
        QVERIFY(a.needKeyframe());
        QCOMPARE(*a.lastReleased(), 2u); // what the receiver asks to recover from
        // A late copy of 4 still doesn't help; frame 5 from 2 (3 back) does.
        feed(a, split(5, payload(3000, 5), false, 1400, 0, 32, 3), 30'000);
        feed(a, split(6, payload(3000, 6), false), 30'000);
        auto out = a.poll(30'000);
        QCOMPARE(out.size(), size_t(2));
        QCOMPARE(out[0].id, 5u);
        QCOMPARE(out[1].id, 6u);
        QVERIFY(!a.needKeyframe());
    }

    // A recovery frame that is already complete ends a gap at once, like a
    // keyframe; one predicting from a frame we never had doesn't.
    void recoveryFrameSkipsGapImmediately()
    {
        FrameAssembler a;
        feed(a, split(1, payload(100, 1), true, 1400, 0, 32, 0));
        a.poll(0);
        feed(a, split(4, payload(100, 4), false, 1400, 0, 32, 2)); // from 2: never had it
        QVERIFY(a.poll(0).empty());
        feed(a, split(5, payload(100, 5), false, 1400, 0, 32, 4)); // from 1
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].id, 5u);
        QCOMPARE(a.stats().framesLost, 3u);
    }

    void lateFragmentsIgnored()
    {
        FrameAssembler a;
        auto f1 = split(1, payload(100, 1), true);
        feed(a, f1);
        a.poll(0);
        feed(a, f1);
        QCOMPARE(a.stats().lateFragments, f1.size());
        QVERIFY(a.poll(0).empty());
    }

    void fecRebuildsLostFragments()
    {
        // 100 kB keyframe, 25% parity in blocks of 16: lose 3 fragments in
        // one block and 1 in another (including the short last fragment).
        const auto data = payload(100'000, 9);
        auto frags = split(1, data, true, 1400, 0.25, 16);
        const size_t nData = dataOnly(frags).size();
        QCOMPARE(nData, size_t(73));
        QCOMPARE(frags.size() - nData, size_t(5 * 4)); // 5 blocks x ceil(16 * .25)
        std::vector<Frag> kept;
        for (const auto& f : frags)
            if (f.h.index != 0 && f.h.index != 5 && f.h.index != 15 && f.h.index != nData - 1) kept.push_back(f);
        FrameAssembler a;
        feed(a, kept);
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        QCOMPARE(out[0].data, data);
        QVERIFY(out[0].recovered);
        QCOMPARE(a.stats().fecRecoveredFragments, 4u);
        QCOMPARE(a.stats().fecRecoveredFrames, 1u);
    }

    void fecGivesUpBeyondParity()
    {
        auto frags = split(1, payload(20'000, 1), true, 1400, 0.1, 32); // 15 data + 2 parity
        std::vector<Frag> kept;
        for (const auto& f : frags)
            if (f.h.index > 2) kept.push_back(f); // 3 data lost, 2 parity
        FrameAssembler a;
        feed(a, kept);
        QVERIFY(a.poll(0).empty());
        // Only the shortfall is requested: 3 missing - 2 parity = 1.
        auto n = a.collectNacks(5'000, {});
        QCOMPARE(n.size(), size_t(1));
        QCOMPARE(n[0].index, uint16_t(0));
    }

    void nackRequestsHolesThenRetries()
    {
        FrameAssembler a;
        feed(a, split(1, payload(3000, 1), true));
        QCOMPARE(a.poll(0).size(), size_t(1));
        auto f2 = split(2, payload(5000, 2), false); // 4 fragments
        f2.erase(f2.begin() + 1);
        feed(a, f2, 1000);
        FrameAssembler::NackPolicy pol;
        QVERIFY(a.collectNacks(1500, pol).empty()); // still inside reorder window
        auto n = a.collectNacks(3500, pol);
        QCOMPARE(n.size(), size_t(1));
        QCOMPARE(n[0].frameId, 2u);
        QCOMPARE(n[0].index, uint16_t(1));
        QVERIFY(a.collectNacks(5000, pol).empty());  // retry interval not over
        QCOMPARE(a.collectNacks(14000, pol).size(), size_t(1));
        QCOMPARE(a.collectNacks(25000, pol).size(), size_t(1));
        QVERIFY(a.collectNacks(40000, pol).empty()); // max tries reached

        // The resend completes the frame.
        auto again = split(2, payload(5000, 2), false);
        again[1].h.flags |= FragmentHeader::kRetransmit;
        a.insert(again[1].h, again[1].data.data(), again[1].data.size(), 41000);
        auto out = a.poll(41000);
        QCOMPARE(out.size(), size_t(1));
        QVERIFY(out[0].recovered);
        QCOMPARE(a.stats().retransmitsUseful, 1u);
    }

    void nackWholeMissingFrame()
    {
        FrameAssembler a;
        feed(a, split(1, payload(3000, 1), true));
        a.poll(0);
        feed(a, split(3, payload(3000, 3), false), 1000); // 2 vanished entirely
        QVERIFY(a.poll(1000).empty());
        QVERIFY(a.collectNacks(1000, {}).empty());
        auto n = a.collectNacks(4000, {});
        QCOMPARE(n.size(), size_t(1));
        QCOMPARE(n[0].frameId, 2u);
        QCOMPARE(n[0].index, NackItem::kWholeFrame);
        feed(a, split(2, payload(3000, 2), false), 4500);
        auto out = a.poll(4500);
        QCOMPARE(out.size(), size_t(2));
        QCOMPARE(out[0].id, 2u);
        QCOMPARE(out[1].id, 3u);
    }

    void resendParityRepairsLostResends()
    {
        const auto data = payload(9000, 5);
        std::vector<std::vector<uint8_t>> sent;
        packetizeFrame(7, 7000, true, 1, data.data(), data.size(), 1400,
                       [&](const uint8_t* p, size_t n) { sent.emplace_back(p, p + n); });
        QCOMPARE(sent.size(), size_t(7));
        auto insert = [](FrameAssembler& a, const std::vector<uint8_t>& p) {
            auto h = FragmentHeader::read(p.data(), p.size());
            QVERIFY(h);
            a.insert(*h, p.data() + FragmentHeader::kSize, p.size() - FragmentHeader::kSize, 0);
        };
        // 1, 3 and 4 lost; their resends get 2 parity.
        const std::vector<const std::vector<uint8_t>*> nacked = {&sent[4], &sent[1], &sent[3]};
        const auto par = resendParity(nacked);
        QCOMPARE(par.size(), size_t(resendParityCount(3)));
        QCOMPARE(par.size(), size_t(2));
        for (const auto& p : par) {
            auto h = FragmentHeader::read(p.data(), p.size());
            QVERIFY(h);
            QVERIFY(h->isParity() && h->isResendParity());
            QVERIFY(h->flags & FragmentHeader::kRetransmit);
            QVERIFY(h->flags & FragmentHeader::kKeyframe);
            QCOMPARE(h->frameId, 7u);
            QCOMPARE(h->groupBase, uint16_t(1));
            QCOMPARE(h->groupMask, uint64_t(0b1101));
            QCOMPARE(h->groupParity(), 2);
        }
        for (int drop : {0, 1}) {
            FrameAssembler a;
            for (int i : {0, 2, 5, 6}) insert(a, sent[size_t(i)]);
            // Resend parity for a frame we know nothing of is ignored.
            FrameAssembler empty;
            insert(empty, par[0]);
            QCOMPARE(empty.stats().resendParityReceived, 1u);
            QVERIFY(empty.poll(0).empty());
            // Only resend 3 arrives (drop 0), or nothing but the parity (drop 1).
            if (drop == 0) {
                auto r = sent[3];
                r[16] |= FragmentHeader::kRetransmit;
                insert(a, r);
            }
            insert(a, par[0]);
            if (drop == 1) QVERIFY(a.poll(0).empty()); // 3 missing, 1 parity
            insert(a, par[1]);
            auto out = a.poll(0);
            if (drop == 1) {
                QVERIFY(out.empty()); // 3 missing, 2 parity: still needs a NACK
                continue;
            }
            QCOMPARE(out.size(), size_t(1));
            QVERIFY(out[0].data == data);
            QVERIFY(out[0].recovered);
            QCOMPARE(out[0].captureUs, int64_t(7000));
            QCOMPARE(a.stats().resendParityRecovered, 2u);
        }
        // Parity first, data after: the last resend completes the group.
        FrameAssembler a;
        for (int i : {0, 2, 5, 6}) insert(a, sent[size_t(i)]);
        insert(a, par[1]);
        insert(a, par[0]);
        QVERIFY(a.poll(0).empty());
        insert(a, sent[4]);
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(1));
        QVERIFY(out[0].data == data);
    }

    void resendParityGroupsSpanUnder64()
    {
        const auto data = payload(100 * 200, 9);
        std::vector<std::vector<uint8_t>> sent;
        packetizeFrame(3, 0, false, 1, data.data(), data.size(), 230,
                       [&](const uint8_t* p, size_t n) { sent.emplace_back(p, p + n); });
        QCOMPARE(sent.size(), size_t(100));
        std::vector<const std::vector<uint8_t>*> nacked;
        for (int i : {2, 40, 65, 66, 99}) nacked.push_back(&sent[size_t(i)]);
        const auto par = resendParity(nacked);
        // Groups {2, 40, 65} and {66, 99}.
        QCOMPARE(par.size(), size_t(4));
        auto h0 = FragmentHeader::read(par[0].data(), par[0].size());
        auto h2 = FragmentHeader::read(par[2].data(), par[2].size());
        QVERIFY(h0 && h2);
        QCOMPARE(h0->groupBase, uint16_t(2));
        QCOMPARE(h0->groupMask, (uint64_t(1) << 0) | (uint64_t(1) << 38) | (uint64_t(1) << 63));
        QCOMPARE(h2->groupBase, uint16_t(66));
        QCOMPARE(h2->groupMask, uint64_t(1) | (uint64_t(1) << 33));
        // Lose 40 and 65 (group 1) and 99 (group 2): parity alone rebuilds them.
        FrameAssembler a;
        for (size_t i = 0; i < sent.size(); ++i) {
            if (i == 40 || i == 65 || i == 99) continue;
            auto h = FragmentHeader::read(sent[i].data(), sent[i].size());
            a.insert(*h, sent[i].data() + FragmentHeader::kSize, sent[i].size() - FragmentHeader::kSize, 0);
        }
        for (const auto& p : par) {
            auto h = FragmentHeader::read(p.data(), p.size());
            a.insert(*h, p.data() + FragmentHeader::kSize, p.size() - FragmentHeader::kSize, 0);
        }
        // (A P frame with no released reference: complete, not released.)
        QCOMPARE(a.stats().resendParityRecovered, 3u);
        QCOMPARE(a.stats().framesComplete, 1u);

        // A group naming indices past the frame is rejected.
        auto bad = par[2];
        bad[18] = 0;
        bad[19] = 80; // base 80 + bit 33 > 99
        QVERIFY(!FragmentHeader::read(bad.data(), bad.size()));
    }

    void protectedResendsUnderBurstLoss()
    {
        // GE bursts that also take resends: how many repaired frames need a
        // second NACK round, and what the resend parity costs.
        struct Case {
            const char* name;
            double loss, burst;
            int64_t owdUs;
        };
        const Case cases[] = {{"5% b4 rtt20", 0.05, 4, 10'000}, {"5% b2 rtt20", 0.05, 2, 10'000},
                              {"2% b3 rtt2", 0.02, 3, 1'000}, {"10% b4 rtt40", 0.10, 4, 20'000}};
        uint64_t lost[2] = {}, second[2] = {};
        for (const auto& c : cases) {
            uint64_t caseSecond[2] = {};
            for (bool protect : {false, true}) {
                NackSim::Result sum;
                double mean = 0, p95 = 0;
                const int seeds = 4;
                for (int s = 1; s <= seeds; ++s) {
                    NackSim sim;
                    sim.loss = c.loss;
                    sim.burst = c.burst;
                    sim.owdUs = c.owdUs;
                    sim.protect = protect;
                    sim.seed = uint32_t(s);
                    const auto r = sim.run();
                    sum.frames += r.frames;
                    sum.lost += r.lost;
                    sum.repaired += r.repaired;
                    sum.secondRound += r.secondRound;
                    sum.dataPkts += r.dataPkts;
                    sum.resentPkts += r.resentPkts;
                    sum.resendParityPkts += r.resendParityPkts;
                    sum.corrupt += r.corrupt;
                    mean += r.repairedMeanMs / seeds;
                    p95 += r.repairedP95Ms / seeds;
                }
                qInfo("%-13s %s: frames %llu (corrupt %llu) lost %llu repaired %llu second-round %llu (%.1f%%), "
                      "resent %.2f%% + parity %.2f%% of data, repaired latency mean %.1f p95 %.1f ms",
                      c.name, protect ? "protected" : "plain    ", (unsigned long long)sum.frames, (unsigned long long)sum.corrupt,
                      (unsigned long long)sum.lost, (unsigned long long)sum.repaired,
                      (unsigned long long)sum.secondRound, 100.0 * double(sum.secondRound) / double(sum.repaired),
                      100.0 * double(sum.resentPkts) / double(sum.dataPkts),
                      100.0 * double(sum.resendParityPkts) / double(sum.dataPkts), mean, p95);
                QCOMPARE(sum.corrupt, 0u);
                // Resend parity costs at most as much as the resends.
                QVERIFY(sum.resendParityPkts <= sum.resentPkts);
                QCOMPARE(sum.resendParityPkts == 0, !protect);
                caseSecond[protect] = sum.secondRound;
                lost[protect] += sum.lost;
                second[protect] += sum.secondRound;
            }
            // Measured: 104 -> 66, 164 -> 55, 103 -> 53, 314 -> 192.
            QVERIFY2(caseSecond[1] * 10 <= caseSecond[0] * 8,
                     qPrintable(QString("%1: %2 -> %3").arg(c.name).arg(caseSecond[0]).arg(caseSecond[1])));
        }
        QVERIFY(second[1] * 10 <= second[0] * 6); // 685 -> 366
        QVERIFY(lost[1] <= lost[0]);              // 7 -> 1
    }

    void frameIdWrapAround()
    {
        FrameAssembler a;
        feed(a, split(0xffffffffu, payload(100, 1), true));
        feed(a, split(0u, payload(100, 2), false));
        auto out = a.poll(0);
        QCOMPARE(out.size(), size_t(2));
        QCOMPARE(out[1].id, 0u);
    }
};

QTEST_GUILESS_MAIN(TestVideoPacketizer)
#include "test_video_packetizer.moc"
