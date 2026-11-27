#include "video/clip_source.h"

#include "core/clock.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>

namespace p2p::video {

ClipFile::~ClipFile()
{
    if (base_) munmap(const_cast<uint8_t*>(base_), mapped_);
}

std::unique_ptr<ClipFile> ClipFile::open(const QString& path, int width, int height, QString* error)
{
    auto fail = [&](const QString& why) -> std::unique_ptr<ClipFile> {
        if (error) *error = QStringLiteral("clip %1: %2").arg(path, why);
        return nullptr;
    };
    if (width < 2 || height < 2 || (width & 1) || (height & 1)) return fail(QStringLiteral("bad size"));
    const int fd = ::open(path.toLocal8Bit().constData(), O_RDONLY);
    if (fd < 0) return fail(QString::fromLocal8Bit(std::strerror(errno)));
    struct stat sb {};
    if (fstat(fd, &sb) != 0) {
        ::close(fd);
        return fail(QString::fromLocal8Bit(std::strerror(errno)));
    }
    std::unique_ptr<ClipFile> c(new ClipFile);
    c->w_ = width;
    c->h_ = height;
    const size_t size = size_t(sb.st_size);
    c->frames_ = uint32_t(size / c->frameBytes());
    if (c->frames_ == 0) {
        ::close(fd);
        return fail(QStringLiteral("shorter than one %1x%2 NV12 frame").arg(width).arg(height));
    }
    c->mapped_ = size_t(c->frames_) * c->frameBytes();
    void* p = mmap(nullptr, c->mapped_, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) return fail(QString::fromLocal8Bit(std::strerror(errno)));
    c->base_ = static_cast<const uint8_t*>(p);
    return c;
}

namespace {
class ClipSource : public VideoSource {
public:
    explicit ClipSource(ClipConfig cfg) : cfg_(std::move(cfg)) {}
    ~ClipSource() override { stop(); }

    bool start(Callback cb, QString* error) override
    {
        if (running_) return false;
        clip_ = ClipFile::open(cfg_.path, cfg_.width & ~1, cfg_.height & ~1, error);
        if (!clip_) return false;
        if (clip_->width() < TestPatternSource::kStripRight + 8 || clip_->height() < 120) {
            if (error)
                *error = QStringLiteral("clip must be at least %1x120 to carry the frame code")
                             .arg(TestPatternSource::kStripRight + 8);
            return false;
        }
        madvise(const_cast<uint8_t*>(clip_->frame(0)), clip_->frameBytes() * clip_->frameCount(), MADV_SEQUENTIAL);
        running_ = true;
        thread_ = std::thread([this, cb = std::move(cb)] {
            using clock = std::chrono::steady_clock;
            const auto interval = std::chrono::nanoseconds(1'000'000'000LL / std::max(1, cfg_.fps));
            auto next = clock::now();
            uint32_t n = 0;
            while (running_.load(std::memory_order_relaxed)) {
                auto f = std::make_shared<VideoFrame>();
                f->allocate(clip_->width(), clip_->height());
                std::memcpy(f->data.data(), clip_->frame(n), clip_->frameBytes());
                TestPatternSource::stampCode(*f, n);
                f->id = n++;
                f->captureUs = nowUs();
                cb(std::move(f));
                next += interval;
                if (clock::now() > next + interval * 2) next = clock::now(); // fell behind: don't burst
                std::this_thread::sleep_until(next);
            }
        });
        return true;
    }

    void stop() override
    {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

    QString description() const override
    {
        return QStringLiteral("clip %1 %2x%3 @ %4 fps (%5 frames)")
            .arg(cfg_.path)
            .arg(cfg_.width)
            .arg(cfg_.height)
            .arg(cfg_.fps)
            .arg(clip_ ? clip_->frameCount() : 0);
    }
    int fps() const override { return cfg_.fps; }

private:
    ClipConfig cfg_;
    std::unique_ptr<ClipFile> clip_;
    std::atomic<bool> running_{false};
    std::thread thread_;
};
} // namespace

std::unique_ptr<VideoSource> createClipSource(const ClipConfig& cfg)
{
    return std::make_unique<ClipSource>(cfg);
}

} // namespace p2p::video
