#include "net/cc/congestion_controller.h"

#include <algorithm>
#include <limits>

namespace p2p::net::cc {

namespace {
constexpr int64_t kBaseBucketUs = 1'000'000;
constexpr size_t kBaseBuckets = 30;
// Clock skew: minima over 10 s windows, up to 2 min of them. Skew is only
// believed when at least 6 completed windows (60 s) each rose by a similar
// step: a real queue under this controller is drained by its cuts long
// before that, a skewed clock keeps rising whatever the rate.
constexpr int64_t kSkewWindowUs = 10'000'000;
constexpr size_t kSkewWindows = 12;
constexpr size_t kSkewMinWindows = 6;
constexpr double kSkewMin = 100e-6;  // below this the inflation is < 3 ms: harmless
constexpr double kSkewMax = 1000e-6;
constexpr int64_t kQueueWindowUs = 50'000;
constexpr int64_t kDeliveredWindowUs = 300'000;
constexpr int64_t kDeliveredMinSpanUs = 100'000;
constexpr int64_t kLossWindowUs = 250'000;
constexpr int64_t kRateWindowUs = 500'000;
constexpr int64_t kPacingHoldUs = 10'000'000;
constexpr int64_t kNearCongestionUs = 20'000'000;
constexpr int64_t kPolicerHoldUs = 10'000'000;
constexpr size_t kPolicerHistory = 8; // loss windows (2 s) the delivered rate is compared against
constexpr double kPolicerQuiet = 0.03; // mean loss of the windows before it (random loss is steady)
// The lossy window's acked rate vs the mean before it: a fade or random loss
// takes the loss off what gets through (ratio 1 - loss), a policer passes its
// rate whatever is offered (ratio ~1). Threshold 1 - loss/4.
constexpr double kPolicerFlat = 0.25;
constexpr double kCeGain = 1.0 / 16.0;
constexpr int kEcnCe = 3;
} // namespace

CongestionController::CongestionController(Config cfg) : cfg_(cfg), log_(kLog)
{
    cfg_.minBps = std::max<int64_t>(cfg_.minBps, 50'000);
    cfg_.maxBps = std::max(cfg_.maxBps, cfg_.minBps);
    target_ = double(std::clamp(cfg_.startBps > 0 ? cfg_.startBps : cfg_.maxBps, cfg_.minBps, cfg_.maxBps));
}

CongestionController::Sent* CongestionController::lookup(uint64_t pn)
{
    auto& s = log_[pn % kLog];
    return s.pn == pn ? &s : nullptr;
}

void CongestionController::onPacketSent(uint64_t pn, int64_t nowUs, size_t bytes, uint8_t stream)
{
    auto& s = log_[pn % kLog];
    s = {pn, nowUs, uint32_t(bytes), false, false};
    highestSent_ = std::max(highestSent_, pn);

    if (stream < kStreams) {
        auto& r = streamRate_[stream];
        if (r.startUs == 0) r.startUs = nowUs;
        r.bytes += bytes;
    }
    // A stream's window closes on its own packet; one that has been silent
    // for two windows is closed by any packet, so a stopped stream falls to 0
    // instead of keeping its last rate (and a sparse one isn't split up).
    for (size_t i = 0; i < kStreams; ++i) {
        auto& r = streamRate_[i];
        if (r.startUs == 0) continue;
        const int64_t dt = nowUs - r.startUs;
        if (dt >= (i == stream ? kRateWindowUs : 2 * kRateWindowUs)) {
            r.bps = int64_t(double(r.bytes) * 8e6 / double(dt));
            r.bytes = 0;
            r.startUs = nowUs;
        }
    }
}

int64_t CongestionController::streamBps(uint8_t stream) const
{
    return stream < kStreams ? streamRate_[stream].bps : 0;
}

void CongestionController::updateSkew()
{
    // Completed windows only (the newest is still filling).
    skew_ = 0;
    const size_t n = skewWindows_.size() - 1;
    if (n < kSkewMinWindows) return;
    const auto& first = skewWindows_.front();
    const auto& last = skewWindows_[n - 1];
    const double slope = double(last.second - first.second) / double(last.first - first.first);
    if (slope < kSkewMin) return;
    const double step = slope * double(kSkewWindowUs);
    for (size_t i = 1; i < n; ++i) {
        const double d = double(skewWindows_[i].second - skewWindows_[i - 1].second);
        if (d < 0.25 * step || d > 4.0 * step) return; // not a steady drift
    }
    skew_ = std::min(slope, kSkewMax);
}

void CongestionController::updateBase(int64_t nowUs, int64_t owd)
{
    if (baseBuckets_.empty() || nowUs - baseBuckets_.back().first >= kBaseBucketUs) {
        baseBuckets_.emplace_back(nowUs, owd);
        while (baseBuckets_.size() > kBaseBuckets) baseBuckets_.pop_front();
    } else {
        baseBuckets_.back().second = std::min(baseBuckets_.back().second, owd);
    }
    if (skewWindows_.empty() || nowUs - skewWindows_.back().first >= kSkewWindowUs) {
        skewWindows_.emplace_back(nowUs, owd);
        while (skewWindows_.size() > kSkewWindows) skewWindows_.pop_front();
        updateSkew();
    } else {
        skewWindows_.back().second = std::min(skewWindows_.back().second, owd);
    }
    // Each bucket's minimum, carried forward by the drift since it was taken.
    baseOwd_ = std::numeric_limits<int64_t>::max();
    for (const auto& b : baseBuckets_)
        baseOwd_ = std::min(baseOwd_, b.second + int64_t(skew_ * double(nowUs - b.first)));
    haveBase_ = true;
}

void CongestionController::onFeedback(const TransportFeedback& fb, int64_t nowUs)
{
    ++st_.reports;
    uint64_t newAcked = 0, newCe = 0, newLost = 0;
    int64_t reportMinOwd = std::numeric_limits<int64_t>::max();
    const Sent* newest = nullptr;
    int64_t newestArrival = 0;

    for (const auto& e : fb.entries) {
        if (!e.received) continue;
        Sent* s = lookup(e.pn);
        if (!s || s->acked) continue;
        if (s->lost) { // arrived after we gave up on it: reordering, not loss
            s->lost = false;
            ++st_.spuriousLost;
            if (st_.lost) --st_.lost;
            if (windowLost_) --windowLost_;
        }
        s->acked = true;
        ++newAcked;
        ++windowAcked_;
        windowAckedBytes_ += s->bytes;
        if (e.ecn == kEcnCe) ++newCe;
        const int64_t owd = e.arrivalUs - s->sendUs;
        reportMinOwd = std::min(reportMinOwd, owd);
        updateBase(nowUs, owd);
        delivered_.emplace_back(e.arrivalUs, int64_t(s->bytes));
        deliveredAt_.push_back(nowUs);
        if (!newest || s->pn > newest->pn) {
            newest = s;
            newestArrival = e.arrivalUs;
        }
        highestAcked_ = std::max(highestAcked_, s->pn);
    }
    st_.acked += newAcked;
    st_.ceMarked += newCe;
    if (newAcked == 0) return;

    // RTT from the newest packet: total time minus how long the receiver held it.
    if (newest) {
        const int64_t rtt = std::max<int64_t>(100, nowUs - newest->sendUs - (fb.reportUs - newestArrival));
        srtt_ = srtt_ == 0 ? rtt : (7 * srtt_ + rtt) / 8;
    }

    // Loss: packets a report says are missing while newer ones made it.
    // Packets no report covered (the report itself was lost) stay unknown,
    // so reverse-path loss doesn't look like forward congestion.
    for (const auto& e : fb.entries) {
        if (e.received || e.pn + kReorderPackets >= highestAcked_) continue;
        Sent* s = lookup(e.pn);
        if (s && !s->acked && !s->lost) {
            s->lost = true;
            ++newLost;
        }
    }
    st_.lost += newLost;
    windowLost_ += newLost;

    // Queue delay: minimum of the per-report minima over the last 50 ms.
    if (haveBase_ && reportMinOwd != std::numeric_limits<int64_t>::max()) {
        qSamples_.emplace_back(nowUs, std::max<int64_t>(0, reportMinOwd - baseOwd_));
    }
    while (!qSamples_.empty() && nowUs - qSamples_.front().first > kQueueWindowUs) qSamples_.pop_front();
    if (!qSamples_.empty()) {
        qdelay_ = std::numeric_limits<int64_t>::max();
        for (const auto& q : qSamples_) qdelay_ = std::min(qdelay_, q.second);
    }

    // Delivery rate over the arrival-time span of the last 300 ms of acks.
    while (!deliveredAt_.empty() && nowUs - deliveredAt_.front() > kDeliveredWindowUs) {
        deliveredAt_.pop_front();
        delivered_.pop_front();
    }
    if (delivered_.size() >= 2) {
        int64_t lo = delivered_.front().first, hi = lo, bytes = 0;
        for (size_t i = 0; i < delivered_.size(); ++i) {
            lo = std::min(lo, delivered_[i].first);
            hi = std::max(hi, delivered_[i].first);
            if (i) bytes += delivered_[i].second;
        }
        if (hi - lo >= kDeliveredMinSpanUs) deliveredBps_ = int64_t(double(bytes) * 8e6 / double(hi - lo));
    }

    // Loss rate per 250 ms window; the smoothed value attacks fast, decays slowly.
    if (lossWindowStart_ == 0) lossWindowStart_ = nowUs;
    if (nowUs - lossWindowStart_ >= kLossWindowUs) {
        const uint64_t total = windowAcked_ + windowLost_;
        windowLoss_ = total ? double(windowLost_) / double(total) : 0.0;
        lossWindows_.emplace_back(int64_t(double(windowAckedBytes_) * 8e6 / double(nowUs - lossWindowStart_)),
                                  windowLoss_);
        windowAckedBytes_ = 0;
        while (lossWindows_.size() > kPolicerHistory + 1) lossWindows_.pop_front();
        lossRate_ = windowLoss_ > lossRate_ ? windowLoss_ : 0.8 * lossRate_ + 0.2 * windowLoss_;
        windowAcked_ = windowLost_ = 0;
        lossWindowStart_ = nowUs;
    }

    ceAlpha_ = (1.0 - kCeGain) * ceAlpha_ + kCeGain * double(newCe) / double(newAcked);
    control(nowUs, newLost, newCe);
}

void CongestionController::congestion(int64_t nowUs, int64_t before)
{
    lastCongestionUs_ = nowUs;
    lastReduceUs_ = nowUs;
    lastCongestionBps_ = double(before);
}

void CongestionController::control(int64_t nowUs, uint64_t newLost, uint64_t newCe)
{
    const int64_t dt = lastUpdateUs_ ? std::clamp<int64_t>(nowUs - lastUpdateUs_, 0, 100'000) : 0;
    lastUpdateUs_ = nowUs;
    const int64_t tgt = cfg_.queueDelayTargetUs;
    const int64_t q = qdelay_;
    // One reaction per RTT plus the time the queue signal needs to show it.
    const bool canReduce = nowUs - lastReduceUs_ >= srtt_ + kQueueWindowUs + reduceHoldUs_;
    const int64_t before = int64_t(target_);

    if (newCe > 0 && canReduce) {
        target_ *= 1.0 - std::clamp(ceAlpha_, 0.02, 1.0) / 2.0;
        ++st_.ceEvents;
        congestion(nowUs, before);
        reduceHoldUs_ = 0;
    } else if (q > tgt && canReduce) {
        target_ *= 1.0 - std::clamp(0.5 * double(q - tgt) / double(q), 0.02, 0.3);
        if (q > 2 * tgt && deliveredBps_ > 0)
            target_ = std::min(target_, double(deliveredBps_) * std::max(0.5, 1.0 - double(q) / 400'000.0));
        ++st_.delayEvents;
        congestion(nowUs, before);
        reduceHoldUs_ = std::min<int64_t>(q, 200'000);
    } else if (newLost > 0 && canReduce && (q > tgt / 2 || windowLoss_ > 0.1)) {
        target_ *= windowLoss_ > 0.1 ? 1.0 - 0.5 * std::min(windowLoss_, 0.5) : 0.85;
        // Heavy loss without a queue while sending what the target allows: a
        // policer, and what got through is its rate. Held there for a while:
        // probing above it only buys more loss. (App limited, delivered is
        // just the stream's rate and random loss would ratchet it down.)
        // A policer's loss starts when the rate crosses it (random loss is
        // there all along: the windows before must be near loss free), and
        // it passes the same rate lossy or not (a fade cuts what gets
        // through below the windows before it: delivered must be flat). Not
        // lowered or renewed while held: a measurement taken under the cap
        // would compound it.
        int64_t sentBps = 0;
        double priorAcked = 0, priorLoss = 0;
        for (const auto& r : streamRate_) sentBps += r.bps;
        const size_t prior = lossWindows_.empty() ? 0 : lossWindows_.size() - 1;
        for (size_t i = 0; i < prior; ++i) {
            priorAcked += double(lossWindows_[i].first) / double(prior);
            priorLoss += lossWindows_[i].second / double(prior);
        }
        if (cfg_.policerCap && nowUs >= policerUntilUs_ && windowLoss_ > 0.1 && q < tgt / 2 && deliveredBps_ > 0 &&
            double(sentBps) > 0.8 * double(before) && !lossWindows_.empty() && priorLoss < kPolicerQuiet &&
            double(lossWindows_.back().first) >= (1.0 - kPolicerFlat * windowLoss_) * priorAcked) {
            policerBps_ = 0.9 * double(deliveredBps_);
            policerUntilUs_ = nowUs + kPolicerHoldUs;
            ++st_.policerEvents;
            target_ = std::min(target_, policerBps_);
        }
        ++st_.lossEvents;
        congestion(nowUs, before);
        reduceHoldUs_ = 0;
    } else if (q < tgt / 2) {
        const bool appLimited = deliveredBps_ > 0 && target_ > 1.6 * double(deliveredBps_);
        if (!appLimited) {
            const bool near = lastCongestionUs_ != 0 && nowUs - lastCongestionUs_ < kNearCongestionUs &&
                              target_ > 0.85 * lastCongestionBps_ && target_ < 1.15 * lastCongestionBps_;
            const double perSecond = near ? 0.12 : 0.5;
            const double up = target_ * (1.0 + perSecond * double(dt) / 1e6);
            target_ = nowUs < policerUntilUs_ ? std::max(target_, std::min(up, policerBps_)) : up;
        }
    }
    target_ = std::clamp(target_, double(cfg_.minBps), double(cfg_.maxBps));
}

int64_t CongestionController::pacingBps(int64_t nowUs) const
{
    if (lastCongestionUs_ == 0 || nowUs - lastCongestionUs_ > kPacingHoldUs) return 0;
    return int64_t(target_ * 1.5);
}

CongestionController::Stats CongestionController::stats(int64_t nowUs) const
{
    Stats s = st_;
    s.targetBps = int64_t(target_);
    s.pacingBps = pacingBps(nowUs);
    s.deliveredBps = deliveredBps_;
    s.queueDelayUs = qdelay_;
    s.srttUs = srtt_;
    s.lossRate = lossRate_;
    s.ceAlpha = ceAlpha_;
    s.skewPpm = skew_ * 1e6;
    return s;
}

} // namespace p2p::net::cc
