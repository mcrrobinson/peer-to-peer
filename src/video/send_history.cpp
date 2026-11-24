#include "video/send_history.h"

#include "video/video_packetizer.h"

#include <algorithm>

namespace p2p::video {

void SendHistory::add(uint32_t frameId, int64_t sentUs, std::vector<std::vector<uint8_t>> fragments, int fecBlock,
                      int fecParity)
{
    Frame f;
    f.id = frameId;
    f.sentUs = sentUs;
    f.fecBlock = fecParity ? std::max(1, fecBlock) : 0;
    f.fecParity = fecParity;
    f.fragments.resize(fragments.size());
    for (size_t i = 0; i < fragments.size(); ++i) {
        f.bytes += fragments[i].size();
        f.fragments[i].payload = std::move(fragments[i]);
    }
    if (fecParity) f.parityLost.assign((f.fragments.size() + size_t(f.fecBlock) - 1) / size_t(f.fecBlock), 0);
    bytes_ += f.bytes;
    frames_.push_back(std::move(f));
    while (!frames_.empty() && (sentUs - frames_.front().sentUs > cfg_.keepUs || bytes_ > cfg_.maxBytes)) {
        bytes_ -= frames_.front().bytes;
        frames_.pop_front();
    }
}

SendHistory::Frame* SendHistory::find(uint32_t id, int64_t nowUs)
{
    auto it = std::find_if(frames_.begin(), frames_.end(), [&](const Frame& f) { return f.id == id; });
    // The history is pruned only when a frame is added, so while frames are
    // skipped check the age here too.
    if (it == frames_.end() || nowUs - it->sentUs > cfg_.maxResendAgeUs) return nullptr;
    return &*it;
}

bool SendHistory::resendOne(Frame& f, size_t i, int64_t nowUs, bool repair, const Resend& resend, Result& r)
{
    Fragment& frag = f.fragments[i];
    if (repair && frag.repairs >= cfg_.maxRepairs) {
        ++r.missed;
        return false;
    }
    if (!resend(frag.payload, tag(f.id, uint16_t(i)))) {
        ++r.missed;
        return false;
    }
    frag.resentUs = nowUs;
    if (repair) ++frag.repairs;
    ++r.sent;
    return true;
}

SendHistory::Result SendHistory::onNack(uint32_t frameId, uint16_t index, int64_t nowUs, int64_t rttUs,
                                        const Resend& resend)
{
    Result r;
    Frame* f = find(frameId, nowUs);
    if (!f) {
        ++r.missed;
        return r;
    }
    auto one = [&](size_t i) {
        // Resent less than a round trip ago: the receiver asked before that
        // copy could reach it.
        const Fragment& frag = f->fragments[i];
        if (frag.resentUs && nowUs - frag.resentUs < rttUs) {
            ++r.deduped;
            return;
        }
        resendOne(*f, i, nowUs, false, resend, r);
    };
    if (index == NackItem::kWholeFrame) {
        for (size_t i = 0; i < f->fragments.size(); ++i) one(i);
    } else if (index < f->fragments.size()) {
        one(index);
    } else {
        ++r.missed;
    }
    return r;
}

void SendHistory::repairBlock(Frame& f, int block, int64_t nowUs, const Resend& resend, Result& r)
{
    const int lo = block * f.fecBlock;
    const int hi = std::min<int>(int(f.fragments.size()), lo + f.fecBlock);
    // Losses the block's parity can't rebuild, minus copies already on the way.
    int need = f.parityLost[size_t(block)] - f.fecParity;
    for (int i = lo; i < hi; ++i) {
        const Fragment& frag = f.fragments[size_t(i)];
        if (frag.lost && !frag.resentUs) ++need;
    }
    for (int i = lo; i < hi && need > 0; ++i) {
        const Fragment& frag = f.fragments[size_t(i)];
        if (!frag.lost || frag.resentUs) continue;
        if (resendOne(f, size_t(i), nowUs, true, resend, r)) --need;
    }
}

SendHistory::Result SendHistory::onLost(uint64_t t, int64_t sentUs, int64_t nowUs, const Resend& resend)
{
    Result r;
    if (!(t >> 63)) return r;
    const uint32_t id = uint32_t(t >> 16);
    const auto index = uint16_t(t);
    Frame* f = find(id, nowUs);
    if (!f) {
        ++r.missed;
        return r;
    }
    const size_t count = f->fragments.size();
    if (index >= count) { // a parity fragment
        if (!f->fecParity) return r;
        const size_t block = (index - count) / size_t(f->fecParity);
        if (block >= f->parityLost.size()) return r;
        ++f->parityLost[block];
        repairBlock(*f, int(block), nowUs, resend, r);
        return r;
    }
    Fragment& frag = f->fragments[index];
    if (frag.resentUs) {
        // A copy newer than the lost packet is on its way: nothing to do.
        if (sentUs < frag.resentUs) {
            frag.lost = true;
            ++r.deduped;
            return r;
        }
        resendOne(*f, index, nowUs, true, resend, r); // the newest copy was lost
        return r;
    }
    frag.lost = true;
    if (f->fecParity)
        repairBlock(*f, int(index) / f->fecBlock, nowUs, resend, r);
    else
        resendOne(*f, index, nowUs, true, resend, r);
    return r;
}

} // namespace p2p::video
