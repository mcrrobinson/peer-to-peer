#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <vector>

namespace p2p::video {

// Recently sent video frames, for repair. Two triggers resend a data
// fragment:
//  * the receiver's NACK (it saw a hole, or a frame id it never got);
//  * sender-side loss repair: the transport's feedback shows one of our
//    packets missing (MediaTransport loss handler, see
//    CongestionController's repair verdict). That is quicker for whole
//    frames: the receiver only notices one once the next frame arrives,
//    while transport feedback sees the gap at the next packet of any stream
//    (audio every 10 ms).
// Fragments with per-frame Reed-Solomon parity are resent only once a
// block lost more than its parity can rebuild (parity losses count too).
// The two triggers don't double up: a NACK that arrives less than one RTT
// after the fragment was resent was sent before that resend could arrive;
// a lost packet only causes a resend if it was the fragment's newest copy.
//
// Not thread-safe; the owner serialises calls.
class SendHistory {
public:
    struct Config {
        int64_t keepUs = 1'000'000;
        size_t maxBytes = 32u << 20;
        int64_t maxResendAgeUs = 500'000; // receiver grace is <= 300 ms + RTT
        int maxRepairs = 3;               // sender-side resends of one fragment
    };
    struct Result {
        uint64_t sent = 0, missed = 0, deduped = 0;
    };
    // Sends one fragment again; false if there is no room for it now.
    using Resend = std::function<bool(const std::vector<uint8_t>& payload, uint64_t tag)>;

    SendHistory() : SendHistory(Config{}) {}
    explicit SendHistory(Config cfg) : cfg_(cfg) {}

    // The transport tag of a fragment's packets (never 0).
    static uint64_t tag(uint32_t frameId, uint16_t index) { return 1ull << 63 | uint64_t(frameId) << 16 | index; }

    // |fragments|: the frame's data fragments (full payloads); |fecBlock| /
    // |fecParity| as in FragmentHeader (0 parity = none).
    void add(uint32_t frameId, int64_t sentUs, std::vector<std::vector<uint8_t>> fragments, int fecBlock = 0,
             int fecParity = 0);
    // Receiver NACK for one data fragment, or NackItem::kWholeFrame.
    Result onNack(uint32_t frameId, uint16_t index, int64_t nowUs, int64_t rttUs, const Resend& resend);
    // The transport lost the packet with |tag| that went out at |sentUs|.
    Result onLost(uint64_t tag, int64_t sentUs, int64_t nowUs, const Resend& resend);

private:
    struct Fragment {
        std::vector<uint8_t> payload;
        int64_t resentUs = 0; // last resend, 0 = never
        int repairs = 0;
        bool lost = false;    // first transmission lost (transport feedback)
    };
    struct Frame {
        uint32_t id = 0;
        int64_t sentUs = 0;
        size_t bytes = 0;
        int fecBlock = 0, fecParity = 0;
        std::vector<Fragment> fragments;
        std::vector<int> parityLost; // per FEC block
    };
    Frame* find(uint32_t id, int64_t nowUs);
    bool resendOne(Frame& f, size_t i, int64_t nowUs, bool repair, const Resend& resend, Result& r);
    void repairBlock(Frame& f, int block, int64_t nowUs, const Resend& resend, Result& r);

    Config cfg_;
    std::deque<Frame> frames_;
    size_t bytes_ = 0;
};

} // namespace p2p::video
