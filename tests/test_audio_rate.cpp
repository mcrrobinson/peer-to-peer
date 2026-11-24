#include "audio/audio_rate.h"

#include <QTest>

using p2p::audio::AudioRateController;

namespace {
constexpr int64_t kOverhead = 57'600; // 72-byte headers at 100 packets/s
constexpr int64_t kVideoMin = 300'000;
constexpr int64_t kSec = 1'000'000;

// Bitrate steps alone (10 ms frames throughout).
AudioRateController make()
{
    AudioRateController::Config c;
    c.minBps = 12'000;
    c.maxBps = 48'000;
    c.overheadBps = kOverhead;
    c.longFrames = false;
    return AudioRateController(c);
}

// As the pipeline runs it: 62-byte headers per packet, 20 ms frames allowed.
constexpr int64_t kOverhead62 = 49'600;
AudioRateController makeWithLongFrames()
{
    AudioRateController::Config c;
    c.overheadBps = kOverhead62;
    return AudioRateController(c);
}

// Wire rate of the current choice: payload plus headers at its packet rate.
int64_t wireBps(const AudioRateController& r, int64_t overhead10)
{
    return r.bitrate() + overhead10 * 10 / r.frameMs();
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

    void floorRegimeSwitchesTo20msFrames()
    {
        // At the controller floor 10 ms frames would leave 24 kbps for speech
        // under 50 kbps of headers; 20 ms frames halve the headers.
        auto r = makeWithLongFrames();
        QCOMPARE(r.frameMs(), 10);
        QVERIFY(r.update(kVideoMin + 80'000, kVideoMin, 0));
        QCOMPARE(r.frameMs(), 20);
        QCOMPARE(r.bitrate(), 24'000); // capped at the low-rate threshold
        QCOMPARE(wireBps(r, kOverhead62), 48'800);
        // The old 10 ms framing with 72-byte headers at the same allowance: 20 kbps for 77.6 kbps.
        auto old = make();
        old.update(kVideoMin + 80'000, kVideoMin, 0);
        QCOMPARE(old.bitrate(), 20'000);
        QCOMPARE(wireBps(old, kOverhead), 77'600);
    }

    void twentyMsFramesNeedRoomForFortyKbpsToLeave()
    {
        auto r = makeWithLongFrames();
        r.update(kVideoMin + 80'000, kVideoMin, 0);
        QCOMPARE(r.frameMs(), 20);
        // 32 kbps at 10 ms would fit, but that is inside the hysteresis band.
        const int64_t band = kVideoMin + kOverhead62 + 32'000;
        for (int i = 1; i <= 50; ++i) r.update(band, kVideoMin, i * 100'000);
        QCOMPARE(r.frameMs(), 20);
        // Room for 40 kbps at 10 ms: back after the 2 s hold, at the same bitrate.
        const int64_t roomy = kVideoMin + kOverhead62 + 40'000;
        int64_t t = 6 * kSec;
        QVERIFY(!r.update(roomy, kVideoMin, t));
        QVERIFY(!r.update(roomy, kVideoMin, t + kSec));
        QCOMPARE(r.frameMs(), 20);
        QVERIFY(r.update(roomy, kVideoMin, t + 2 * kSec));
        QCOMPARE(r.frameMs(), 10);
        QCOMPARE(r.bitrate(), 24'000);
        // ...and climbs one step per hold from there.
        QVERIFY(!r.update(roomy, kVideoMin, t + 3 * kSec));
        QVERIFY(r.update(roomy, kVideoMin, t + 4 * kSec));
        QCOMPARE(r.bitrate(), 32'000);
        QCOMPARE(r.frameMs(), 10);
    }

    void noisyTargetAroundTheThresholdDoesNotFlap()
    {
        auto r = makeWithLongFrames();
        int switches = 0, last = r.frameMs();
        for (int i = 0; i < 200; ++i) {
            // 10 ms allowance alternating between 24 and 32 kbps every 100 ms.
            const int64_t target = kVideoMin + kOverhead62 + (i % 2 ? 32'000 : 24'000);
            r.update(target, kVideoMin, i * 100'000);
            if (r.frameMs() != last) ++switches;
            last = r.frameMs();
        }
        QCOMPARE(switches, 1);
        QCOMPARE(r.frameMs(), 20);
    }

    void dipWhileLeavingRestartsTheHold()
    {
        auto r = makeWithLongFrames();
        r.update(kVideoMin + 80'000, kVideoMin, 0);
        const int64_t roomy = kVideoMin + kOverhead62 + 48'000;
        r.update(roomy, kVideoMin, kSec);
        r.update(kVideoMin + 80'000, kVideoMin, 2 * kSec); // dip
        QVERIFY(!r.update(roomy, kVideoMin, 3 * kSec));
        QVERIFY(!r.update(roomy, kVideoMin, 4 * kSec));
        QCOMPARE(r.frameMs(), 20);
        QVERIFY(r.update(roomy, kVideoMin, 5 * kSec));
        QCOMPARE(r.frameMs(), 10);
    }

    void fastLinksAndAudioOnlyCallsKeep10msFrames()
    {
        auto r = makeWithLongFrames();
        for (int i = 0; i < 50; ++i) r.update(5'000'000, kVideoMin, i * 100'000);
        QCOMPARE(r.frameMs(), 10);
        QVERIFY(!r.update(80'000 + kOverhead62, 0, 6 * kSec));
        QCOMPARE(r.frameMs(), 10);
        QCOMPARE(r.bitrate(), 48'000);
    }

    void verySlowLinkUses20msAtTheMinimum()
    {
        auto r = makeWithLongFrames();
        r.update(100'000, kVideoMin, 0);
        QCOMPARE(r.frameMs(), 20);
        QCOMPARE(r.bitrate(), 12'000);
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
};

QTEST_GUILESS_MAIN(TestAudioRate)
#include "test_audio_rate.moc"
