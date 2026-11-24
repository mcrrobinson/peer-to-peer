// GPU NV12 downscale on macOS (the VideoToolbox encoder's path for camera /
// decoder / screen frames of another size): MetalNv12Scaler against the
// previous VTPixelTransferSession. Picture quality before and after encoding,
// ringing on an edge, time per frame. Synthetic pictures only.
//
// Pictures are sums of sinusoids, so the ideal downscaled picture is known
// exactly: the passband waves evaluated at each output sample's position in
// the source, the waves above the output's Nyquist gone. That reference
// favours no particular filter (unlike a box-averaged one).
#include "video/cv_image.h"
#include "video/metal_scaler.h"
#include "video/video_decoder.h"
#include "video/video_encoder.h"

#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <QElapsedTimer>
#include <QTest>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using namespace p2p::video;

namespace {

constexpr double kPi = 3.14159265358979323846;

struct Wave {
    double fx, fy, amp, phase; // radians per source sample
};

// A picture: luma and the two chroma components, each a sum of waves.
struct TestPicture {
    std::vector<Wave> y, u, v;
};

double eval(const std::vector<Wave>& ws, double x, double y, double maxF)
{
    double s = 128;
    for (const Wave& w : ws)
        if (std::hypot(w.fx, w.fy) < maxF) s += w.amp * std::sin(w.fx * x + w.fy * y + w.phase);
    return s;
}

uint8_t q(double v) { return uint8_t(std::clamp(std::lround(v), 0L, 255L)); }

CVPixelBufferRef makeBuffer(int w, int h)
{
    CFMutableDictionaryRef attrs =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef none = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, none);
    CVPixelBufferRef pb = nullptr;
    CVPixelBufferCreate(nullptr, size_t(w), size_t(h), kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs, &pb);
    CFRelease(none);
    CFRelease(attrs);
    return pb;
}

// Source picture: luma sample (x, y) at (x, y); chroma sample (i, j) at luma
// position (2i, 2j + 0.5) (MPEG-2 / HEVC default siting).
CVPixelBufferRef render(const TestPicture& p, int w, int h)
{
    CVPixelBufferRef pb = makeBuffer(w, h);
    if (!pb) return nullptr;
    CVPixelBufferLockBaseAddress(pb, 0);
    auto* yp = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
    auto* cp = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 1));
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) yp[size_t(y) * ys + size_t(x)] = q(eval(p.y, x, y, 1e9));
    for (int j = 0; j < h / 2; ++j)
        for (int i = 0; i < w / 2; ++i) {
            cp[size_t(j) * cs + size_t(2 * i)] = q(eval(p.u, 2 * i, 2 * j + 0.5, 1e9));
            cp[size_t(j) * cs + size_t(2 * i + 1)] = q(eval(p.v, 2 * i, 2 * j + 0.5, 1e9));
        }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

struct Quality {
    double luma = 0, chroma = 0;
};

double psnr(double se, double n) { return se > 0 ? 10 * std::log10(255.0 * 255.0 * n / se) : 99; }

// Where an output sample is taken from in the source.
enum class Grid {
    // Centred: output luma (x, y) at ((x + 0.5) * sx - 0.5, ...), chroma at
    // the source's siting relative to the output's luma. The right one.
    Centred,
    // Corner-aligned, each plane on its own: luma (x, y) at (x * sx, y *
    // sy), chroma (i, j) at chroma (i * sx, j * sy). What VTPixelTransfer
    // does (measured: its best fit): the picture moves up-left by (s - 1) / 2
    // source pixels, chroma vertically by s - 1 (misregistered with luma).
    // Measuring VT on its own grid isolates its filter from that shift.
    Corner,
};

// Planes |yp| / |cp| (w x h, scaled from sw x sh) against the ideal on
// |grid|. A border of 4 output samples is left out (edge handling).
Quality measure(const uint8_t* yp, size_t ys, const uint8_t* cp, size_t cs, int w, int h, const TestPicture& p, int sw,
                int sh, Grid grid = Grid::Centred)
{
    const double sx = double(sw) / w, sy = double(sh) / h;
    const double nyq = kPi / std::max(sx, sy);
    const bool c = grid == Grid::Centred;
    double se = 0, n = 0, ce = 0, cn = 0;
    const int b = 4;
    for (int y = b; y < h - b; ++y)
        for (int x = b; x < w - b; ++x) {
            const double px = c ? (x + 0.5) * sx - 0.5 : x * sx, py = c ? (y + 0.5) * sy - 0.5 : y * sy;
            const double d = yp[size_t(y) * ys + size_t(x)] - eval(p.y, px, py, nyq);
            se += d * d;
            ++n;
        }
    for (int j = b / 2; j < h / 2 - b / 2; ++j)
        for (int i = b / 2; i < w / 2 - b / 2; ++i) {
            // Centred: output chroma (i, j) is at output luma (2i, 2j + 0.5).
            const double px = c ? (2 * i + 0.5) * sx - 0.5 : 2 * i * sx;
            const double py = c ? (2 * j + 1) * sy - 0.5 : 2 * j * sy + 0.5;
            const double du = cp[size_t(j) * cs + size_t(2 * i)] - eval(p.u, px, py, nyq / 2);
            const double dv = cp[size_t(j) * cs + size_t(2 * i + 1)] - eval(p.v, px, py, nyq / 2);
            ce += du * du + dv * dv;
            cn += 2;
        }
    return {psnr(se, n), psnr(ce, cn)};
}

Quality measure(CVPixelBufferRef out, const TestPicture& p, int sw, int sh, Grid grid = Grid::Centred)
{
    CVPixelBufferLockBaseAddress(out, kCVPixelBufferLock_ReadOnly);
    const Quality r = measure(static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(out, 0)),
                              CVPixelBufferGetBytesPerRowOfPlane(out, 0),
                              static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(out, 1)),
                              CVPixelBufferGetBytesPerRowOfPlane(out, 1), int(CVPixelBufferGetWidth(out)),
                              int(CVPixelBufferGetHeight(out)), p, sw, sh, grid);
    CVPixelBufferUnlockBaseAddress(out, kCVPixelBufferLock_ReadOnly);
    return r;
}

Quality measure(const VideoFrame& f, const TestPicture& p, int sw, int sh, Grid grid = Grid::Centred)
{
    return measure(f.y(), size_t(f.width), f.uv(), size_t(f.width), f.width, f.height, p, sw, sh, grid);
}

// Smooth: low frequencies only (any decent scaler gets these right; errors
// are geometry: a shifted grid).
TestPicture smoothPicture()
{
    return {{{0.031, 0.0, 50, 0.3}, {0.0, 0.023, 40, 1.1}, {0.02, 0.017, 20, 2.0}},
            {{0.02, 0.0, 30, 0.5}, {0.0, 0.025, 20, 0.2}},
            {{0.0, 0.02, 30, 1.5}, {0.015, 0.01, 20, 0.9}}};
}

// Detail at output scale |s| (source samples per output sample): luma waves
// at 25% and 55% of the output's Nyquist (should survive) and one at 140%
// of it (should be gone, else it aliases); chroma at 25-40%. |t| moves the
// waves (frame index in a moving sequence).
TestPicture detailPicture(double s, double t = 0)
{
    const double ny = kPi / s;
    auto a = [&](double k) { return std::min(k * ny, 0.9 * kPi); };
    return {{{a(0.25), 0, 30, 0.1 + 0.3 * t},
             {0, a(0.25), 25, 0.7 - 0.2 * t},
             {a(0.55) * 0.8, a(0.55) * 0.6, 25, 1.3 + 0.25 * t},
             {a(1.4), 0, 20, 0.4 + 0.35 * t}},
            {{a(0.25) / 2, 0, 25, 0.2 + 0.1 * t}, {0, a(0.4) / 2, 20, 1.0}},
            {{0, a(0.25) / 2, 25, 0.6}, {a(0.4) / 2, 0, 20, 1.7 - 0.1 * t}}};
}

bool openEncoder(VideoEncoder& enc, int w, int h, int kbps)
{
    VideoEncoder::Config c;
    c.width = w;
    c.height = h;
    c.fps = 30;
    c.bitrateKbps = kbps;
    QString why;
    return enc.init(c, &why) && enc.name() == QLatin1String("hevc_videotoolbox_native");
}

std::shared_ptr<VideoFrame> gpuFrame(CVPixelBufferRef pb)
{
    auto g = std::make_shared<VideoFrame>();
    g->width = int(CVPixelBufferGetWidth(pb));
    g->height = int(CVPixelBufferGetHeight(pb));
    g->gpu = wrapCvPixelBuffer(pb);
    return g;
}

// The previous path: VTPixelTransferSession, kVTScalingMode_Normal.
struct VtScaler {
    VTPixelTransferSessionRef s = nullptr;
    VtScaler()
    {
        VTPixelTransferSessionCreate(nullptr, &s);
        VTSessionSetProperty(s, kVTPixelTransferPropertyKey_ScalingMode, kVTScalingMode_Normal);
    }
    ~VtScaler()
    {
        VTPixelTransferSessionInvalidate(s);
        CFRelease(s);
    }
    bool scale(CVPixelBufferRef src, CVPixelBufferRef dst) { return VTPixelTransferSessionTransferImage(s, src, dst) == noErr; }
};

const int kLadder[][2] = {{1440, 810}, {960, 540}, {720, 404}, {480, 270}}; // rate_ladder.cpp's scales of 1080p

} // namespace

class TestGpuScaler : public QObject {
    Q_OBJECT
private slots:
    // Ladder scales from 1080p, before encoding. VT is measured on the
    // centred grid (what the receiver should see) and on its own corner
    // grid (its filter alone).
    void quality_data()
    {
        QTest::addColumn<int>("w");
        QTest::addColumn<int>("h");
        QTest::addColumn<bool>("detail");
        for (auto [w, h] : kLadder)
            for (bool d : {false, true})
                QTest::newRow(qPrintable(QStringLiteral("%1x%2 %3").arg(w).arg(h).arg(d ? "detail" : "smooth")))
                    << w << h << d;
    }
    void quality()
    {
        QFETCH(int, w);
        QFETCH(int, h);
        QFETCH(bool, detail);
        const int sw = 1920, sh = 1080;
        const TestPicture p = detail ? detailPicture(double(sw) / w) : smoothPicture();
        CVPixelBufferRef src = render(p, sw, sh);
        CVPixelBufferRef a = makeBuffer(w, h), b = makeBuffer(w, h);
        QVERIFY(src && a && b);
        VtScaler vt;
        MetalNv12Scaler metal;
        QVERIFY(vt.scale(src, a));
        QVERIFY(metal.scale(src, b));
        const Quality vtQ = measure(a, p, sw, sh), vtOwn = measure(a, p, sw, sh, Grid::Corner);
        const Quality mQ = measure(b, p, sw, sh);
        qInfo("%dx%d %s, PSNR vs ideal (luma / chroma): VT %.2f / %.2f dB (on its own grid %.2f / %.2f), Metal %.2f / "
              "%.2f dB: %+.2f / %+.2f",
              w, h, detail ? "detail" : "smooth", vtQ.luma, vtQ.chroma, vtOwn.luma, vtOwn.chroma, mQ.luma, mQ.chroma,
              mQ.luma - vtQ.luma, mQ.chroma - vtQ.chroma);
        CVPixelBufferRelease(src);
        CVPixelBufferRelease(a);
        CVPixelBufferRelease(b);
        // Right geometry: smooth pictures within quantisation of the ideal
        // (VT: 41.8-56 dB luma, all of it its shifted grid).
        QVERIFY2(mQ.luma > 55 && mQ.chroma > 55 || detail, "misaligned grid");
        if (!detail) return;
        QVERIFY2(mQ.luma > vtQ.luma + 1.5, "no better than VT");
        QVERIFY2(mQ.chroma > 50, "chroma off");
        // From 1/2 down, at least as good as VT's filter even forgiving its
        // shift (it blurs and aliases below 1/2). At 3/4 VT's filter alone is
        // sharper (39.2 vs 36.0 dB; Lanczos-3 would be 39.8 but rings more).
        if (w <= 960) QVERIFY2(mQ.luma > vtOwn.luma - 0.5, "softer or more aliased than VT's filter");
    }

    // Hard edges (worst case for a sharp filter: text, UI): Lanczos rings.
    // 48/208 bars (1-D edges) and a checkerboard (corners, where the two
    // passes' overshoots multiply), at 1/2 and 1/4. Overshoot as a share of
    // the step, for both lobe counts; bounded for the default.
    void edgeRinging_data()
    {
        QTest::addColumn<bool>("checker");
        QTest::addColumn<int>("w");
        QTest::addColumn<int>("h");
        for (bool c : {false, true})
            for (auto [w, h] : {std::pair(960, 540), std::pair(480, 270)})
                QTest::newRow(qPrintable(QStringLiteral("%1 %2x%3").arg(c ? "checker" : "bars").arg(w).arg(h)))
                    << c << w << h;
    }
    void edgeRinging()
    {
        QFETCH(bool, checker);
        QFETCH(int, w);
        QFETCH(int, h);
        const int sw = 1920, sh = 1080, lo = 48, hi = 208;
        CVPixelBufferRef src = makeBuffer(sw, sh);
        QVERIFY(src);
        CVPixelBufferLockBaseAddress(src, 0);
        auto* yp = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(src, 0));
        const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
        for (int y = 0; y < sh; ++y)
            for (int x = 0; x < sw; ++x)
                yp[size_t(y) * ys + size_t(x)] = uint8_t((x / 97 + (checker ? y / 61 : 0)) % 2 ? hi : lo);
        auto* cp = static_cast<uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(src, 1));
        for (int j = 0; j < sh / 2; ++j) std::memset(cp + size_t(j) * CVPixelBufferGetBytesPerRowOfPlane(src, 1), 128, sw);
        CVPixelBufferUnlockBaseAddress(src, 0);
        // Largest excursion beyond [lo, hi], in % of the step.
        auto overshoot = [&](CVPixelBufferRef pb) {
            CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            const auto* p = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddressOfPlane(pb, 0));
            const size_t s = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            int worst = 0;
            for (int y = 4; y < h - 4; ++y)
                for (int x = 4; x < w - 4; ++x) {
                    const int v = p[size_t(y) * s + size_t(x)];
                    worst = std::max({worst, lo - v, v - hi});
                }
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            return 100.0 * worst / (hi - lo);
        };
        CVPixelBufferRef out = makeBuffer(w, h);
        VtScaler vt;
        QVERIFY(vt.scale(src, out));
        const double vtPct = overshoot(out);
        MetalNv12Scaler l2(MetalNv12Scaler::Filter::Lanczos2), l3(MetalNv12Scaler::Filter::Lanczos3), def;
        QVERIFY(l2.scale(src, out));
        const double l2Pct = overshoot(out);
        QVERIFY(l3.scale(src, out));
        const double l3Pct = overshoot(out);
        QVERIFY(def.scale(src, out));
        const double defPct = overshoot(out);
        qInfo("%s to %dx%d: overshoot VT %.1f%%, Lanczos-2 %.1f%%, Lanczos-3 %.1f%% of the step",
              checker ? "checker" : "bars", w, h, vtPct, l2Pct, l3Pct);
        CVPixelBufferRelease(src);
        CVPixelBufferRelease(out);
        QVERIFY(defPct <= (checker ? 12 : 6));
    }

    // What the receiver sees: a moving detailed 1080p picture scaled to a
    // ladder rung and encoded at that rung's rate (hardware HEVC, same
    // target both ways), decoded, against the ideal. Old: VT scaled, then
    // encoded at the same size; new: the encoder scales the 1080p GPU frame
    // itself (MetalNv12Scaler inside HevcVtEncoder).
    void encoded_data()
    {
        QTest::addColumn<int>("w");
        QTest::addColumn<int>("h");
        QTest::addColumn<int>("kbps");
        QTest::newRow("1440x810 @2500") << 1440 << 810 << 2500;
        QTest::newRow("960x540 @1500") << 960 << 540 << 1500;
        QTest::newRow("720x404 @800") << 720 << 404 << 800;
        QTest::newRow("480x270 @400") << 480 << 270 << 400;
    }
    void encoded()
    {
        QFETCH(int, w);
        QFETCH(int, h);
        QFETCH(int, kbps);
        const int sw = 1920, sh = 1080;
        VideoEncoder oldEnc, newEnc;
        if (!openEncoder(oldEnc, w, h, kbps) || !openEncoder(newEnc, w, h, kbps))
            QSKIP("no native VideoToolbox HEVC encoder");
        VideoDecoder oldDec, newDec;
        QString why;
        QVERIFY(oldDec.init(p2p::media::Codec::HEVC, false, &why));
        QVERIFY(newDec.init(p2p::media::Codec::HEVC, false, &why));
        VtScaler vt;
        double oldSum = 0, oldOwnSum = 0, newSum = 0, oldBytes = 0, newBytes = 0;
        int n = 0;
        for (int i = 0; i < 20; ++i) {
            const TestPicture p = detailPicture(double(sw) / w, i);
            CVPixelBufferRef src = render(p, sw, sh), small = makeBuffer(w, h);
            QVERIFY(src && small);
            QVERIFY(vt.scale(src, small));
            auto run = [&](VideoEncoder& enc, VideoDecoder& dec, const VideoFrame& f, double& sum, double* ownSum,
                           double& bytes) {
                std::vector<uint8_t> bits;
                QVERIFY(enc.encode(f, i == 0, [&](const uint8_t* d, size_t k, bool) { bits.insert(bits.end(), d, d + k); }));
                QVERIFY2(!bits.empty(), "frame dropped by the rate control");
                bool err = false;
                auto out = dec.decode(bits.data(), bits.size(), &err);
                QVERIFY(out && !err && out->ensureCpu());
                QCOMPARE(out->width, w);
                QCOMPARE(out->height, h);
                if (i >= 5) {
                    sum += measure(*out, p, sw, sh).luma;
                    if (ownSum) *ownSum += measure(*out, p, sw, sh, Grid::Corner).luma;
                    bytes += double(bits.size());
                }
            };
            run(oldEnc, oldDec, *gpuFrame(small), oldSum, &oldOwnSum, oldBytes);
            run(newEnc, newDec, *gpuFrame(src), newSum, nullptr, newBytes);
            n += i >= 5;
            CVPixelBufferRelease(src);
            CVPixelBufferRelease(small);
        }
        const double oldDb = oldSum / n, newDb = newSum / n;
        qInfo("%dx%d @%d kbps, frames 5-19, luma PSNR vs ideal: VT-scaled %.2f dB (own grid %.2f) at %.0f kbps, "
              "Metal-scaled %.2f dB at %.0f kbps: %+.2f dB",
              w, h, kbps, oldDb, oldOwnSum / n, oldBytes * 8 * 30 / 1000 / n, newDb, newBytes * 8 * 30 / 1000 / n,
              newDb - oldDb);
        QVERIFY(newBytes < oldBytes * 1.2); // not bought with bits
        QVERIFY2(newDb > oldDb + 1.5, "no better than VT after encoding");
    }

    // GPU time per frame, 1080p to the ladder's sizes (submit + wait, as the
    // encoder does it). Median of 100.
    void time_data()
    {
        QTest::addColumn<int>("w");
        QTest::addColumn<int>("h");
        for (auto [w, h] : kLadder) QTest::newRow(qPrintable(QStringLiteral("%1x%2").arg(w).arg(h))) << w << h;
    }
    void time()
    {
        QFETCH(int, w);
        QFETCH(int, h);
        CVPixelBufferRef src = render(smoothPicture(), 1920, 1080), dst = makeBuffer(w, h);
        QVERIFY(src && dst);
        VtScaler vt;
        MetalNv12Scaler metal;
        auto median = [&](auto&& f) {
            std::vector<double> t;
            for (int i = 0; i < 100; ++i) {
                QElapsedTimer e;
                e.start();
                if (!f()) return -1.0;
                t.push_back(double(e.nsecsElapsed()) / 1e6);
            }
            std::sort(t.begin(), t.end());
            return t[t.size() / 2];
        };
        const double vtMs = median([&] { return vt.scale(src, dst); });
        const double mMs = median([&] { return metal.scale(src, dst); });
        qInfo("1920x1080 -> %dx%d: median VT %.3f ms, Metal %.3f ms", w, h, vtMs, mMs);
        CVPixelBufferRelease(src);
        CVPixelBufferRelease(dst);
        QVERIFY(mMs >= 0 && vtMs >= 0);
        // Measured (M3, Debug): 1.2-2.1 ms on a lightly loaded machine (GPU
        // time 0.7-1.3 ms, ~0.3 ms commit to start, ~0.15 ms wake-up),
        // 2.8-5.3 ms with load average ~15-20 (other builds and tests); VT
        // 0.9-1.1 ms either way (not the GPU's queue, apparently). So report
        // only; the bound catches a broken wait, not a slow GPU.
        QVERIFY2(mMs < 20, "GPU scale far too slow");
    }
};

QTEST_GUILESS_MAIN(TestGpuScaler)
#include "test_gpu_scaler.moc"
