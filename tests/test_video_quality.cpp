#include "video/clip_source.h"
#include "video/video_quality.h"
#include "video/video_source.h"

#include <QTemporaryFile>
#include <QTest>

#include <cstring>

using namespace p2p::video;

namespace {
VideoFrame pattern(int w, int h, uint32_t n, int detail)
{
    VideoFrame f;
    f.allocate(w, h);
    TestPatternSource::render(f, n, detail);
    return f;
}

// |src| resized to w x h (luma only; chroma neutral), as the sender's
// ladder would before encoding.
std::shared_ptr<VideoFrame> resized(const VideoFrame& src, int w, int h)
{
    auto f = std::make_shared<VideoFrame>();
    f->allocate(w, h);
    scalePlaneBilinear(src.y(), src.width, src.height, src.width, f->y(), w, h, w);
    std::memset(f->uv(), 128, size_t(w) * size_t(h) / 2);
    return f;
}

// Deterministic +-|amp| noise below the code strip: "lightly compressed".
void addNoise(VideoFrame& f, int amp)
{
    uint32_t seed = 12345;
    for (int y = TestPatternSource::kStripBottom; y < f.height; ++y)
        for (int x = 0; x < f.width; ++x) {
            seed = seed * 1664525u + 1013904223u;
            uint8_t& p = f.y()[size_t(y) * size_t(f.width) + size_t(x)];
            p = uint8_t(std::clamp(int(p) + int(seed >> 24) % (2 * amp + 1) - amp, 0, 255));
        }
}

QualityRef patternRef(int w, int h, int detail, int every = 1)
{
    QualityRef r;
    r.kind = QualityRef::Kind::Pattern;
    r.width = w;
    r.height = h;
    r.detail = detail;
    r.every = every;
    return r;
}
} // namespace

class TestVideoQuality : public QObject {
    Q_OBJECT
private slots:
    void identicalFrameIsPerfect()
    {
        const auto ref = pattern(1280, 720, 77, 10);
        const ExcludeRect ex = codeStripExclusion();
        QCOMPARE(psnrY(ref.y(), ref.y(), ref.width, ref.height, ref.width, ex), kPsnrCap);
        QCOMPARE(ssimY(ref.y(), ref.y(), ref.width, ref.height, ref.width, ex), 1.0);

        QualityMeter m(patternRef(1280, 720, 10));
        const auto s = m.score(ref);
        QVERIFY(s);
        QCOMPARE(s->code, 77u);
        QCOMPARE(s->psnr, kPsnrCap);
        QCOMPARE(s->ssim, 1.0);
    }

    void downscaleScoresLowerThanFullRes()
    {
        for (int detail : {0, 5}) {
            const auto full = pattern(1280, 720, 1234, detail);
            QualityMeter m(patternRef(1280, 720, detail));
            const auto a = m.score(full);
            const auto half = resized(full, 640, 360);
            const auto b = m.score(*half);
            QVERIFY(a);
            QVERIFY2(b, "code unreadable after a 2x downscale");
            QCOMPARE(b->code, 1234u);
            QCOMPARE(a->psnr, kPsnrCap);
            QCOMPARE(a->ssim, 1.0);
            QVERIFY(b->psnr < 40);
            QVERIFY(b->ssim < 0.99);
            // Full resolution with light coding noise (+-2) still beats it on PSNR.
            auto noisy = full;
            addNoise(noisy, 2);
            const auto c = m.score(noisy);
            QVERIFY(c);
            qInfo("detail %d: 2x down/up psnr %.2f ssim %.4f | full res +-2 noise psnr %.2f ssim %.4f", detail,
                  b->psnr, b->ssim, c->psnr, c->ssim);
            QVERIFY(b->psnr < c->psnr);
        }
    }

    void codeReadableAtTheLowestRung()
    {
        // The ladder's smallest scale is 0.25: 1920x1080 -> 480x270.
        const auto src = pattern(1920, 1080, 0xa5c3'0f17u, 0);
        QualityMeter m(patternRef(1920, 1080, 0));
        const auto s = m.score(*resized(src, 480, 270));
        QVERIFY(s);
        QCOMPARE(s->code, 0xa5c3'0f17u);
        QVERIFY(s->psnr > 20 && s->psnr < kPsnrCap);
    }

    void codeStripIsExcluded()
    {
        const auto ref = pattern(1280, 720, 5, 5);
        VideoFrame junk = ref;
        for (int y = 0; y < TestPatternSource::kStripBottom; ++y)
            for (int x = 0; x < TestPatternSource::kStripRight; ++x) {
                uint8_t& p = junk.y()[size_t(y) * 1280 + size_t(x)];
                p = uint8_t(255 - p);
            }
        const ExcludeRect ex = codeStripExclusion();
        QCOMPARE(psnrY(junk.y(), ref.y(), 1280, 720, 1280, ex), kPsnrCap);
        QCOMPARE(ssimY(junk.y(), ref.y(), 1280, 720, 1280, ex), 1.0);
        // Without the exclusion the same change counts.
        QVERIFY(psnrY(junk.y(), ref.y(), 1280, 720, 1280, ExcludeRect{}) < 30);
        QVERIFY(ssimY(junk.y(), ref.y(), 1280, 720, 1280, ExcludeRect{}) < 0.99);
        // ... and so does damage just outside the excluded corner.
        VideoFrame below = ref;
        std::memset(below.y() + size_t(ex.bottom + 4) * 1280, 0, 1280);
        QVERIFY(psnrY(below.y(), ref.y(), 1280, 720, 1280, ex) < kPsnrCap);
        QVERIFY(ssimY(below.y(), ref.y(), 1280, 720, 1280, ex) < 1.0);
    }

    void freezeCounter()
    {
        FreezeCounter fc;
        int64_t t = 1'000'000;
        const int64_t frame = 33'333;
        // Steady 30 fps with +-10 ms jitter: no freezes.
        for (int i = 0; i < 90; ++i) fc.onFrame(t += frame + (i % 3 - 1) * 10'000);
        auto s = fc.stats(t);
        QCOMPARE(s.freezes, 0u);
        QCOMPARE(s.frozenMs, 0.0);
        QVERIFY(qAbs(s.medianIntervalMs - 33.3) < 1.0);
        // A 300 ms gap, then 30 fps again.
        fc.onFrame(t += 300'000);
        for (int i = 0; i < 30; ++i) fc.onFrame(t += frame);
        s = fc.stats(t);
        QCOMPARE(s.freezes, 1u);
        QCOMPARE(s.frozenMs, 300.0);
        QCOMPARE(s.windowFreezes, 1u);
        // 90 ms (< 3 x 33 ms) is a hiccup, not a freeze.
        fc.onFrame(t += 90'000);
        QCOMPARE(fc.stats(t).freezes, 1u);
        // Nothing for 500 ms: an ongoing freeze shows up at once...
        s = fc.stats(t + 500'000);
        QCOMPARE(s.freezes, 2u);
        QCOMPARE(s.frozenMs, 800.0);
        // ... and leaves the 10 s window later.
        fc.onFrame(t += 500'000);
        for (int i = 0; i < 400; ++i) fc.onFrame(t += frame);
        s = fc.stats(t);
        QCOMPARE(s.freezes, 2u);
        QCOMPARE(s.windowFreezes, 0u);
        QCOMPARE(s.windowFrozenMs, 0.0);
        QVERIFY(s.frozenMsPerMin > 0);

        // A burst of decodes (2 ms apart) doesn't make a 15 ms gap a freeze.
        FreezeCounter burst;
        int64_t u = 1'000'000;
        for (int i = 0; i < 20; ++i) burst.onFrame(u += 2'000);
        burst.onFrame(u += 15'000);
        QCOMPARE(burst.stats(u).freezes, 0u);
        burst.onFrame(u += 60'000);
        QCOMPARE(burst.stats(u).freezes, 1u);
    }

    void meterSamplesAndCountsDrops()
    {
        QualityMeter m(patternRef(1280, 720, 0, /*every=*/2));
        const auto half = resized(pattern(1280, 720, 9, 0), 640, 360);
        // Offered faster than it can score: some are dropped, none block.
        for (int i = 0; i < 40; ++i) m.offer(half, 1'000'000 + i);
        m.drain();
        auto s = m.stats(1'000'100);
        QCOMPARE(s.offered, 20u);
        QVERIFY(s.dropped > 0);
        QCOMPARE(s.total.samples + s.dropped + s.unreadable, s.offered);
        QCOMPARE(s.window.samples, s.total.samples);
        QVERIFY(s.total.psnrAvg > 20 && s.total.psnrAvg < kPsnrCap);
        QVERIFY(s.costAvgMs > 0);
        // Paced: every sample is scored.
        for (int i = 0; i < 6; ++i) {
            m.offer(half, 2'000'000 + i);
            m.drain();
        }
        s = m.stats(2'000'100);
        QCOMPARE(s.offered, 23u);
        // A frame without a code.
        auto blank = std::make_shared<VideoFrame>();
        blank->allocate(1280, 720);
        std::memset(blank->data.data(), 128, blank->data.size());
        m.offer(blank, 3'000'000);
        m.offer(blank, 3'000'001);
        m.drain();
        QCOMPARE(m.stats(3'000'002).unreadable, 1u);
    }

    void clipReference()
    {
        constexpr int w = 1280, h = 720;
        QTemporaryFile file;
        QVERIFY(file.open());
        std::vector<VideoFrame> frames;
        for (uint32_t i = 0; i < 3; ++i) {
            frames.push_back(pattern(w, h, 1000 + i * 37, 20)); // distinct content per frame
            file.write(reinterpret_cast<const char*>(frames.back().data.data()), qint64(frames.back().data.size()));
        }
        file.write("tail", 4); // a partial frame at the end is ignored
        file.flush();
        QString err;
        auto clip = ClipFile::open(file.fileName(), w, h, &err);
        QVERIFY2(clip, qPrintable(err));
        QCOMPARE(clip->frameCount(), 3u);

        QualityRef r;
        r.kind = QualityRef::Kind::Clip;
        r.clipPath = file.fileName();
        r.width = w;
        r.height = h;
        QualityMeter m(r);
        // What the clip source sends for frame 7: clip frame 7 % 3, code 7 on top.
        VideoFrame sent = frames[7 % 3];
        TestPatternSource::stampCode(sent, 7);
        auto s = m.score(sent);
        QVERIFY(s);
        QCOMPARE(s->code, 7u);
        QCOMPARE(s->psnr, kPsnrCap);
        // The wrong clip frame scores badly.
        TestPatternSource::stampCode(sent, 8);
        s = m.score(sent);
        QVERIFY(s && s->psnr < 20);
    }

    void parseRef()
    {
        QString err;
        auto r = parseQualityRef("1920x1080:7", 0, 0, &err);
        QVERIFY(r);
        QCOMPARE(r->width, 1920);
        QCOMPARE(r->detail, 7);
        r = parseQualityRef("clip:/tmp/x.nv12", 1280, 720, &err);
        QVERIFY(r && r->kind == QualityRef::Kind::Clip && r->clipPath == "/tmp/x.nv12" && r->height == 720);
        QVERIFY(!parseQualityRef("640x360", 0, 0, &err)); // too small for the code
        QVERIFY(!parseQualityRef("1920x", 0, 0, &err));
    }
};

QTEST_MAIN(TestVideoQuality)
#include "test_video_quality.moc"
