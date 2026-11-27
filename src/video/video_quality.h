#pragma once

// Received-picture quality, for test tooling: full-reference luma PSNR /
// SSIM of decoded test-pattern (or clip) frames against the sender's
// picture, measured at the SOURCE resolution so a downscale is penalised,
// plus freeze accounting (time with no new decoded frame).

#include "video/video_frame.h"

#include <QString>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace p2p::video {

class ClipFile;

// What the sender sends, so the receiver can re-create each frame.
struct QualityRef {
    enum class Kind { None, Pattern, Clip };
    Kind kind = Kind::None;
    int width = 0, height = 0; // the source size (pattern: --video-size; clip: --clip-size)
    int detail = 0;            // pattern: CaptureConfig::patternDetail
    QString clipPath;          // clip: raw NV12, width x height per frame
    int every = 3;             // measure every Nth decoded frame
    bool enabled() const { return kind != Kind::None; }
};

// Parses "WxH[:detail]" or "clip:<path>" (clip size from |clipW| x |clipH|).
std::optional<QualityRef> parseQualityRef(const QString& spec, int clipW, int clipH, QString* error);

// ------------------------------------------------------------------ metrics

// Luma pixels excluded from the metric: a rectangle at the top-left corner
// (the frame-number code strip, which the receiver read to pick the
// reference, plus a margin for scaling bleed).
struct ExcludeRect {
    int right = 0, bottom = 0;
};
ExcludeRect codeStripExclusion();

constexpr double kPsnrCap = 100.0; // identical pictures

// Bilinear resize of one 8-bit plane (pixel centres aligned, like swscale).
void scalePlaneBilinear(const uint8_t* src, int sw, int sh, int sstride, uint8_t* dst, int dw, int dh, int dstride);

// Luma PSNR (dB, capped at kPsnrCap) and SSIM (8x8 windows on a 4-pixel
// grid, the x264 / libvpx "fast SSIM") of |a| against reference |b|, both
// w x h with |stride|; pixels in |ex| don't count (SSIM: windows touching it).
double psnrY(const uint8_t* a, const uint8_t* b, int w, int h, int stride, ExcludeRect ex);
double ssimY(const uint8_t* a, const uint8_t* b, int w, int h, int stride, ExcludeRect ex);

// ------------------------------------------------------------------ freezes

// Gaps between decoded frames. A gap longer than 3x the median of the
// recent intervals (at 30 fps: 100 ms, three frame times), and at least
// kMinFreezeUs, is a freeze, and all of it counts as frozen time. (The
// floor keeps decode bursts, e.g. at the start, from making a 10 ms gap
// look like one.)
class FreezeCounter {
public:
    struct Stats {
        uint64_t freezes = 0;
        double frozenMs = 0;     // includes a freeze still in progress
        double frozenMsPerMin = 0;
        uint64_t windowFreezes = 0; // ended (or ongoing) within the last kWindowUs
        double windowFrozenMs = 0;
        double medianIntervalMs = 0;
    };
    static constexpr int64_t kWindowUs = 10'000'000;
    static constexpr double kFactor = 3.0;
    static constexpr int64_t kMinFreezeUs = 40'000;

    void onFrame(int64_t us);
    Stats stats(int64_t nowUs) const;

private:
    int64_t thresholdUs() const; // 0 = not enough history yet
    int64_t firstUs_ = 0, lastUs_ = 0;
    std::deque<int64_t> intervals_;              // recent, for the median
    struct Freeze { int64_t endUs, durUs; };
    std::deque<Freeze> recent_;                  // within the window
    uint64_t freezes_ = 0;
    int64_t frozenUs_ = 0;
};

// ------------------------------------------------------------------ meter

struct QualityStats {
    struct Agg {
        uint64_t samples = 0;
        double psnrAvg = 0, psnrP5 = 0, ssimAvg = 0;
    };
    bool enabled = false;
    Agg total, window;                // cumulative; last FreezeCounter::kWindowUs
    uint64_t offered = 0;             // sample slots (every Nth frame)
    uint64_t dropped = 0;             // the worker was still busy
    uint64_t unreadable = 0;          // no frame code in the (upscaled) picture
    double costAvgMs = 0, costMaxMs = 0; // worker time per sample
    QString error;                    // reference unusable (e.g. clip missing)
};

// Scores sampled decoded frames on its own thread. offer() never blocks:
// a sample that finds the worker busy is dropped (and counted).
class QualityMeter {
public:
    explicit QualityMeter(QualityRef ref);
    ~QualityMeter();
    QualityMeter(const QualityMeter&) = delete;
    QualityMeter& operator=(const QualityMeter&) = delete;

    // Decode thread: a decoded frame that carries the frame code.
    void offer(std::shared_ptr<const VideoFrame> f, int64_t decodedUs);
    QualityStats stats(int64_t nowUs) const;
    // Blocks until the worker has nothing queued (tests).
    void drain();

    // One frame, synchronously: upscales |decoded| to the reference size,
    // reads its code and scores it. nullopt if the code is unreadable.
    struct Score {
        uint32_t code = 0;
        double psnr = 0, ssim = 0;
    };
    std::optional<Score> score(const VideoFrame& decoded);

private:
    void loop();
    const uint8_t* referenceY(uint32_t code); // w x h, stride w

    QualityRef ref_;
    std::unique_ptr<ClipFile> clip_;
    VideoFrame up_, refFrame_; // scratch (worker)
    uint64_t counter_ = 0;     // decode thread

    mutable std::mutex m_;
    std::condition_variable cv_, idle_;
    std::shared_ptr<const VideoFrame> pending_;
    int64_t pendingUs_ = 0;
    bool busy_ = false, quit_ = false;
    struct Sample {
        int64_t us;
        double psnr, ssim;
    };
    std::vector<float> allPsnr_; // for the cumulative p5
    double sumPsnr_ = 0, sumSsim_ = 0;
    std::deque<Sample> recent_;
    QualityStats st_;
    double costSumMs_ = 0;
    std::thread thread_;
};

} // namespace p2p::video
