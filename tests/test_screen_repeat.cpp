// Screen repeat policy (screen_repeat_policy.h): the schedule itself, and a
// virtual-time model of a sparse screen share -- bursts of changes, then
// idle -- through a pacer that makes the sender skip frames and a link that
// loses whole frames. Measures how long the receiver shows a stale picture
// after the last change of a burst, with the old flat 1 s repeat and the
// change-driven schedule. Deterministic (seeded).
#include "video/screen_repeat_policy.h"

#include <QtTest>

#include <algorithm>
#include <deque>
#include <random>

using namespace p2p::video;

namespace {

struct Scenario {
    const char* name;
    double loss = 0;           // whole frames lost on the way (what FEC / NACK left)
    int64_t burstFirstUs = 0;  // pacer time of the first new picture of a burst
    int64_t burstNextUs = 0;   // ... of each further one
    int64_t repeatUs = 1'000;  // ... of a repeat (near-empty P-frame)
    int64_t recoveryUs = 0;    // ... of a recovery frame
};

struct Result {
    std::vector<int64_t> staleUs; // per burst: last change -> receiver shows it
    int64_t frames = 0, repeats = 0, skipped = 0;
    double seconds = 0;
    int64_t pct(double p) const
    {
        if (staleUs.empty()) return 0;
        auto v = staleUs;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, size_t(p * double(v.size())))];
    }
    int64_t max() const { return staleUs.empty() ? 0 : *std::max_element(staleUs.begin(), staleUs.end()); }
};

// 1 ms steps. Sender: 30 fps screen; a burst is 1-4 changes 33 ms apart,
// bursts 0.5-3 s apart. Frames are skipped while the pacer holds more than
// 1.5 frame times (video_stream.cpp). A received frame after a gap in ids
// breaks decoding until a recovery frame (asked for again every 100 ms)
// arrives; the sender answers a request with a repeat at once
// (requestFrame), as the screen sources do.
Result simulate(const Scenario& sc, const RepeatSchedule& sched, uint32_t seed)
{
    constexpr int64_t kStep = 1'000, kDuration = 120'000'000, kOneWay = 20'000, kSkipAbove = 50'000;
    constexpr int64_t kFrameGap = 33'333;
    std::mt19937 rng(seed), lossRng(seed * 7919u + 1); // content, link: same bursts either way
    std::uniform_int_distribution<int64_t> burstGap(500'000, 3'000'000);
    std::uniform_int_distribution<int> burstLen(1, 4);
    std::uniform_real_distribution<double> uni(0, 1);

    struct Frame {
        uint32_t id;
        int version;
        bool recovery;
        int64_t arrivesUs;
        bool lost;
    };
    RepeatPolicy policy(sched);
    Result r;
    std::deque<Frame> inFlight;
    std::deque<int64_t> requests; // recovery requests on their way to the sender
    int64_t backlog = 0, nextBurst = 200'000, nextChange = -1;
    int left = 0, version = 0;
    uint32_t nextId = 0;
    bool recoverPending = false;
    std::vector<std::pair<int, int64_t>> burstEnds; // (last version of the burst, its time)
    // Receiver.
    int64_t lastId = -1, lastRequest = -1'000'000;
    bool broken = false;
    int shown = 0;
    std::vector<int64_t> shownAt(1, 0); // version -> when first shown

    // The picture goes to the encoder (or is skipped). What it costs on the
    // link depends on what the encoder hasn't seen yet.
    int encodedVersion = 0, burstFirstVersion = 1;
    auto deliver = [&](int64_t t, bool fresh) {
        policy.delivered(t, fresh);
        if (backlog > kSkipAbove) {
            ++r.skipped;
            policy.skipped();
            return;
        }
        const bool rec = recoverPending;
        recoverPending = false;
        int64_t cost = encodedVersion < burstFirstVersion ? sc.burstFirstUs
                       : version > encodedVersion         ? sc.burstNextUs
                                                          : sc.repeatUs;
        if (rec) cost = std::max(cost, sc.recoveryUs);
        encodedVersion = version;
        backlog += cost;
        inFlight.push_back({nextId++, version, rec, t + backlog + kOneWay, uni(lossRng) < sc.loss});
        ++r.frames;
        if (!fresh) ++r.repeats;
    };

    for (int64_t t = 0; t < kDuration; t += kStep) {
        backlog = std::max<int64_t>(0, backlog - kStep);
        // Sender.
        while (!requests.empty() && requests.front() <= t) {
            requests.pop_front();
            recoverPending = true;
            if (version > 0) deliver(t, false);
        }
        bool changed = false;
        if (t >= nextBurst && left == 0) {
            left = burstLen(rng);
            nextChange = t;
            burstFirstVersion = version + 1;
        }
        if (left > 0 && t >= nextChange) {
            ++version;
            shownAt.push_back(-1);
            deliver(t, true);
            changed = true;
            if (--left == 0) {
                burstEnds.push_back({version, t});
                nextBurst = t + burstGap(rng);
            } else {
                nextChange = t + kFrameGap;
            }
        }
        if (!changed && version > 0 && policy.due(t)) deliver(t, false);

        // Receiver.
        while (!inFlight.empty() && inFlight.front().arrivesUs <= t) {
            const Frame f = inFlight.front();
            inFlight.pop_front();
            if (f.lost) continue;
            const bool gap = int64_t(f.id) != lastId + 1;
            lastId = f.id;
            if (f.recovery) broken = false;
            else if (gap) broken = true;
            if (broken) {
                if (t - lastRequest >= 100'000) {
                    requests.push_back(t + kOneWay);
                    lastRequest = t;
                }
                continue;
            }
            for (int v = shown + 1; v <= f.version; ++v) shownAt[size_t(v)] = t;
            shown = std::max(shown, f.version);
        }
    }
    for (auto [v, at] : burstEnds)
        if (shownAt[size_t(v)] >= 0) r.staleUs.push_back(shownAt[size_t(v)] - at);
        else if (at < kDuration - 5'000'000) r.staleUs.push_back(kDuration - at); // never shown
    r.seconds = double(kDuration) / 1e6;
    return r;
}

const Scenario kScenarios[] = {
    // A tight link (~1-2 Mbps): a scroll's first frame takes 90 ms to
    // leave, so follow-ups are skipped. No loss.
    {"skips", 0.0, 90'000, 40'000, 1'000, 30'000},
    // A fast link with 3% residual whole-frame loss: no skips.
    {"loss3", 0.03, 8'000, 4'000, 500, 4'000},
    // Both.
    {"skips+loss3", 0.03, 90'000, 40'000, 1'000, 30'000},
};

} // namespace

class TestScreenRepeat : public QObject {
    Q_OBJECT
private slots:
    void scheduleAfterChange()
    {
        RepeatPolicy p;
        QCOMPARE(p.nextDueUs(), INT64_MAX);
        p.delivered(1'000'000, true);
        QCOMPARE(p.nextDueUs(), 1'050'000);
        QVERIFY(!p.due(1'049'999));
        QVERIFY(p.due(1'050'000));
        p.delivered(1'051'000, false);
        QCOMPARE(p.nextDueUs(), 1'150'000);
        p.delivered(1'150'000, false);
        QCOMPARE(p.nextDueUs(), 1'400'000);
        p.delivered(1'400'000, false);
        QCOMPARE(p.nextDueUs(), 2'400'000); // then once a second
        p.delivered(2'400'000, false);
        QCOMPARE(p.nextDueUs(), 3'400'000);
        // A new picture starts over.
        p.delivered(3'000'000, true);
        QCOMPARE(p.nextDueUs(), 3'050'000);
        // A late timer (or a requestFrame) past several steps skips them.
        p.delivered(3'200'000, false);
        QCOMPARE(p.nextDueUs(), 3'400'000);
    }

    void skippedPictureIsOfferedAgain()
    {
        RepeatPolicy p;
        p.delivered(0, true);
        p.skipped();
        QVERIFY(p.skipPending());
        QCOMPARE(p.nextDueUs(), 50'000);
        p.delivered(50'000, false); // skipped again
        p.skipped();
        QCOMPARE(p.nextDueUs(), 100'000);
        p.delivered(100'000, false); // taken: counts as the change
        QVERIFY(!p.skipPending());
        QCOMPARE(p.nextDueUs(), 150'000);
        // A new picture replaces a pending retry.
        p.skipped();
        p.delivered(120'000, true);
        QVERIFY(!p.skipPending());
        QCOMPARE(p.nextDueUs(), 170'000);
    }

    void flatScheduleIsTheOldBehaviour()
    {
        RepeatPolicy p(RepeatSchedule::flat());
        p.delivered(0, true);
        p.skipped();
        QVERIFY(!p.skipPending());
        QCOMPARE(p.nextDueUs(), 1'000'000);
        p.delivered(1'000'000, false);
        QCOMPARE(p.nextDueUs(), 2'000'000);
    }

    // Staleness after the last change of each burst, 5 seeds x 120 s, flat
    // 1 s repeats vs the change-driven schedule.
    void sparseShareStaleness()
    {
        for (const auto& sc : kScenarios) {
            Result flat, now;
            for (uint32_t seed = 1; seed <= 5; ++seed) {
                auto a = simulate(sc, RepeatSchedule::flat(), seed);
                auto b = simulate(sc, RepeatSchedule{}, seed);
                flat.staleUs.insert(flat.staleUs.end(), a.staleUs.begin(), a.staleUs.end());
                now.staleUs.insert(now.staleUs.end(), b.staleUs.begin(), b.staleUs.end());
                flat.frames += a.frames, flat.repeats += a.repeats, flat.skipped += a.skipped, flat.seconds += a.seconds;
                now.frames += b.frames, now.repeats += b.repeats, now.skipped += b.skipped, now.seconds += b.seconds;
            }
            auto line = [](const char* what, const Result& r) {
                qInfo("  %-6s stale ms p50 %4lld p95 %4lld p99 %4lld max %4lld | %5.2f frames/s (%.2f repeats/s), %lld "
                      "skipped, %zu bursts",
                      what, (long long)r.pct(0.5) / 1000, (long long)r.pct(0.95) / 1000, (long long)r.pct(0.99) / 1000,
                      (long long)r.max() / 1000, double(r.frames) / r.seconds, double(r.repeats) / r.seconds,
                      (long long)r.skipped, r.staleUs.size());
            };
            qInfo("%s:", sc.name);
            line("flat", flat);
            line("change", now);
            // The schedule must cut the tail (a skipped or lost last change
            // waited up to the 1 s repeat) and keep the typical case.
            QVERIFY2(now.pct(0.99) * 2 < flat.pct(0.99), sc.name);
            QVERIFY2(now.max() * 2 < flat.max(), sc.name);
            QVERIFY2(now.pct(0.5) <= flat.pct(0.5), sc.name);
            // Repeats stay cheap: at most 4 per burst plus 1/s.
            QVERIFY2(double(now.repeats) / now.seconds < 4.0 * double(now.staleUs.size()) / now.seconds + 1.5, sc.name);
        }
    }
};

QTEST_GUILESS_MAIN(TestScreenRepeat)
#include "test_screen_repeat.moc"
