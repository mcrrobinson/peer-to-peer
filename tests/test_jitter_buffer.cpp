#include "audio/audio_pipeline.h"
#include "audio/jitter_buffer.h"

#include <QTest>

#include <functional>
#include <random>
#include <string>

using namespace p2p::audio;
using Action = JitterBuffer::Action;

namespace {
constexpr int64_t kFrameUs = 10'000;

EncodedFrame frame(uint32_t seq, int64_t arrivalUs, int slotCount = 1)
{
    EncodedFrame f;
    f.seq = seq;
    f.timestamp = seq * 480;
    f.slotCount = slotCount;
    f.arrivalUs = arrivalUs;
    f.data = {uint8_t(seq & 0xff)};
    return f;
}

// Virtual-time playout: frames of |slotsAt(seq)| slots are sent when
// complete and arrive 5 ms + U(0, jitterUs) later; every 10 ms the player
// pulls until it holds 10 ms of audio, as AudioPipeline::process() does.
struct PlayoutSim {
    uint64_t underruns = 0, conceals = 0, decodedSlots = 0;
    double avgBufferedMs = 0;
};
template <typename SlotsAt>
PlayoutSim simulatePlayout(SlotsAt slotsAt, int64_t jitterUs, int seconds, uint32_t seed)
{
    JitterBuffer jb;
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int64_t> jit(0, jitterUs);
    struct Pending { int64_t at; EncodedFrame f; };
    std::vector<Pending> inFlight;
    uint32_t nextSeq = 0;
    int64_t buffered = 0; // decoded samples not yet played
    PlayoutSim r;
    double sumBuffered = 0;
    int ticks = 0;
    for (int64_t t = 0; t < int64_t(seconds) * 1'000'000; t += 1000) {
        // Sender: a frame leaves once its last sample has been captured.
        while (true) {
            const int n = slotsAt(nextSeq);
            const int64_t end = int64_t(nextSeq + uint32_t(n)) * kFrameUs;
            if (end > t) break;
            inFlight.push_back({end + 5'000 + jit(rng), frame(nextSeq, 0, n)});
            nextSeq += uint32_t(n);
        }
        for (size_t i = 0; i < inFlight.size();) {
            if (inFlight[i].at <= t) {
                inFlight[i].f.arrivalUs = inFlight[i].at;
                jb.insert(std::move(inFlight[i].f));
                inFlight.erase(inFlight.begin() + long(i));
            } else {
                ++i;
            }
        }
        if (t % kFrameUs != 0) continue;
        while (buffered < 480) {
            const auto p = jb.pull();
            if (p.action == Action::Underrun) ++r.underruns;
            if (p.action == Action::Conceal) ++r.conceals;
            if (p.action == Action::Decode) r.decodedSlots += uint64_t(p.slotCount);
            buffered += (p.action == Action::Decode || p.action == Action::Conceal ? p.slotCount : 1) * 480;
        }
        buffered -= 480;
        if (t > 1'000'000) {
            sumBuffered += double(buffered + int64_t(jb.levelFrames()) * 480) / 48.0;
            ++ticks;
        }
    }
    r.avgBufferedMs = ticks ? sumBuffered / ticks : 0;
    return r;
}
} // namespace

class TestJitterBuffer : public QObject {
    Q_OBJECT
private slots:
    void silenceUntilStarted()
    {
        JitterBuffer jb;
        QCOMPARE(jb.pull().action, Action::Silence);
        jb.insert(frame(100, 0));
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Decode); // LAN target = 1 frame
        QCOMPARE(r.frame.seq, 100u);
    }

    void inOrderPlayout()
    {
        JitterBuffer jb;
        for (uint32_t s = 0; s < 50; ++s) {
            jb.insert(frame(s, s * kFrameUs));
            auto r = jb.pull();
            QCOMPARE(r.action, Action::Decode);
            QCOMPARE(r.frame.seq, s);
        }
        QCOMPARE(jb.targetFrames(), 1);
        QCOMPARE(jb.stats().concealed, 0u);
        QCOMPARE(jb.stats().underruns, 0u);
    }

    void lossIsConcealedWithNextFrame()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 0));
        QCOMPARE(jb.pull().action, Action::Decode);
        // seq 1 lost, 2 arrives
        jb.insert(frame(2, 2 * kFrameUs));
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Conceal);
        QCOMPARE(r.frame.seq, 2u);   // handed over for FEC/DRED
        QCOMPARE(r.distance, 1);
        r = jb.pull();
        QCOMPARE(r.action, Action::Decode);
        QCOMPARE(r.frame.seq, 2u);
        QCOMPARE(jb.stats().concealed, 1u);
        // the lost packet turning up late is discarded
        jb.insert(frame(1, 3 * kFrameUs));
        QCOMPARE(jb.stats().late, 1u);
    }

    void burstLossReportsDistance()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 0));
        jb.pull();
        jb.insert(frame(4, 4 * kFrameUs)); // 1,2,3 lost
        for (int d = 3; d >= 1; --d) {
            auto r = jb.pull();
            QCOMPARE(r.action, Action::Conceal);
            QCOMPARE(r.distance, d);
        }
        QCOMPARE(jb.pull().frame.seq, 4u);
    }

    void lateArrivalAfterUnderrunRaisesTarget()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 0));
        jb.pull();
        QCOMPARE(jb.pull().action, Action::Underrun); // seq 1 not here yet, nothing newer
        QCOMPARE(jb.targetFrames(), 1);               // not yet known to be late
        jb.insert(frame(1, 12'000));                  // 2 ms late: jitter alone keeps target 1
        QCOMPARE(jb.targetFrames(), 2);
        QCOMPARE(jb.stats().lateAfterWait, 1u);
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Decode);
        QCOMPARE(r.frame.seq, 1u);
    }

    void lossAfterUnderrunDoesNotRaiseTarget()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 0));
        jb.pull();
        QCOMPARE(jb.pull().action, Action::Underrun); // seq 1 awaited...
        jb.insert(frame(2, 20'000));                  // ...but 2 shows up: 1 was lost
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Conceal);
        QCOMPARE(r.distance, 1);
        QCOMPARE(jb.pull().frame.seq, 2u);
        jb.insert(frame(1, 21'000)); // straggler is just late, no boost
        QCOMPARE(jb.targetFrames(), 1);
        QCOMPARE(jb.stats().late, 1u);
    }

    void jitterRaisesTarget()
    {
        JitterBuffer jb;
        // Every 4th packet is 35 ms late.
        for (uint32_t s = 0; s < 200; ++s)
            jb.insert(frame(s, s * kFrameUs + (s % 4 == 0 ? 35'000 : 0)));
        QVERIFY2(jb.jitterP95Ms() > 30, qPrintable(QString::number(jb.jitterP95Ms())));
        QCOMPARE(jb.targetFrames(), 4); // ceil((35 + 2) / 10)
    }

    void excessDepthIsTrimmed()
    {
        JitterBuffer jb;
        // A burst of 10 frames arrives at once, then steady flow (and nobody
        // drains it, unlike the real playout resampler). The burst
        // reads as ~90 ms of jitter until it leaves the 200-packet window,
        // after which the target falls back and the excess is trimmed.
        for (uint32_t s = 0; s < 10; ++s) jb.insert(frame(s, 0));
        uint32_t next = 10;
        for (int i = 0; i < 500; ++i) {
            jb.insert(frame(next, int64_t(next) * kFrameUs));
            ++next;
            jb.pull();
        }
        QVERIFY(jb.stats().dropped > 0);
        QCOMPARE(jb.targetFrames(), 1);
        QVERIFY(jb.levelFrames() <= jb.targetFrames() + 6);
    }

    void startupBacklogIsDiscarded()
    {
        // 3 s of steadily paced audio queues up before playout starts (the
        // first LAN call on the Mac): play from the newest, not the oldest.
        JitterBuffer jb;
        for (uint32_t s = 0; s < 300; ++s) jb.insert(frame(s, int64_t(s) * kFrameUs));
        const int target = jb.targetFrames();
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Decode);
        QCOMPARE(r.frame.seq, uint32_t(300 - target));
        QCOMPARE(jb.stats().dropped, uint64_t(300 - target));
        QCOMPARE(jb.levelFrames(), target - 1);
    }

    void stallBacklogIsDiscarded()
    {
        // Steady flow, then a 1 s stall whose audio all arrives at once. It
        // reads as jitter (the target rises), but the excess beyond that goes
        // in one step rather than draining for seconds.
        JitterBuffer jb;
        uint32_t next = 0;
        for (; next < 300; ++next) {
            jb.insert(frame(next, int64_t(next) * kFrameUs));
            jb.pull();
        }
        for (int i = 0; i < 100; ++i) jb.pull(); // underruns hold the playhead
        const int64_t burstAt = int64_t(next + 100) * kFrameUs;
        for (int i = 0; i < 100; ++i, ++next) jb.insert(frame(next, burstAt));
        const int target = jb.targetFrames();
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Decode);
        QCOMPARE(r.frame.seq, next - uint32_t(target));
        QCOMPARE(jb.levelFrames(), target - 1);
        QCOMPARE(jb.stats().dropped, uint64_t(100 - target));
    }

    void twentyMsFramesPlayInOrder()
    {
        JitterBuffer jb;
        for (uint32_t s = 0; s < 100; s += 2) {
            jb.insert(frame(s, int64_t(s + 2) * kFrameUs, 2));
            QCOMPARE(jb.levelFrames(), 2);
            auto r = jb.pull();
            QCOMPARE(r.action, Action::Decode);
            QCOMPARE(r.frame.seq, s);
            QCOMPARE(r.slotCount, 2);
        }
        QCOMPARE(jb.stats().concealed, 0u);
        QCOMPARE(jb.stats().underruns, 0u);
        QCOMPARE(jb.targetFrames(), 1);
    }

    void mixedFrameSizesPlayInOrder()
    {
        JitterBuffer jb;
        const std::vector<std::pair<uint32_t, int>> frames{{0, 1}, {1, 1}, {2, 2}, {4, 2}, {6, 1}, {7, 2}, {9, 1}};
        for (auto [seq, n] : frames) jb.insert(frame(seq, int64_t(seq + uint32_t(n)) * kFrameUs, n));
        QCOMPARE(jb.levelFrames(), 10);
        for (auto [seq, n] : frames) {
            auto r = jb.pull();
            QCOMPARE(r.action, Action::Decode);
            QCOMPARE(r.frame.seq, seq);
            QCOMPARE(r.slotCount, n);
        }
        QCOMPARE(jb.stats().concealed, 0u);
    }

    void lostTwentyMsFrameIsConcealedWhole()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 20'000, 2));
        QCOMPARE(jb.pull().action, Action::Decode);
        jb.insert(frame(4, 60'000, 2)); // seq 2 (20 ms) lost
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Conceal);
        QCOMPARE(r.distance, 2);   // in 10 ms slots: DRED offset 960 samples
        QCOMPARE(r.slotCount, 2);  // one 20 ms frame: LBRR in seq 4 covers exactly it
        r = jb.pull();
        QCOMPARE(r.action, Action::Decode);
        QCOMPARE(r.frame.seq, 4u);
        QCOMPARE(jb.stats().concealed, 1u);
    }

    void burstOfTwentyMsFramesConcealedFrameByFrame()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 20'000, 2));
        jb.pull();
        jb.insert(frame(6, 80'000, 2)); // 2 and 4 lost
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Conceal);
        QCOMPARE(r.distance, 4);
        QCOMPARE(r.slotCount, 2);
        r = jb.pull();
        QCOMPARE(r.distance, 2);
        QCOMPARE(r.slotCount, 2);
        QCOMPARE(jb.pull().frame.seq, 6u);
    }

    void lossAtASwitchToTwentyMsConcealsTheShortGap()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 10'000));
        jb.pull();
        jb.insert(frame(2, 40'000, 2)); // seq 1 (10 ms) lost just before the switch
        auto r = jb.pull();
        QCOMPARE(r.action, Action::Conceal);
        QCOMPARE(r.distance, 1);
        QCOMPARE(r.slotCount, 1);
        r = jb.pull();
        QCOMPARE(r.frame.seq, 2u);
        QCOMPARE(r.slotCount, 2);
    }

    void frameSizeSwitchIsNotJitter()
    {
        // A 20 ms frame leaves 10 ms later relative to its timestamp than a
        // 10 ms one; measured from frame ends, the switch adds no jitter.
        JitterBuffer jb;
        uint32_t s = 0;
        for (; s < 100; ++s) jb.insert(frame(s, int64_t(s + 1) * kFrameUs + 5'000));
        for (; s < 200; s += 2) jb.insert(frame(s, int64_t(s + 2) * kFrameUs + 5'000, 2));
        QCOMPARE(jb.jitterP95Ms(), 0.0);
        QCOMPARE(jb.targetFrames(), 1);
    }

    void virtualPlayoutWithTwentyMsFrames()
    {
        // 10 ms, 20 ms, and switching every 0.5 s, each with 0-3 ms jitter
        // over several seeds: no underruns once playing, and 20 ms frames
        // cost about one extra slot of buffering, not more.
        struct Case { const char* name; std::function<int(uint32_t)> slotsAt; };
        const Case cases[] = {
            {"10 ms", [](uint32_t) { return 1; }},
            {"20 ms", [](uint32_t) { return 2; }},
            {"switching", [](uint32_t seq) { return (seq / 50) % 2 ? 2 : 1; }},
        };
        double avg10 = 0, avg20 = 0;
        for (const auto& c : cases) {
            for (uint32_t seed = 1; seed <= 5; ++seed) {
                const auto r = simulatePlayout(c.slotsAt, 3'000, 10, seed);
                qInfo("%s seed %u: underruns %llu conceals %llu decoded %llu slots, buffered avg %.1f ms", c.name, seed,
                      (unsigned long long)r.underruns, (unsigned long long)r.conceals,
                      (unsigned long long)r.decodedSlots, r.avgBufferedMs);
                QVERIFY2(r.underruns <= 1, c.name); // at most one while the target settles
                QCOMPARE(r.conceals, 0u);
                QVERIFY(r.decodedSlots >= 990);
                if (c.name == std::string("10 ms")) avg10 += r.avgBufferedMs / 5;
                if (c.name == std::string("20 ms")) avg20 += r.avgBufferedMs / 5;
            }
        }
        QVERIFY2(avg20 - avg10 <= 12.0, qPrintable(QStringLiteral("%1 vs %2 ms").arg(avg20).arg(avg10)));
    }

    void headerRoundTripsAndExtendsAcrossWraps()
    {
        using p2p::audio::AudioPipeline;
        uint8_t h[AudioPipeline::kHeaderBytes];
        const int64_t base = 5'000'000'000LL; // ~1.4 h of sender uptime
        const int64_t offset = -1'234'567;    // sender clock - receiver clock
        uint32_t last = 0;
        // Sequence numbers well past several u16 wraps, capture times past a u32 (10 us) wrap.
        for (uint32_t i = 0; i < 300'000; i += 7) {
            const uint32_t seq = 65'000 + i;
            const int64_t cap = base + int64_t(i) * 10'000 + 42'000'000'000LL;
            AudioPipeline::writeHeader(h, seq, cap);
            uint32_t s = 0;
            int64_t c = 0;
            const int64_t arrival = cap - offset + 7'000; // 7 ms after capture, receiver clock
            AudioPipeline::readHeader(h, last, arrival + offset, &s, &c);
            if (last == 0) {
                QCOMPARE(s, 0x10000u + (seq & 0xffff));
            } else {
                QCOMPARE(s - last, 7u); // extended continuously across wraps
            }
            QCOMPARE(c, cap / 10 * 10);
            last = s;
        }
        // A reordered packet from just before the newest one extends downwards.
        AudioPipeline::writeHeader(h, 65'000 + 300'000 - 3, base);
        uint32_t s = 0;
        int64_t c = 0;
        AudioPipeline::readHeader(h, last, base + 5'000, &s, &c);
        QVERIFY(int32_t(s - last) < 0);
        QCOMPARE(c, base);
        // Without a clock offset estimate yet, the capture time is still
        // exact while the clocks are within ~6 h of each other.
        AudioPipeline::writeHeader(h, 1, base);
        AudioPipeline::readHeader(h, 0, base + 3LL * 3600 * 1'000'000, &s, &c);
        QCOMPARE(c, base);
    }

    void duplicatesIgnored()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 0));
        jb.insert(frame(0, 1));
        QCOMPARE(jb.stats().duplicates, 1u);
    }

    void largeJumpResets()
    {
        JitterBuffer jb;
        jb.insert(frame(0, 0));
        jb.pull();
        jb.insert(frame(100000, 1));
        QCOMPARE(jb.stats().resets, 1u);
        QCOMPARE(jb.pull().frame.seq, 100000u);
    }
};

QTEST_GUILESS_MAIN(TestJitterBuffer)
#include "test_jitter_buffer.moc"
