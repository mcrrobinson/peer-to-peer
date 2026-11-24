// Congestion control: feedback wire format, and the controller driven by a
// simulated bottleneck link (discrete time, 100 us ticks).
#include "net/cc/congestion_controller.h"
#include "net/cc/transport_feedback.h"
#include "net/media_transport.h"
#include "video/rate_ladder.h"
#include "video/video_packetizer.h"
#include "video/video_stream.h"
#include "video/window_fec.h"

#include <QTest>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <random>

using namespace p2p::net::cc;
using p2p::video::buildLadder;
using p2p::video::RungSelector;

namespace {

// One direction of media over a bottleneck: a drop-tail queue drained at
// |rateBps|, then |delayUs| of propagation. Feedback comes back after
// |delayUs| without queueing. Video is generated as frame bursts at the
// controller's rate (minus audio), paced when the controller asks.
struct LinkSim {
    struct Config {
        int64_t rateBps = 10'000'000;
        int64_t delayUs = 1'000;
        int64_t queueUs = 100'000;     // drop-tail buffer, in drain time
        int64_t ceThresholdUs = 0;     // L4S step marking (0 = no ECN marks)
        double randomLoss = 0.0;
        int fps = 60;
        CongestionController::Config cc;
    };
    struct Window {
        double avgTargetBps = 0, avgQueueUs = 0, maxQueueUs = 0, lossRate = 0;
        uint64_t sent = 0, delivered = 0, ceMarked = 0;
    };

    explicit LinkSim(Config c) : cfg(c), cc(c.cc), rng(42) {}

    Config cfg;
    CongestionController cc;
    FeedbackBuilder rx;
    std::mt19937 rng;
    int64_t now = 1'000'000;
    uint64_t nextPn = 1;
    int64_t linkFreeUs = 0;
    int64_t nextFrameUs = 0, nextAudioUs = 0, nextFeedbackUs = 0, pacerNextUs = 0;
    struct Queued { size_t bytes; uint8_t stream; uint64_t tag; };
    std::deque<Queued> pacerQueue;
    size_t pacerBytes = 0;
    // Optional video source run every tick instead of the built-in one
    // (which sends exactly the controller's video rate); |onDelivered| sees
    // each video packet's tag when it reaches the receiver.
    std::function<void()> source;
    std::function<void(uint64_t tag)> onDelivered;
    // Sees each tagged packet as it enters the link: its arrival time at
    // the receiver, or -1 if it is lost.
    std::function<void(uint64_t tag, int64_t arriveUs)> onSent;
    struct InFlight { int64_t at; uint64_t pn; uint8_t ecn; uint64_t tag; };
    std::deque<InFlight> inFlight;
    struct Fb { int64_t at; TransportFeedback fb; };
    std::deque<Fb> feedback;
    Window w;
    double sumQueue = 0;
    uint64_t queueSamples = 0, lost = 0, targetSamples = 0;
    double sumTarget = 0;
    // Bottleneck queueing of every audio packet (callers clear it).
    std::vector<int64_t> audioQueueUs;
    // As MediaTransport::setPaceAlways: pace at the controller's rate even
    // without a congestion signal.
    bool paceAlways = false;
    int64_t pacing() const
    {
        const int64_t p = cc.pacingBps(now);
        return p == 0 && paceAlways ? cc.pacingRateBps() : p;
    }

    void enqueue(size_t bytes, uint8_t stream, uint64_t tag)
    {
        pacerQueue.push_back({bytes, stream, tag});
        pacerBytes += bytes;
    }
    // Time the pacer needs to drain what it holds (0 when not pacing).
    int64_t pacerQueueUs() const
    {
        const int64_t pace = pacing();
        return pace ? int64_t(double(pacerBytes) * 8e6 / double(pace)) : 0;
    }

    void send(size_t bytes, uint8_t stream, uint64_t tag = 0)
    {
        const uint64_t pn = nextPn++;
        cc.onPacketSent(pn, now, bytes, stream);
        ++w.sent;
        if (cfg.randomLoss > 0 && std::uniform_real_distribution<>(0, 1)(rng) < cfg.randomLoss) {
            ++lost;
            if (onSent && tag) onSent(tag, -1);
            return;
        }
        const int64_t start = std::max(now, linkFreeUs);
        const int64_t queued = start - now;
        if (queued > cfg.queueUs) {
            ++lost;
            if (onSent && tag) onSent(tag, -1);
            return;
        }
        linkFreeUs = start + int64_t(double(bytes) * 8e6 / double(cfg.rateBps));
        const int64_t twoPackets = int64_t(2 * 1468 * 8e6 / double(cfg.rateBps));
        const bool ce = cfg.ceThresholdUs > 0 && queued > std::max(cfg.ceThresholdUs, twoPackets);
        if (ce) ++w.ceMarked;
        if (stream == 0) audioQueueUs.push_back(queued);
        inFlight.push_back({linkFreeUs + cfg.delayUs, pn, uint8_t(ce ? 3 : 1), tag});
        if (onSent && tag) onSent(tag, linkFreeUs + cfg.delayUs);
        sumQueue += double(queued);
        w.maxQueueUs = std::max(w.maxQueueUs, double(queued));
        ++queueSamples;
    }

    void step()
    {
        if (now >= nextAudioUs) {
            send(120, 0);
            nextAudioUs = now + 10'000;
        }
        if (source) {
            source();
        } else if (now >= nextFrameUs) {
            const double videoBps = std::max(0.0, double(cc.targetBps() - cc.streamBps(0)));
            size_t bytes = size_t(videoBps / 8.0 / cfg.fps);
            while (bytes > 0) {
                const size_t n = std::min<size_t>(bytes, 1200);
                enqueue(n + 40, 1, 0);
                bytes -= n;
            }
            nextFrameUs = now + 1'000'000 / cfg.fps;
        }
        const int64_t pace = pacing();
        while (!pacerQueue.empty() && (pace == 0 || pacerNextUs <= now)) {
            const Queued q = pacerQueue.front();
            pacerQueue.pop_front();
            pacerBytes -= q.bytes;
            const size_t n = q.bytes;
            send(n, q.stream, q.tag);
            if (pace) pacerNextUs = std::max(pacerNextUs, now - 1'000) + int64_t(double(n) * 8e6 / double(pace));
        }
        while (!inFlight.empty() && inFlight.front().at <= now) {
            rx.onPacket(inFlight.front().pn, now, inFlight.front().ecn);
            if (onDelivered && inFlight.front().tag) onDelivered(inFlight.front().tag);
            ++w.delivered;
            inFlight.pop_front();
        }
        if (now >= nextFeedbackUs && rx.hasNew()) {
            if (auto fb = rx.build(now, TransportFeedback::maxEntries(1400))) feedback.push_back({now + cfg.delayUs, *fb});
            nextFeedbackUs = now + 10'000;
        }
        while (!feedback.empty() && feedback.front().at <= now) {
            cc.onFeedback(feedback.front().fb, now);
            feedback.pop_front();
        }
        sumTarget += double(cc.targetBps());
        ++targetSamples;
        now += 100;
    }

    // Runs for |us| and returns stats for that stretch only.
    Window run(int64_t us)
    {
        w = {};
        sumQueue = sumTarget = 0;
        queueSamples = targetSamples = lost = 0;
        const int64_t end = now + us;
        while (now < end) step();
        w.avgTargetBps = targetSamples ? sumTarget / double(targetSamples) : 0;
        w.avgQueueUs = queueSamples ? sumQueue / double(queueSamples) : 0;
        w.lossRate = w.sent ? double(lost) / double(w.sent) : 0;
        return w;
    }
};

void report(const char* label, const LinkSim& s, const LinkSim::Window& w)
{
    const auto st = s.cc.stats(s.now);
    qInfo("%s: target avg %.2f Mbps (now %.2f), queue avg %.1f ms max %.1f ms, loss %.2f%%, ce %llu, "
          "events delay %llu loss %llu ce %llu, srtt %.1f ms",
          label, w.avgTargetBps / 1e6, double(st.targetBps) / 1e6, w.avgQueueUs / 1000, w.maxQueueUs / 1000,
          w.lossRate * 100, (unsigned long long)w.ceMarked, (unsigned long long)st.delayEvents,
          (unsigned long long)st.lossEvents, (unsigned long long)st.ceEvents, double(st.srttUs) / 1000);
}


// Audio over the bottleneck: its queueing, and a model of
// audio::JitterBuffer (depth = p95 of the last 2 s + 2 ms): mean depth, and
// packets later than it (a concealment or a boost).
struct AudioStats {
    double p99Ms = 0, depthMs = 0, latePct = 0;
};
AudioStats audioStats(const std::vector<int64_t>& queueUs)
{
    AudioStats r;
    std::vector<double> ms;
    for (int64_t q : queueUs) ms.push_back(double(q) / 1000.0);
    if (ms.empty()) return r;
    auto sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    r.p99Ms = sorted[size_t(double(sorted.size() - 1) * 0.99)];
    constexpr size_t kWindow = 200; // 2 s of 10 ms packets
    uint64_t late = 0, n = 0;
    double depthSum = 0;
    std::vector<double> w;
    for (size_t i = kWindow; i < ms.size(); ++i) {
        w.assign(ms.begin() + std::ptrdiff_t(i - kWindow), ms.begin() + std::ptrdiff_t(i));
        std::nth_element(w.begin(), w.begin() + std::ptrdiff_t(kWindow * 95 / 100), w.end());
        const double depth = w[kWindow * 95 / 100] + 2.0;
        depthSum += depth;
        ++n;
        if (ms[i] > depth) ++late;
    }
    if (n) {
        r.depthMs = depthSum / double(n);
        r.latePct = 100.0 * double(late) / double(n);
    }
    return r;
}

// One camera direction as VideoSendStream sends it -- 30 fps sized to the
// controller's budget / (1 + last FEC rate) through a RungSelector, auto FEC
// in Hybrid mode (per-frame Reed-Solomon when it fits the cap, else window
// parity), data then parity into the pacer, frames skipped behind a backed-up
// pacer -- with audio every 10 ms, random loss on the link, and NACK resends
// (hole noticed 3 ms after the frame's last arrival, request one-way back,
// retried at the receiver's spacing). A frame completes when its data (or
// enough of it plus parity) arrived and is shown in order.
struct CameraSim {
    using RateFn = std::function<double(const p2p::video::FecPolicyInput&)>;
    // Given this frame's FEC input as if unpaced: ask the transport to pace
    // always?
    using PaceFn = std::function<bool(const p2p::video::FecPolicyInput& unpaced, int64_t nowUs)>;
    struct Result {
        AudioStats audio;
        double camP50 = 0, camP95 = 0, camP99 = 0, lostPct = 0, targetMbps = 0, pacedPct = 0, videoKbps = 0;
        uint64_t frames = 0, skipped = 0, parity = 0, resends = 0;
    };

    CameraSim(int64_t linkBps, int64_t oneWayUs, double loss, RateFn r, PaceFn p, uint64_t seed, double fill = 1.0, int sceneKbps = 0)
        : fill(fill), sceneKbps(sceneKbps), sim(config(linkBps, oneWayUs, loss)), ladder(buildLadder(12000, 300, 1920, 1080, 30)), rate(std::move(r)),
          pace(std::move(p)), rng(seed)
    {
        sim.rng.seed(uint32_t(seed * 7919 + 13));
        sim.source = [this] { tick(); };
        sim.onSent = [this](uint64_t tag, int64_t at) { sent(tag, at); };
    }

    Result run(int64_t warmupUs, int64_t us)
    {
        sim.run(warmupUs);
        const size_t first = frames.size();
        const uint64_t skip0 = skipped, par0 = parity, res0 = resends;
        sim.audioQueueUs.clear();
        int64_t pacedTicks = 0, ticks = 0;
        double bytes0 = videoBytes;
        const int64_t end = sim.now + us;
        sim.w = {};
        double targetSum = 0;
        while (sim.now < end) {
            sim.step();
            ++ticks;
            pacedTicks += sim.pacing() > 0;
            targetSum += double(sim.cc.targetBps());
        }
        sim.run(1'000'000); // drain: resends of the last frames
        Result r;
        r.audio = audioStats(sim.audioQueueUs);
        r.targetMbps = targetSum / double(ticks) / 1e6;
        r.pacedPct = 100.0 * double(pacedTicks) / double(ticks);
        r.videoKbps = (videoBytes - bytes0) * 8 / (double(us) / 1e6) / 1000;
        r.skipped = skipped - skip0;
        r.parity = parity - par0;
        r.resends = resends - res0;
        std::vector<double> lat;
        int64_t shown = 0;
        uint64_t lost = 0;
        for (size_t i = first; i < frames.size(); ++i) {
            const Frame& f = frames[i];
            if (f.genUs >= end) break;
            ++r.frames;
            // Given up after the receiver's grace (~300 ms at most).
            if (!f.completeUs || f.completeUs - f.genUs > 300'000) {
                ++lost;
                continue;
            }
            shown = std::max(shown, f.completeUs);
            lat.push_back(double(shown - f.genUs) / 1000.0);
        }
        std::sort(lat.begin(), lat.end());
        auto pct = [&](double q) { return lat.empty() ? 0.0 : lat[std::min(lat.size() - 1, size_t(q * double(lat.size())))]; };
        r.camP50 = pct(0.5);
        r.camP95 = pct(0.95);
        r.camP99 = pct(0.99);
        r.lostPct = r.frames ? 100.0 * double(lost) / double(r.frames) : 0;
        return r;
    }

    // Frames as a share of the rung rate (VideoToolbox on a camera scene
    // undershoots, ~0.6x): the controller is then app limited and unpaced.
    double fill;
    // > 0: after the first 2 s (which congest the link from the controller's
    // high start) the scene caps the encoder's output whatever the rung (a
    // still camera scene), so parity adds to each frame instead of
    // displacing data.
    int sceneKbps;
    LinkSim sim;

private:
    static constexpr int kFps = 30;
    static constexpr int64_t kFrameUs = 1'000'000 / kFps;
    static constexpr size_t kWire = p2p::net::wire::kHeaderSize + p2p::net::wire::kTagSize + 28;
    enum Kind : uint64_t { Data = 0, RsParity = 1, WindowParity = 2, Resend = 3 };
    struct Frame {
        int64_t genUs = 0;
        int count = 0, block = 0, parityPerBlock = 0, windowParity = 0, total = 0, sentCount = 0;
        size_t fragBytes = 0;
        std::vector<int64_t> data;                // arrival, -1 lost
        std::vector<std::vector<int64_t>> parity; // per block
        std::vector<int64_t> window;
        int64_t blocksDoneUs = 0, completeUs = 0;
        int missing = 0;
    };
    struct ResendAt {
        int64_t at;
        size_t frame;
        int index;
    };

    static LinkSim::Config config(int64_t linkBps, int64_t oneWayUs, double loss)
    {
        LinkSim::Config c;
        c.rateBps = linkBps;
        c.delayUs = oneWayUs;
        c.randomLoss = loss;
        c.fps = kFps;
        c.cc.maxBps = 12'000'000;
        return c;
    }
    static uint64_t tag(size_t frame, Kind k, int index) { return (uint64_t(frame + 1) << 20) | (k << 16) | uint64_t(index); }

    RungSelector ladder;
    RateFn rate;
    PaceFn pace;
    std::mt19937_64 rng;
    std::vector<Frame> frames;
    std::vector<ResendAt> resendQueue;
    int64_t nextFrameUs = 0;
    double lastFecRate = 0, windowCredit = 0, videoBytes = 0;
    uint64_t skipped = 0, parity = 0, resends = 0;

    int64_t retryUs() const { return p2p::video::receiverTiming(sim.cc.stats(sim.now).srttUs).nack.retryUs; }

    void tick()
    {
        const int64_t now = sim.now;
        for (size_t i = 0; i < resendQueue.size();) {
            if (resendQueue[i].at <= now) {
                const ResendAt r = resendQueue[i];
                resendQueue.erase(resendQueue.begin() + std::ptrdiff_t(i));
                sim.enqueue(frames[r.frame].fragBytes + kWire, 1, tag(r.frame, Resend, r.index));
                ++resends;
            } else {
                ++i;
            }
        }
        if (now < nextFrameUs) return;
        nextFrameUs = (nextFrameUs ? nextFrameUs : now) + kFrameUs;
        const double avail = std::max(0.0, double(sim.cc.targetBps() - sim.cc.streamBps(0)));
        ladder.update(avail / (1.0 + lastFecRate) / 1000.0, now);
        const auto& rung = ladder.rung();
        const double cap = std::max(0.0, avail / (rung.kbps * 1000.0) - 1.0);
        if (sim.pacerQueueUs() > kFrameUs * 3 / 2) {
            ++skipped;
            return;
        }
        const bool key = frames.empty();
        const double jitter = std::uniform_real_distribution<>(0.7, 1.3)(rng);
        const double kbps = sceneKbps > 0 && now > 3'000'000 ? std::min<double>(rung.kbps * fill, sceneKbps) : rung.kbps * fill;
        const size_t size = size_t(kbps * 125.0 / kFps * jitter * (key ? 4 : 1));
        const auto st = sim.cc.stats(now);
        p2p::video::FecPolicyInput in;
        in.loss = st.lossRate;
        in.srttUs = st.srttUs;
        in.frameUs = kFrameUs;
        const int64_t pacing = sim.pacing();
        const double sendBps = pacing > 0 ? double(pacing) : 3.0 * rung.kbps * 1000.0;
        in.packetUs = int64_t(double(p2p::net::wire::kMaxPayload) * 8e6 / sendBps);
        in.keyframe = key;
        const double fec = std::min(rate(in), cap);
        lastFecRate = fec;
        p2p::video::FecPolicyInput unpaced = in;
        unpaced.packetUs = int64_t(double(p2p::net::wire::kMaxPayload) * 8e6 / (3.0 * rung.kbps * 1000.0));
        sim.paceAlways = pace(unpaced, now);

        const size_t maxPayload = p2p::net::wire::kMaxPayload - p2p::video::WindowFecEncoder::overhead(2);
        p2p::video::PacketizeOptions opt;
        int windowN = 0;
        if (p2p::video::perFrameFecFits(size, maxPayload, fec, cap)) {
            opt.fecRate = fec;
            windowCredit = 0;
        } else if (fec > 0) {
            windowCredit += fec * double(p2p::video::planFragments(size, maxPayload, opt).count);
            windowN = int(windowCredit);
            windowCredit -= windowN;
        } else {
            windowCredit = 0;
        }
        const auto plan = p2p::video::planFragments(size, maxPayload, opt);
        Frame f;
        f.genUs = now;
        f.count = int(plan.count);
        f.block = plan.fecBlock;
        f.parityPerBlock = plan.fecParity;
        f.windowParity = windowN;
        f.total = f.count + plan.parityTotal() + windowN;
        f.fragBytes = (size + plan.count - 1) / plan.count + p2p::video::FragmentHeader::kSize + 2;
        f.data.assign(size_t(f.count), 0);
        f.parity.resize(size_t(plan.blocks()));
        const size_t id = frames.size();
        frames.push_back(std::move(f));
        for (int i = 0; i < int(plan.count); ++i) sim.enqueue(frames[id].fragBytes + kWire, 1, tag(id, Data, i));
        for (int i = 0; i < plan.parityTotal(); ++i) sim.enqueue(frames[id].fragBytes + kWire, 1, tag(id, RsParity, i));
        for (int i = 0; i < windowN; ++i) sim.enqueue(frames[id].fragBytes + 20 + kWire, 1, tag(id, WindowParity, i));
        parity += uint64_t(plan.parityTotal() + windowN);
        videoBytes += double(size);
    }

    void sent(uint64_t t, int64_t at)
    {
        const size_t id = size_t(t >> 20) - 1;
        const Kind k = Kind((t >> 16) & 0xf);
        const int index = int(t & 0xffff);
        Frame& f = frames[id];
        if (k == Resend) {
            if (at < 0) { // lost again: the receiver asks again
                resendQueue.push_back({sim.now + retryUs(), id, index});
                return;
            }
            f.completeUs = std::max(f.completeUs, at);
            if (--f.missing == 0) f.completeUs = std::max(f.completeUs, f.blocksDoneUs);
            else f.completeUs = 0;
            return;
        }
        if (k == Data) f.data[size_t(index)] = at;
        else if (k == RsParity) f.parity[size_t(index / f.parityPerBlock)].push_back(at);
        else f.window.push_back(at);
        if (++f.sentCount < f.total) return;
        // Everything sent: what arrived repairs what, the rest is NACKed.
        int64_t last = 0;
        for (int64_t a : f.data) last = std::max(last, a);
        for (const auto& b : f.parity) for (int64_t a : b) last = std::max(last, a);
        for (int64_t a : f.window) last = std::max(last, a);
        std::vector<int> nack;
        int64_t done = 0;
        if (f.block > 0) {
            for (int b = 0; b * f.block < f.count; ++b) {
                std::vector<int64_t> got;
                std::vector<int> lostIdx;
                const int end = std::min(f.count, (b + 1) * f.block);
                for (int i = b * f.block; i < end; ++i) {
                    if (f.data[size_t(i)] >= 0) got.push_back(f.data[size_t(i)]);
                    else lostIdx.push_back(i);
                }
                int usable = 0;
                for (int64_t a : f.parity[size_t(b)])
                    if (a >= 0) {
                        got.push_back(a);
                        ++usable;
                    }
                std::sort(got.begin(), got.end());
                const int need = end - b * f.block;
                if (int(got.size()) >= need) {
                    done = std::max(done, got[size_t(need - 1)]);
                } else {
                    done = std::max(done, got.empty() ? 0 : got.back());
                    for (size_t j = 0; j < lostIdx.size() - size_t(usable); ++j) nack.push_back(lostIdx[j]);
                }
            }
        } else {
            int lostN = 0, usable = 0;
            for (int64_t a : f.data) lostN += a < 0;
            for (int64_t a : f.window) usable += a >= 0;
            done = last;
            if (lostN > usable)
                for (int i = 0; i < f.count && int(nack.size()) < lostN - usable; ++i)
                    if (f.data[size_t(i)] < 0) nack.push_back(i);
        }
        f.blocksDoneUs = done;
        if (nack.empty()) {
            f.completeUs = done;
            return;
        }
        f.missing = int(nack.size());
        const int64_t request = std::max(last, sim.now) + 3'000 + sim.cfg.delayUs;
        for (int i : nack) resendQueue.push_back({request, id, i});
    }
};

void reportCamera(const char* label, const CameraSim::Result& r)
{
    qInfo("%s: camera p50/p95/p99 %.1f/%.1f/%.1f ms, lost %.2f%%, skipped %llu, %.0f kbps, parity %llu, resends %llu | "
          "target %.2f Mbps, paced %.0f%% | audio queue p99 %.1f ms, jitter buffer %.1f ms, late %.2f%%",
          label, r.camP50, r.camP95, r.camP99, r.lostPct, (unsigned long long)r.skipped, r.videoKbps,
          (unsigned long long)r.parity, (unsigned long long)r.resends, r.targetMbps, r.pacedPct, r.audio.p99Ms,
          r.audio.depthMs, r.audio.latePct);
}

} // namespace

class TestCongestion : public QObject {
    Q_OBJECT
private slots:
    void feedbackRoundTrip()
    {
        FeedbackBuilder b;
        b.onPacket(10, 1'000'000, 1);
        b.onPacket(12, 1'000'500, 3);
        b.onPacket(11, 1'001'000, 0); // reordered
        QVERIFY(b.hasNew());
        auto fb = b.build(1'010'000, 100);
        QVERIFY(fb);
        QCOMPARE(fb->basePn, 10u);
        QCOMPARE(fb->entries.size(), size_t(3));
        uint8_t buf[1400];
        const size_t n = fb->serialize(buf, sizeof(buf));
        QCOMPARE(n, TransportFeedback::kHeaderSize + 6);
        auto p = TransportFeedback::parse(buf, n);
        QVERIFY(p);
        QCOMPARE(p->reportUs, 1'010'000);
        QVERIFY(p->entries[0].received && p->entries[1].received && p->entries[2].received);
        QCOMPARE(p->entries[1].ecn, uint8_t(0));
        QCOMPARE(p->entries[2].ecn, uint8_t(3));
        QVERIFY(std::abs(p->entries[0].arrivalUs - 1'000'000) <= 32);
        QVERIFY(std::abs(p->entries[1].arrivalUs - 1'001'000) <= 32);
        QVERIFY(!b.hasNew());

        // Next report: a gap at 14, and the overlap repeats 10..12.
        b.onPacket(13, 1'020'000, 1);
        b.onPacket(15, 1'021'000, 1);
        fb = b.build(1'030'000, 100);
        QCOMPARE(fb->basePn, 10u);
        QCOMPARE(fb->entries.size(), size_t(6));
        QVERIFY(fb->entries[3].received);
        QVERIFY(!fb->entries[4].received);
        QVERIFY(fb->entries[5].received);

        // Capped report keeps the newest packets.
        for (uint64_t pn = 16; pn < 500; ++pn) b.onPacket(pn, 1'040'000, 1);
        fb = b.build(1'050'000, 100);
        QCOMPARE(fb->entries.size(), size_t(100));
        QCOMPARE(fb->basePn, 400u);

        QVERIFY(!TransportFeedback::parse(buf, 10));
    }

    void controllerAcksAndDetectsLoss()
    {
        CongestionController cc;
        for (uint64_t pn = 1; pn <= 20; ++pn) cc.onPacketSent(pn, 1'000'000 + int64_t(pn) * 100, 1000, 1);
        TransportFeedback fb;
        fb.reportUs = 5'000'000;
        fb.basePn = 1;
        for (uint64_t pn = 1; pn <= 20; ++pn) {
            FeedbackEntry e;
            e.pn = pn;
            e.received = pn != 5;
            e.arrivalUs = 4'990'000 + int64_t(pn) * 100;
            fb.entries.push_back(e);
        }
        cc.onFeedback(fb, 1'012'000);
        auto s = cc.stats(1'012'000);
        QCOMPARE(s.acked, 19u);
        QCOMPARE(s.lost, 1u);
        QVERIFY(s.srttUs > 0 && s.srttUs < 20'000);
        // The "lost" packet turns up in an overlapping report: reordering.
        fb.entries[4].received = true;
        cc.onFeedback(fb, 1'013'000);
        s = cc.stats(1'013'000);
        QCOMPARE(s.lost, 0u);
        QCOMPARE(s.spuriousLost, 1u);
        QCOMPARE(s.acked, 20u);
    }

    void convergesToBottleneck()
    {
        LinkSim::Config c;
        c.rateBps = 6'000'000;
        c.delayUs = 2'000;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        report("6M start", s, s.run(3'000'000));
        const auto w = s.run(10'000'000);
        report("6M steady", s, w);
        QVERIFY2(w.avgTargetBps > 0.6 * c.rateBps && w.avgTargetBps < 1.05 * c.rateBps,
                 qPrintable(QString::number(w.avgTargetBps)));
        QVERIFY2(w.avgQueueUs < 25'000, qPrintable(QString::number(w.avgQueueUs)));
        QVERIFY(w.lossRate < 0.01);
        QVERIFY(s.cc.pacingBps(s.now) > 0); // bottleneck seen: pacing on
    }

    void followsCapacityChanges()
    {
        LinkSim::Config c;
        c.rateBps = 10'000'000;
        c.delayUs = 5'000;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        s.run(8'000'000);
        s.cfg.rateBps = 3'000'000;
        auto w = s.run(2'000'000);
        report("drop to 3M (first 2 s)", s, w);
        QVERIFY2(s.cc.targetBps() < 3'300'000, qPrintable(QString::number(s.cc.targetBps())));
        w = s.run(8'000'000);
        report("3M steady", s, w);
        QVERIFY(w.avgQueueUs < 25'000);
        s.cfg.rateBps = 10'000'000;
        w = s.run(15'000'000);
        report("back to 10M (15 s)", s, w);
        QVERIFY2(s.cc.targetBps() > 6'000'000, qPrintable(QString::number(s.cc.targetBps())));
    }

    void l4sKeepsQueueShort()
    {
        LinkSim::Config c;
        c.rateBps = 6'000'000;
        c.delayUs = 2'000;
        c.ceThresholdUs = 2'000;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        s.run(3'000'000);
        const auto w = s.run(10'000'000);
        report("L4S 6M", s, w);
        QVERIFY(w.ceMarked > 0);
        QVERIFY(s.cc.stats(s.now).ceEvents > 0);
        QVERIFY2(w.avgTargetBps > 0.55 * c.rateBps, qPrintable(QString::number(w.avgTargetBps)));
        QVERIFY2(w.avgQueueUs < 10'000, qPrintable(QString::number(w.avgQueueUs)));
        QCOMPARE(w.lossRate, 0.0);
    }

    void randomLossIsNotCongestion()
    {
        LinkSim::Config c;
        c.rateBps = 100'000'000; // never the bottleneck
        c.randomLoss = 0.05;
        c.cc.maxBps = 12'000'000;
        LinkSim s(c);
        const auto w = s.run(10'000'000);
        report("5% random loss, fat pipe", s, w);
        QVERIFY2(s.cc.targetBps() >= 11'000'000, qPrintable(QString::number(s.cc.targetBps())));
        QVERIFY(s.cc.stats(s.now).lossRate > 0.02);
        QCOMPARE(s.cc.pacingBps(s.now), int64_t(0)); // no bottleneck: bursts
    }

    void rampsUpFromLowStart()
    {
        LinkSim::Config c;
        c.rateBps = 50'000'000;
        c.cc.maxBps = 12'000'000;
        c.cc.startBps = 500'000;
        LinkSim s(c);
        s.run(10'000'000);
        report("ramp from 0.5M", s, s.run(1'000'000));
        QVERIFY2(s.cc.targetBps() >= 11'000'000, qPrintable(QString::number(s.cc.targetBps())));
    }

    // A camera with audio on DSL (2 Mbps, 20 ms one-way, 2% random loss)
    // and WAN (4 Mbps, 40 ms): the loss-only FEC (main), fecPolicyRate
    // unpaced, and fecPolicyRate pacing while it adds parity (as
    // VideoSendStream). Encoder models: on its rung; at 0.6x its rung (the
    // controller is app limited and hardly paces); scene-limited output
    // (parity then rides on top of each frame instead of displacing data --
    // the real-call regression: deeper audio jitter buffer). Pacing must
    // take the audio back to at least main's and not cost camera latency.
    void cameraFecPacingAndAudio()
    {
        using p2p::video::FecPolicyInput;
        const CameraSim::RateFn legacy = [](const FecPolicyInput& in) { return p2p::video::autoFecRate(in.loss, in.keyframe); };
        const CameraSim::RateFn policy = [](const FecPolicyInput& in) { return p2p::video::fecPolicyRate(in); };
        const CameraSim::PaceFn never = [](const FecPolicyInput&, int64_t) { return false; };
        struct Link { const char* name; int64_t bps, oneWayUs; };
        struct Model { const char* name; double fill; int sceneKbpsPer2M; };
        struct Avg { double camP95 = 0, camP99 = 0, lost = 0, depth = 0, audioP99 = 0, late = 0, parity = 0, paced = 0; };
        constexpr int kSeeds = 4;
        for (const Link l : {Link{"dsl", 2'000'000, 20'000}, Link{"wan", 4'000'000, 40'000}}) {
            for (const Model m : {Model{"on rung", 1.0, 0}, Model{"0.6x rung", 0.6, 0}, Model{"scene-limited", 1.0, 800}}) {
                auto run = [&](const char* name, const CameraSim::RateFn& rate, bool fix) {
                    Avg a;
                    for (uint64_t seed = 1; seed <= kSeeds; ++seed) {
                        int64_t until = 0; // as VideoSendStream: held 3 s
                        const CameraSim::PaceFn hold = [&until](const FecPolicyInput& in, int64_t now) {
                            if (p2p::video::fecPolicyAddsParity(in)) until = now + 3'000'000;
                            return now < until;
                        };
                        CameraSim s(l.bps, l.oneWayUs, 0.02, rate, fix ? hold : never, seed, m.fill,
                                    m.sceneKbpsPer2M * int(l.bps / 2'000'000));
                        const auto r = s.run(5'000'000, 25'000'000);
                        a.camP95 += r.camP95 / kSeeds;
                        a.camP99 += r.camP99 / kSeeds;
                        a.lost += r.lostPct / kSeeds;
                        a.depth += r.audio.depthMs / kSeeds;
                        a.audioP99 += r.audio.p99Ms / kSeeds;
                        a.late += r.audio.latePct / kSeeds;
                        a.parity += double(r.parity) / kSeeds;
                        a.paced += r.pacedPct / kSeeds;
                    }
                    qInfo("%s, %s, %s: camera p95 %.1f p99 %.1f ms, lost %.2f%%, parity %.0f / 25 s, paced %.0f%% | "
                          "audio queue p99 %.1f ms, jitter buffer %.1f ms, late %.2f%%",
                          l.name, m.name, name, a.camP95, a.camP99, a.lost, a.parity, a.paced, a.audioP99, a.depth, a.late);
                    return a;
                };
                const Avg main = run("main (loss-only FEC)", legacy, false);
                const Avg unpaced = run("policy, unpaced", policy, false);
                const Avg fixed = run("policy, paced while it adds parity", policy, true);
                // Paced: audio no worse than main's (on its rung the encoder
                // keeps the link full, the controller paces anyway at 1.5x a
                // target above the link rate, and nothing changes)...
                const Avg& ref = m.fill == 1.0 && !m.sceneKbpsPer2M ? unpaced : main;
                QVERIFY2(fixed.depth < ref.depth + 0.5, qPrintable(QString::number(fixed.depth)));
                QVERIFY2(fixed.late < ref.late + 0.2, qPrintable(QString::number(fixed.late)));
                // ...and the policy's camera gain kept.
                QVERIFY2(fixed.camP95 < unpaced.camP95 + 2.0, qPrintable(QString::number(fixed.camP95)));
                QVERIFY2(fixed.camP99 < main.camP99 + 5.0, qPrintable(QString::number(fixed.camP99)));
                QVERIFY(fixed.lost <= main.lost + 0.1);
                // Scene-limited: the unpaced policy costs audio (the regression).
                if (m.sceneKbpsPer2M) QVERIFY2(unpaced.depth > main.depth + 0.5, qPrintable(QString::number(unpaced.depth)));
            }
        }
    }

    void ladderShape()
    {
        const auto l = buildLadder(12000, 300, 1920, 1080, 60);
        QVERIFY(l.size() >= 8);
        QCOMPARE(l.front().kbps, 12000);
        QCOMPARE(l.front().width, 1920);
        QCOMPARE(l.front().height, 1080);
        QCOMPARE(l.back().kbps, 300);
        for (size_t i = 1; i < l.size(); ++i) {
            QVERIFY(l[i].kbps < l[i - 1].kbps);
            QVERIFY(l[i].width <= l[i - 1].width);
            QVERIFY(l[i].width % 2 == 0 && l[i].height % 2 == 0);
        }
        QVERIFY(l.back().width < 1920); // low rates drop resolution
        // A rate fixed at or below the minimum is a one-rung ladder.
        QCOMPARE(buildLadder(300, 300, 640, 360, 30).size(), size_t(1));
    }

    void selectorHysteresis()
    {
        RungSelector s(buildLadder(8000, 300, 1280, 720, 30)); // 8000, 5600, 3920, ...
        int64_t t = 1'000'000;
        // Slightly short: waits 300 ms before stepping down.
        QVERIFY(!s.update(7500, t));
        QVERIFY(!s.update(7500, t + 200'000));
        QVERIFY(s.update(7500, t + 300'000));
        QCOMPARE(s.rung().kbps, 5600);
        // Far short: steps straight down to what fits.
        t += 1'000'000;
        QVERIFY(s.update(2000, t));
        QVERIFY(s.rung().kbps <= 2000);
        const int low = s.index();
        // Plenty of room: one rung up after 2 s, not before.
        t += 1'000'000;
        QVERIFY(!s.update(20000, t));
        QVERIFY(!s.update(20000, t + 1'900'000));
        QVERIFY(s.update(20000, t + 2'000'000));
        QCOMPARE(s.index(), low - 1);
        // Room that doesn't cover the next rung with 10% headroom: stay.
        t += 3'000'000;
        const double next = s.ladder()[size_t(s.index() - 1)].kbps;
        QVERIFY(!s.update(next * 1.05, t));
        QVERIFY(!s.update(next * 1.05, t + 5'000'000));
        QCOMPARE(s.switches(), 3u);
    }

    void selectorBacksOffFailedProbes()
    {
        RungSelector s(buildLadder(8000, 300, 1280, 720, 30)); // 8000, 5600, 3920, 2744, 1921, 1345, ...
        int64_t t = 1'000'000;
        auto feed = [&](double kbps, int64_t forUs) {
            for (int64_t end = t + forUs; t < end; t += 33'000) s.update(kbps, t);
        };
        feed(1500, 2'000'000); // settle on 1345
        QCOMPARE(s.rung().kbps, 1345);
        const auto good = s.index();
        // Room appears: probe 1921 after 2 s.
        feed(2200, 2'100'000);
        QCOMPARE(s.rung().kbps, 1921);
        // The probe overloads the link; the controller's cut overshoots to
        // 1000 for a moment (< 0.8 x 1345 but not severe): back to 1345 only.
        feed(1000, 1'000'000);
        QCOMPARE(s.index(), good);
        QCOMPARE(s.failedProbes(), 1u);
        // Room again right away: no retry of 1921 for 10 s.
        feed(2200, 9'000'000);
        QCOMPARE(s.rung().kbps, 1345);
        feed(2200, 3'500'000);
        QCOMPARE(s.rung().kbps, 1921); // retried after the 10 s hold + the usual 2 s of room
        // Fails again: now held for 20 s.
        feed(1000, 500'000);
        QCOMPARE(s.index(), good);
        feed(2200, 15'000'000);
        QCOMPARE(s.rung().kbps, 1345);
        feed(2200, 8'000'000);
        QCOMPARE(s.rung().kbps, 1921);
        // This time it holds for 10 s: success, later probes higher are allowed.
        feed(2200, 10'500'000);
        QCOMPARE(s.rung().kbps, 1921);
        QCOMPARE(s.failedProbes(), 2u);
        // A severe drop still goes straight down past the previous rung.
        feed(400, 300'000);
        QVERIFY(s.rung().kbps <= 400);
    }
};

QTEST_GUILESS_MAIN(TestCongestion)
#include "test_congestion.moc"
