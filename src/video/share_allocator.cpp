#include "video/share_allocator.h"

namespace p2p::video {

void ShareAllocator::setSending(bool camera, bool screen, int64_t nowUs)
{
    std::lock_guard l(m_);
    if (screen && !screen_) {
        busyUntilUs_ = nowUs + cfg_.quietUs; // its first frame is a keyframe anyway
        screenSent_.clear();
        windowBytes_ = 0;
    }
    camera_ = camera;
    screen_ = screen;
}

void ShareAllocator::onSent(Stream s, size_t bytes, double videoBps, int64_t nowUs)
{
    if (s != Stream::Screen) return;
    std::lock_guard l(m_);
    screenSent_.push_back({nowUs, bytes});
    windowBytes_ += bytes;
    while (!screenSent_.empty() && nowUs - screenSent_.front().at >= cfg_.rateWindowUs) {
        windowBytes_ -= screenSent_.front().bytes;
        screenSent_.pop_front();
    }
    const double reserveBps = cfg_.reserve * videoBps;
    const double frameBits = double(bytes) * 8.0;
    const double windowBps = double(windowBytes_) * 8e6 / double(cfg_.rateWindowUs);
    if (frameBits > reserveBps * double(cfg_.burstUs) / 1e6 || windowBps * cfg_.headroom > reserveBps)
        busyUntilUs_ = nowUs + cfg_.quietUs;
}

bool ShareAllocator::screenIdle(int64_t nowUs) const { return nowUs >= busyUntilUs_; }

bool ShareAllocator::lending(int64_t nowUs) const
{
    std::lock_guard l(m_);
    return camera_ && screen_ && screenIdle(nowUs);
}

double ShareAllocator::share(Stream s, int64_t nowUs)
{
    std::lock_guard l(m_);
    if (!(camera_ && screen_)) return 1.0;
    const double screen = cfg_.screenShare;
    if (s == Stream::Screen) return screen;
    return screenIdle(nowUs) ? 1.0 - cfg_.reserve - cfg_.lendHeadroom : 1.0 - screen;
}

} // namespace p2p::video
