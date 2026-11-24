#pragma once

#include <cstdint>
#include <vector>

namespace p2p::video {

// Encoder operating points for congestion control. FFmpeg's hevc_vaapi and
// libx265 only apply rate-control settings when the encoder is opened, so
// with them every bitrate change re-opens the encoder and costs a keyframe;
// the ladder therefore has discrete rungs (each ~0.7x the one above) and the
// selector switches with hysteresis. The native HEVC encoder retargets live,
// so with it only a size change re-opens the encoder. (It still runs at the
// rung's rate: following the budget between rungs was measured to cost
// latency on a tight link -- the gap is the headroom.) Resolution steps
// down when the bits per pixel would get too thin.
struct Rung {
    int kbps = 0;
    int width = 0, height = 0;
};

// Rungs from |maxKbps| down to |minKbps|, best first. Sizes never exceed
// the source and stay even (NV12).
std::vector<Rung> buildLadder(int maxKbps, int minKbps, int width, int height, int fps);

class RungSelector {
public:
    explicit RungSelector(std::vector<Rung> ladder) : ladder_(std::move(ladder)) {}

    // |budgetKbps|: what congestion control leaves for the encoder. Returns
    // true when the rung changed (re-open the encoder).
    //  * down: right away when the budget is < 80% of the current rung,
    //    otherwise once it has been short for 300 ms;
    //  * up: one rung, once the budget covers it with 10% headroom for 2 s,
    //    and at least 2 s after the last switch. A step up is a probe: if
    //    the budget falls short within 10 s, go back to the rung we came
    //    from (not further, unless the budget is below 60% of it) and don't
    //    retry that rung for 10 s, doubling per consecutive failure up to
    //    80 s. The controller's cut overshoots while it recovers, so for 3 s
    //    after a failed probe only a budget below 70% of the rung drops us.
    bool update(double budgetKbps, int64_t nowUs);

    // Fill probes, for encoders that undershoot their rung (VideoToolbox
    // never pads): delivered then stays far below the rung, the
    // controller's app-limited hold keeps the target below what the next
    // rung needs, and the ladder never steps up. With fill probes on, a
    // step up needs a probe first: right after a switch (and 1 s after the
    // last congestion signal) the stream tops what it sends up to
    // fillKbps() (1.1x the next rung, never above the controller's budget)
    // with parity, so the target can grow on real delivered bytes. The
    // step happens once the budget has covered the next rung with 10%
    // headroom for 2 s of filling (and 2 s after the last switch, as
    // without fill). A congestion signal, a queue above 5 ms
    // (onQueueDelay), a budget below the current rung or 8 s without the
    // step fail the probe: the next rung is then held like a failed step
    // up (10 s, doubling up to 80 s), with no keyframe or size change spent.
    void setFillProbes(bool on) { fill_ = on; }
    void onCongestion(int64_t nowUs); // the controller cut its target
    void onQueueDelay(int64_t queueDelayUs, int64_t nowUs);
    double fillKbps() const;          // 0 = no probe running
    uint64_t fillProbes() const { return fills_; }
    uint64_t failedFillProbes() const { return failedFills_; }

    int index() const { return cur_; }
    const Rung& rung() const { return ladder_[size_t(cur_)]; }
    const std::vector<Rung>& ladder() const { return ladder_; }
    uint64_t switches() const { return switches_; }
    uint64_t failedProbes() const { return failedProbes_; }

private:
    int fits(double kbps) const; // best rung with rate <= kbps (or the last)
    void failFill(int64_t nowUs);

    std::vector<Rung> ladder_;
    int cur_ = 0;
    int64_t lastSwitchUs_ = 0;
    int64_t shortSinceUs_ = 0, roomSinceUs_ = 0;
    uint64_t switches_ = 0, failedProbes_ = 0;
    bool probing_ = false;
    int64_t probeStartUs_ = 0, settleUntilUs_ = 0;
    std::vector<int64_t> holdUntilUs_, backoffUs_; // per rung
    bool fill_ = false;
    int64_t fillStartUs_ = 0;      // 0 = no fill probe running
    int64_t lastCongestionUs_ = 0; // fill probes start only after a quiet second
    uint64_t fills_ = 0, failedFills_ = 0;
};

} // namespace p2p::video
