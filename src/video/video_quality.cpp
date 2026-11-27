#include "video/video_quality.h"

#include "core/clock.h"
#include "video/clip_source.h"
#include "video/video_source.h"

#include <QStringList>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace p2p::video {

std::optional<QualityRef> parseQualityRef(const QString& spec, int clipW, int clipH, QString* error)
{
    QualityRef r;
    if (spec.startsWith(QLatin1String("clip:"))) {
        r.kind = QualityRef::Kind::Clip;
        r.clipPath = spec.mid(5);
        r.width = clipW & ~1;
        r.height = clipH & ~1;
        if (r.clipPath.isEmpty()) {
            if (error) *error = QStringLiteral("--quality-ref clip:<path> needs a path");
            return std::nullopt;
        }
    } else {
        const QStringList parts = spec.split(':');
        const QStringList wh = parts[0].split('x');
        bool okW = false, okH = false, okD = true;
        if (wh.size() == 2) {
            r.width = wh[0].toInt(&okW) & ~1;
            r.height = wh[1].toInt(&okH) & ~1;
        }
        if (parts.size() == 2) r.detail = parts[1].toInt(&okD);
        if (!okW || !okH || !okD || parts.size() > 2 || r.detail < 0 || r.detail > 100) {
            if (error) *error = QStringLiteral("--quality-ref must look like 1920x1080, 1920x1080:10 or clip:<path>");
            return std::nullopt;
        }
        r.kind = QualityRef::Kind::Pattern;
    }
    if (r.width < TestPatternSource::kStripRight + 8 || r.height < 120) {
        if (error)
            *error = QStringLiteral("--quality-ref: the source must be at least %1x120 to carry the frame code")
                         .arg(TestPatternSource::kStripRight + 8);
        return std::nullopt;
    }
    return r;
}

ExcludeRect codeStripExclusion()
{
    // The strip plus 8 px for the bleed of scaling it down and back up
    // (the reference has no strip in clip mode); kept on the 4 px SSIM grid.
    return {TestPatternSource::kStripRight + 16, TestPatternSource::kStripBottom + 8};
}

// ------------------------------------------------------------------ metrics

void scalePlaneBilinear(const uint8_t* src, int sw, int sh, int sstride, uint8_t* dst, int dw, int dh, int dstride)
{
    // Source coordinate of each destination pixel centre, 8.8 fixed point.
    auto axis = [](int s, int d, std::vector<int>& i0, std::vector<int>& i1, std::vector<int>& wt) {
        i0.resize(size_t(d));
        i1.resize(size_t(d));
        wt.resize(size_t(d));
        const double ratio = double(s) / double(d);
        for (int x = 0; x < d; ++x) {
            const double fx = std::clamp((x + 0.5) * ratio - 0.5, 0.0, double(s - 1));
            const int a = int(fx);
            i0[size_t(x)] = a;
            i1[size_t(x)] = std::min(a + 1, s - 1);
            wt[size_t(x)] = int((fx - a) * 256.0 + 0.5);
        }
    };
    std::vector<int> x0, x1, wx, y0, y1, wy;
    axis(sw, dw, x0, x1, wx);
    axis(sh, dh, y0, y1, wy);
    std::vector<uint16_t> r0(static_cast<size_t>(dw)), r1(static_cast<size_t>(dw)); // horizontally scaled rows, x256
    int have0 = -1, have1 = -1;
    auto hscale = [&](int sy, std::vector<uint16_t>& out) {
        const uint8_t* s = src + size_t(sy) * size_t(sstride);
        for (int x = 0; x < dw; ++x) {
            const int w = wx[size_t(x)];
            out[size_t(x)] = uint16_t(s[x0[size_t(x)]] * (256 - w) + s[x1[size_t(x)]] * w);
        }
    };
    for (int y = 0; y < dh; ++y) {
        const int a = y0[size_t(y)], b = y1[size_t(y)];
        if (have0 != a) {
            if (have1 == a) {
                std::swap(r0, r1);
                std::swap(have0, have1);
            } else {
                hscale(a, r0);
                have0 = a;
            }
        }
        if (have1 != b) {
            hscale(b, r1);
            have1 = b;
        }
        const uint32_t w = uint32_t(wy[size_t(y)]);
        uint8_t* d = dst + size_t(y) * size_t(dstride);
        for (int x = 0; x < dw; ++x)
            d[x] = uint8_t((uint32_t(r0[size_t(x)]) * (256 - w) + uint32_t(r1[size_t(x)]) * w + 32768) >> 16);
    }
}

double psnrY(const uint8_t* a, const uint8_t* b, int w, int h, int stride, ExcludeRect ex)
{
    uint64_t sse = 0, n = 0;
    for (int y = 0; y < h; ++y) {
        const int x0 = y < ex.bottom ? std::min(ex.right, w) : 0;
        const uint8_t* pa = a + size_t(y) * size_t(stride);
        const uint8_t* pb = b + size_t(y) * size_t(stride);
        uint32_t row = 0; // 255^2 per pixel: fits rows up to 66k pixels
        for (int x = x0; x < w; ++x) {
            const int d = int(pa[x]) - int(pb[x]);
            row += uint32_t(d * d);
        }
        sse += row;
        n += uint64_t(w - x0);
    }
    if (n == 0) return kPsnrCap;
    if (sse == 0) return kPsnrCap;
    const double mse = double(sse) / double(n);
    return std::min(kPsnrCap, 10.0 * std::log10(255.0 * 255.0 / mse));
}

namespace {
struct Sums {
    int s1, s2, ss, s12;
};

// 4x4 block sums of one row of blocks.
void blockRow(const uint8_t* a, const uint8_t* b, int stride, int blocks, Sums* out)
{
    for (int bx = 0; bx < blocks; ++bx) {
        int s1 = 0, s2 = 0, ss = 0, s12 = 0;
        for (int y = 0; y < 4; ++y) {
            const uint8_t* pa = a + size_t(y) * size_t(stride) + bx * 4;
            const uint8_t* pb = b + size_t(y) * size_t(stride) + bx * 4;
            for (int x = 0; x < 4; ++x) {
                const int va = pa[x], vb = pb[x];
                s1 += va;
                s2 += vb;
                ss += va * va + vb * vb;
                s12 += va * vb;
            }
        }
        out[bx] = {s1, s2, ss, s12};
    }
}

double ssimWindow(int s1, int s2, int ss, int s12) // sums over 64 pixels
{
    constexpr double c1 = .01 * .01 * 255 * 255 * 64;
    constexpr double c2 = .03 * .03 * 255 * 255 * 64 * 63;
    const double fs1 = s1, fs2 = s2;
    const double vars = double(ss) * 64 - fs1 * fs1 - fs2 * fs2;
    const double covar = double(s12) * 64 - fs1 * fs2;
    return (2 * fs1 * fs2 + c1) * (2 * covar + c2) / ((fs1 * fs1 + fs2 * fs2 + c1) * (vars + c2));
}
} // namespace

double ssimY(const uint8_t* a, const uint8_t* b, int w, int h, int stride, ExcludeRect ex)
{
    const int bw = w / 4, bh = h / 4;
    if (bw < 2 || bh < 2) return 1.0;
    std::vector<Sums> top(static_cast<size_t>(bw)), bottom(static_cast<size_t>(bw));
    blockRow(a, b, stride, bw, top.data());
    double sum = 0;
    uint64_t n = 0;
    for (int by = 0; by + 1 < bh; ++by) {
        blockRow(a + size_t(by + 1) * 4 * size_t(stride), b + size_t(by + 1) * 4 * size_t(stride), stride, bw,
                 bottom.data());
        for (int bx = 0; bx + 1 < bw; ++bx) {
            if (bx * 4 < ex.right && by * 4 < ex.bottom) continue; // window touches the excluded corner
            const Sums& p = top[size_t(bx)];
            const Sums& q = top[size_t(bx + 1)];
            const Sums& r = bottom[size_t(bx)];
            const Sums& t = bottom[size_t(bx + 1)];
            sum += ssimWindow(p.s1 + q.s1 + r.s1 + t.s1, p.s2 + q.s2 + r.s2 + t.s2, p.ss + q.ss + r.ss + t.ss,
                              p.s12 + q.s12 + r.s12 + t.s12);
            ++n;
        }
        std::swap(top, bottom);
    }
    return n ? sum / double(n) : 1.0;
}

// ------------------------------------------------------------------ freezes

int64_t FreezeCounter::thresholdUs() const
{
    if (intervals_.size() < 10) return 0;
    std::vector<int64_t> v(intervals_.begin(), intervals_.end());
    std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
    return std::max(kMinFreezeUs, int64_t(double(v[v.size() / 2]) * kFactor));
}

void FreezeCounter::onFrame(int64_t us)
{
    if (firstUs_ == 0) {
        firstUs_ = lastUs_ = us;
        return;
    }
    const int64_t gap = us - lastUs_;
    if (gap < 0) return;
    const int64_t th = thresholdUs();
    if (th > 0 && gap > th) {
        ++freezes_;
        frozenUs_ += gap;
        recent_.push_back({us, gap});
    }
    intervals_.push_back(gap);
    while (intervals_.size() > 31) intervals_.pop_front();
    while (!recent_.empty() && recent_.front().endUs < us - kWindowUs) recent_.pop_front();
    lastUs_ = us;
}

FreezeCounter::Stats FreezeCounter::stats(int64_t now) const
{
    Stats s;
    if (firstUs_ == 0) return s;
    s.freezes = freezes_;
    int64_t frozen = frozenUs_, winFrozen = 0;
    for (const auto& f : recent_)
        if (f.endUs >= now - kWindowUs) {
            ++s.windowFreezes;
            winFrozen += f.durUs;
        }
    const int64_t th = thresholdUs();
    if (th > 0 && now - lastUs_ > th) { // frozen right now
        ++s.freezes;
        ++s.windowFreezes;
        frozen += now - lastUs_;
        winFrozen += now - lastUs_;
    }
    s.frozenMs = double(frozen) / 1000.0;
    s.windowFrozenMs = double(winFrozen) / 1000.0;
    const double minutes = double(now - firstUs_) / 60e6;
    s.frozenMsPerMin = minutes > 0 ? s.frozenMs / minutes : 0;
    if (intervals_.size() >= 10) {
        std::vector<int64_t> v(intervals_.begin(), intervals_.end());
        std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
        s.medianIntervalMs = double(v[v.size() / 2]) / 1000.0;
    }
    return s;
}

// ------------------------------------------------------------------ meter

QualityMeter::QualityMeter(QualityRef ref) : ref_(std::move(ref))
{
    st_.enabled = ref_.enabled();
    if (!ref_.enabled()) return;
    if (ref_.kind == QualityRef::Kind::Clip) {
        clip_ = ClipFile::open(ref_.clipPath, ref_.width, ref_.height, &st_.error);
        if (!clip_) return;
    } else {
        refFrame_.allocate(ref_.width, ref_.height);
    }
    up_.allocate(ref_.width, ref_.height);
    ref_.every = std::max(1, ref_.every);
    thread_ = std::thread([this] { loop(); });
}

QualityMeter::~QualityMeter()
{
    {
        std::lock_guard l(m_);
        quit_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void QualityMeter::offer(std::shared_ptr<const VideoFrame> f, int64_t decodedUs)
{
    if (!thread_.joinable()) return;
    if (++counter_ % uint64_t(ref_.every) != 0) return;
    {
        std::lock_guard l(m_);
        ++st_.offered;
        if (busy_ || pending_) {
            ++st_.dropped;
            return;
        }
        pending_ = std::move(f);
        pendingUs_ = decodedUs;
    }
    cv_.notify_one();
}

void QualityMeter::drain()
{
    std::unique_lock l(m_);
    idle_.wait(l, [&] { return (!pending_ && !busy_) || quit_; });
}

const uint8_t* QualityMeter::referenceY(uint32_t code)
{
    if (clip_) return clip_->frame(code);
    TestPatternSource::render(refFrame_, code, ref_.detail);
    return refFrame_.y();
}

std::optional<QualityMeter::Score> QualityMeter::score(const VideoFrame& decoded)
{
    if (!decoded.ensureCpu()) return std::nullopt;
    const int w = ref_.width, h = ref_.height;
    if (up_.width != w || up_.height != h) up_.allocate(w, h);
    if (clip_ == nullptr && (refFrame_.width != w || refFrame_.height != h)) refFrame_.allocate(w, h);
    const VideoFrame* pic = &decoded;
    if (decoded.width != w || decoded.height != h) {
        scalePlaneBilinear(decoded.y(), decoded.width, decoded.height, decoded.width, up_.y(), w, h, w);
        pic = &up_;
    }
    const auto code = TestPatternSource::readCode(*pic);
    if (!code) return std::nullopt;
    const uint8_t* ref = referenceY(*code);
    const ExcludeRect ex = codeStripExclusion();
    Score s;
    s.code = *code;
    s.psnr = psnrY(pic->y(), ref, w, h, w, ex);
    s.ssim = ssimY(pic->y(), ref, w, h, w, ex);
    return s;
}

void QualityMeter::loop()
{
    std::unique_lock l(m_);
    for (;;) {
        cv_.wait(l, [&] { return pending_ || quit_; });
        if (quit_) break;
        auto f = std::move(pending_);
        pending_.reset();
        const int64_t at = pendingUs_;
        busy_ = true;
        l.unlock();
        const int64_t t0 = nowUs();
        const auto s = score(*f);
        f.reset(); // let the decoder have its buffer back
        const double ms = double(nowUs() - t0) / 1000.0;
        l.lock();
        busy_ = false;
        costSumMs_ += ms;
        st_.costMaxMs = std::max(st_.costMaxMs, ms);
        if (!s) {
            ++st_.unreadable;
        } else {
            allPsnr_.push_back(float(s->psnr));
            sumPsnr_ += s->psnr;
            sumSsim_ += s->ssim;
            recent_.push_back({at, s->psnr, s->ssim});
            while (!recent_.empty() && recent_.front().us < at - FreezeCounter::kWindowUs) recent_.pop_front();
        }
        const uint64_t done = st_.offered - st_.dropped;
        st_.costAvgMs = done ? costSumMs_ / double(done) : 0;
        idle_.notify_all();
    }
    idle_.notify_all();
}

namespace {
double p5(std::vector<float> v)
{
    if (v.empty()) return 0;
    const size_t k = v.size() * 5 / 100;
    std::nth_element(v.begin(), v.begin() + long(k), v.end());
    return v[k];
}
} // namespace

QualityStats QualityMeter::stats(int64_t now) const
{
    std::lock_guard l(m_);
    QualityStats s = st_;
    s.total.samples = allPsnr_.size();
    if (s.total.samples) {
        s.total.psnrAvg = sumPsnr_ / double(s.total.samples);
        s.total.ssimAvg = sumSsim_ / double(s.total.samples);
        s.total.psnrP5 = p5(allPsnr_);
    }
    std::vector<float> win;
    double ws = 0, wss = 0;
    for (const auto& x : recent_)
        if (x.us >= now - FreezeCounter::kWindowUs) {
            win.push_back(float(x.psnr));
            ws += x.psnr;
            wss += x.ssim;
        }
    s.window.samples = win.size();
    if (!win.empty()) {
        s.window.psnrAvg = ws / double(win.size());
        s.window.ssimAvg = wss / double(win.size());
        s.window.psnrP5 = p5(std::move(win));
    }
    return s;
}

} // namespace p2p::video
