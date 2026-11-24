#include "audio/audio_rate.h"

#include <QTest>

using p2p::audio::AudioRateController;
using p2p::audio::LossHintController;

namespace {
constexpr int64_t kOverhead = 57'600; // 72-byte headers at 100 packets/s
constexpr int64_t kVideoMin = 300'000;
constexpr int64_t kSec = 1'000'000;

AudioRateController make()
{
    AudioRateController::Config c;
    c.minBps = 12'000;
    c.maxBps = 48'000;
    c.overheadBps = kOverhead;
    return AudioRateController(c);
}
} // namespace

class TestAudioRate : public QObject {
    Q_OBJECT
private slots:
    void startsAtMaximumAndStaysThereOnAFastLink()
    {
        auto r = make();
        QCOMPARE(r.bitrate(), 48'000);
        for (int i = 0; i < 100; ++i) QVERIFY(!r.update(5'000'000, kVideoMin, i * 100'000));
        QCOMPARE(r.bitrate(), 48'000);
    }

    void dropsAtOnceToTheLargestStepThatFits()
    {
        auto r = make();
        // Controller floor: video min + 80 kbps -> 22.4 kbps left for speech.
        QVERIFY(r.update(kVideoMin + 80'000, kVideoMin, 0));
        QCOMPARE(r.bitrate(), 20'000);
    }

    void neverGoesBelowTheMinimum()
    {
        auto r = make();
        r.update(100'000, kVideoMin, 0);
        QCOMPARE(r.bitrate(), 12'000);
    }

    void climbsOneStepPerHold()
    {
        auto r = make();
        r.update(kVideoMin + 80'000, kVideoMin, 0);
        QCOMPARE(r.bitrate(), 20'000);
        // Plenty of room again: one step every 2 s, not straight to the top.
        int64_t t = kSec;
        QVERIFY(!r.update(5'000'000, kVideoMin, t));
        QVERIFY(!r.update(5'000'000, kVideoMin, t + kSec));
        QVERIFY(r.update(5'000'000, kVideoMin, t + 2 * kSec));
        QCOMPARE(r.bitrate(), 24'000);
        QVERIFY(r.update(5'000'000, kVideoMin, t + 4 * kSec));
        QCOMPARE(r.bitrate(), 32'000);
    }

    void aDipRestartsTheHold()
    {
        auto r = make();
        r.update(kVideoMin + 80'000, kVideoMin, 0); // 20k
        r.update(5'000'000, kVideoMin, kSec);
        r.update(kVideoMin + 80'000, kVideoMin, 2 * kSec); // back to the same allowance
        QVERIFY(!r.update(5'000'000, kVideoMin, 3 * kSec));
        QVERIFY(!r.update(5'000'000, kVideoMin, 4 * kSec));
        QCOMPARE(r.bitrate(), 20'000);
        QVERIFY(r.update(5'000'000, kVideoMin, 5 * kSec));
    }

    void audioOnlyCallsKeepTheMaximum()
    {
        // No video reserved: even the controller floor is plenty.
        auto r = make();
        QVERIFY(!r.update(80'000 + kOverhead, 0, 0));
        QCOMPARE(r.bitrate(), 48'000);
    }

    void customMaximumIsAStep()
    {
        AudioRateController::Config c;
        c.maxBps = 36'000;
        c.overheadBps = kOverhead;
        AudioRateController r(c);
        QCOMPARE(r.bitrate(), 36'000);
        r.update(kVideoMin + kOverhead + 33'000, kVideoMin, 0);
        QCOMPARE(r.bitrate(), 32'000);
        r.update(5'000'000, kVideoMin, kSec);
        QVERIFY(r.update(5'000'000, kVideoMin, 3 * kSec));
        QCOMPARE(r.bitrate(), 36'000);
    }

    // ---------------------------------------------------------------- loss hint

    void lossHintStartsLossyAndSettlesCleanAfterTheHold()
    {
        LossHintController h({});
        QCOMPARE(h.hint(), 10);
        QVERIFY(h.lossy());
        // Clean link: 10% until the clean reading has held for 5 s.
        int64_t t = 0;
        for (; t < 5 * kSec; t += 100'000) QVERIFY(!h.update(0.0, t));
        QCOMPARE(h.hint(), 10);
        QVERIFY(h.update(0.0, t));
        QCOMPARE(h.hint(), 2);
        QVERIFY(!h.lossy());
    }

    void lossHintRisesAtOnceAndNeverSitsInTheTrapBand()
    {
        LossHintController h({});
        for (int64_t t = 0; t <= 5 * kSec; t += 100'000) h.update(0.0, t);
        QCOMPARE(h.hint(), 2);
        // Any loss of 2% or more goes straight to the lossy minimum (never 4-6%).
        QVERIFY(h.update(0.03, 6 * kSec));
        QCOMPARE(h.hint(), 10);
        QVERIFY(h.update(0.183, 6 * kSec + 100'000));
        QCOMPARE(h.hint(), 19);
        QVERIFY(h.update(0.6, 6 * kSec + 200'000));
        QCOMPARE(h.hint(), 25); // cap
    }

    void lossHintHysteresis()
    {
        LossHintController h({});
        QVERIFY(h.update(0.2, 0));
        QCOMPARE(h.hint(), 20);
        // One point lower: within the dead band, never moves.
        for (int64_t t = 0; t < 10 * kSec; t += 100'000) QVERIFY(!h.update(0.19, t));
        // Lower for a while, but interrupted: the hold restarts.
        int64_t t = 10 * kSec;
        for (int i = 0; i < 40; ++i, t += 100'000) h.update(0.12, t);
        h.update(0.2, t);
        for (int i = 0; i < 40; ++i, t += 100'000) QVERIFY(!h.update(0.12, t));
        QCOMPARE(h.hint(), 20);
        for (int i = 0; i < 20; ++i, t += 100'000) h.update(0.12, t);
        QCOMPARE(h.hint(), 12);
        // 1.5%: below the entry threshold but above the exit one: stays lossy.
        for (int i = 0; i < 100; ++i, t += 100'000) h.update(0.015, t);
        QCOMPARE(h.hint(), 10);
        QVERIFY(h.lossy());
        // Below 1% for 5 s: clean.
        for (int i = 0; i < 51; ++i, t += 100'000) h.update(0.005, t);
        QCOMPARE(h.hint(), 2);
        // 1.5% from clean doesn't re-enter; 2% does.
        QVERIFY(!h.update(0.015, t));
        QVERIFY(h.update(0.02, t));
        QCOMPARE(h.hint(), 10);
    }

    void lossHintCustomLossyMinimum()
    {
        LossHintController::Config c;
        c.lossyPct = 15;
        LossHintController h(c);
        QCOMPARE(h.hint(), 15);
        QVERIFY(!h.update(0.05, 0));
        QCOMPARE(h.hint(), 15);
    }
};

QTEST_GUILESS_MAIN(TestAudioRate)
#include "test_audio_rate.moc"
