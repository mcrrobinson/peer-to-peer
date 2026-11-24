// Offline Opus loss-protection measurements: encode a synthetic speech-like
// signal, drop packets with a seeded loss pattern, decode the way the
// playout path does (DRED -> LBRR -> PLC from the next received packet) and
// score the reconstruction against the input. Deterministic (seeded signal
// and loss; libopus is deterministic for a given build).
//
// Metrics: segmental SNR (all speech frames, and the frames a loss touched),
// the share of packets coded fullband / wideband-or-less, and the share
// carrying LBRR. Segmental SNR is a waveform measure: fair to LBRR (SILK
// waveform coding) and PLC, but it under-rates DRED and neural PLC, which
// rebuild the spectrum without the original phase, and it can't see audio
// bandwidth (the test signal has little energy above 4 kHz) - hence the
// bandwidth shares.
//
// The adaptive runs close the loop the way the app does: the loss hint
// follows a loss estimate built like the congestion controller's (250 ms
// windows, fast attack, slow decay) that lags the actual loss by a feedback
// delay.
//
// Set P2P_OPUS_REPORT=1 for the full parameter sweeps (slow, report only).
#include "audio/audio_rate.h"
#include "audio/opus_codec.h"

#include <QTest>

#include <opus.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <random>
#include <vector>

using p2p::audio::LossHintController;
using p2p::audio::LossProtection;
using p2p::audio::OpusDecoderWrapper;
using p2p::audio::OpusEncoderWrapper;

namespace {
constexpr int kRate = 48000;
constexpr int kFrame = 480;

// Two-pole resonator.
struct Resonator {
    double a1 = 0, a2 = 0, g = 0, y1 = 0, y2 = 0;
    void set(double f, double bw)
    {
        const double r = std::exp(-std::numbers::pi * bw / kRate);
        a1 = 2 * r * std::cos(2 * std::numbers::pi * f / kRate);
        a2 = -r * r;
        g = 1 - r;
    }
    double run(double x)
    {
        const double y = g * x + a1 * y1 + a2 * y2;
        y2 = y1;
        y1 = y;
        return y;
    }
};

// Syllables of ~150-250 ms: mostly voiced (gliding pitch through three
// formants), some fricative noise, some pauses.
std::vector<int16_t> speechLike(double seconds, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> u(0, 1);
    std::normal_distribution<double> noise(0, 1);
    const size_t total = size_t(seconds * kRate);
    std::vector<double> x;
    x.reserve(total);
    Resonator f1, f2, f3;
    double phase = 0;
    while (x.size() < total) {
        const int len = int((0.15 + 0.1 * u(rng)) * kRate);
        const double kind = u(rng);
        const double f0a = 100 + 120 * u(rng), f0b = 100 + 120 * u(rng);
        f1.set(300 + 500 * u(rng), 90);
        f2.set(900 + 1300 * u(rng), 110);
        f3.set(2500 + 600 * u(rng), 150);
        for (int i = 0; i < len && x.size() < total; ++i) {
            const double t = double(i) / len;
            const double env = std::sin(std::numbers::pi * t);
            double s = 0;
            if (kind < 0.7) {
                const double f0 = f0a + (f0b - f0a) * t;
                phase += f0 / kRate;
                double exc = 0;
                if (phase >= 1) {
                    phase -= 1;
                    exc = 1;
                }
                exc += 0.02 * noise(rng);
                s = (f1.run(exc) * 3 + f2.run(exc) * 2 + f3.run(exc)) * 40;
            } else if (kind < 0.85) {
                s = 0.08 * (noise(rng) - 0.9 * (x.empty() ? 0 : x.back() / 30000));
            }
            x.push_back(s * env);
        }
    }
    double peak = 1e-9;
    for (double v : x) peak = std::max(peak, std::abs(v));
    std::vector<int16_t> out(total);
    for (size_t i = 0; i < total; ++i) out[i] = int16_t(std::lround(x[i] / peak * 16000));
    return out;
}

// Gilbert-Elliott loss pattern with average |loss| and mean burst |burst|.
std::vector<bool> lossPattern(int frames, double loss, double burst, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> u(0, 1);
    const double pBadToGood = 1.0 / burst;
    const double pGoodToBad = loss * pBadToGood / std::max(1e-9, 1 - loss);
    std::vector<bool> lost(static_cast<size_t>(frames));
    bool bad = false;
    for (int i = 0; i < frames; ++i) {
        bad = bad ? u(rng) >= pBadToGood : u(rng) < pGoodToBad;
        lost[size_t(i)] = bad && i > 20 && i < frames - 2; // keep the edges for alignment
    }
    return lost;
}

struct Result {
    double segSnr = 0;     // all speech frames
    double segSnrLost = 0; // speech frames a loss touched
    double kbps = 0;       // Opus payload
    int lost = 0, dred = 0, fec = 0, plc = 0;
    // Packet shares over the second half of the run (after the start-up hint).
    double fullband = 0;   // coded fullband (20 kHz)
    double wideband = 0;   // coded at 8 kHz or less
    double lbrr = 0;       // carrying an LBRR copy of the previous frame
    double meanHint = 0;
    int finalHint = 0;
};

double frameSnr(const int16_t* ref, const int16_t* out, int n)
{
    double s = 0, e = 0;
    for (int i = 0; i < n; ++i) {
        s += double(ref[i]) * ref[i];
        const double d = double(ref[i]) - out[i];
        e += d * d;
    }
    return std::clamp(10 * std::log10((s + 1) / (e + 1)), -10.0, 35.0);
}

// The congestion controller's loss estimate as the sender sees it: 250 ms
// windows, max(new, 0.8 old + 0.2 new), each window known |lagFrames| after
// it ends.
class LaggedLossEstimate {
public:
    explicit LaggedLossEstimate(const std::vector<bool>& lost, int lagFrames = 5) : lost_(lost), lag_(lagFrames) {}
    double at(int frame)
    {
        while ((window_ + 1) * kWindow + lag_ <= frame) {
            int n = 0;
            for (int i = window_ * kWindow; i < (window_ + 1) * kWindow; ++i) n += lost_[size_t(i)];
            const double w = double(n) / kWindow;
            rate_ = w > rate_ ? w : 0.8 * rate_ + 0.2 * w;
            ++window_;
        }
        return rate_;
    }

private:
    static constexpr int kWindow = 25;
    const std::vector<bool>& lost_;
    int lag_ = 0, window_ = 0;
    double rate_ = 0;
};

// |adaptive|: drive the hint from the lagged loss estimate (as AudioPipeline
// does every 100 ms, LBRR only), cfg.expectedLossPct as the lossy minimum;
// otherwise the hint stays at cfg.expectedLossPct (the old behaviour).
Result run(const std::vector<int16_t>& pcm, const std::vector<bool>& lost, OpusEncoderWrapper::Config cfg,
           bool adaptive)
{
    cfg.sampleRate = kRate;
    cfg.channels = 1;
    OpusEncoderWrapper enc;
    OpusDecoderWrapper dec;
    if (!enc.init(cfg) || !dec.init(kRate, 1)) return {};
    LossHintController::Config hc;
    hc.lossyPct = cfg.expectedLossPct;
    LossHintController hint(hc);
    LaggedLossEstimate estimate(lost);
    const int frames = int(pcm.size()) / kFrame;
    Result r;
    std::vector<std::vector<uint8_t>> pkts(static_cast<size_t>(frames));
    size_t bytes = 0;
    int counted = 0;
    double hintSum = 0;
    for (int i = 0; i < frames; ++i) {
        int pct = cfg.expectedLossPct;
        if (adaptive) {
            if (i % 10 == 0 && hint.update(estimate.at(i), int64_t(i) * 10'000)) enc.setExpectedLoss(hint.hint());
            pct = hint.hint();
        }
        hintSum += pct;
        uint8_t buf[1500];
        const int n = enc.encode(pcm.data() + size_t(i) * kFrame, kFrame, buf, sizeof buf);
        pkts[size_t(i)].assign(buf, buf + std::max(n, 0));
        bytes += size_t(std::max(n, 0));
        if (n > 0 && i >= frames / 2) {
            const int bw = opus_packet_get_bandwidth(buf);
            r.fullband += bw == OPUS_BANDWIDTH_FULLBAND;
            r.wideband += bw <= OPUS_BANDWIDTH_WIDEBAND;
            r.lbrr += opus_packet_has_lbrr(buf, n) == 1;
            ++counted;
        }
    }
    r.fullband /= std::max(1, counted);
    r.wideband /= std::max(1, counted);
    r.lbrr /= std::max(1, counted);
    r.meanHint = hintSum / frames;
    r.finalHint = adaptive ? hint.hint() : cfg.expectedLossPct;

    std::vector<int16_t> out(size_t(frames) * kFrame);
    for (int i = 0; i < frames; ++i) {
        int16_t* o = out.data() + size_t(i) * kFrame;
        if (!lost[size_t(i)]) {
            dec.decode(pkts[size_t(i)].data(), int(pkts[size_t(i)].size()), o, kFrame);
            continue;
        }
        ++r.lost;
        int j = i + 1;
        while (j < frames && lost[size_t(j)]) ++j;
        OpusDecoderWrapper::Method m = OpusDecoderWrapper::Method::Plc;
        if (j < frames)
            dec.conceal(pkts[size_t(j)].data(), int(pkts[size_t(j)].size()), j - i, o, kFrame, &m);
        else
            dec.plc(o, kFrame);
        (m == OpusDecoderWrapper::Method::Dred ? r.dred : m == OpusDecoderWrapper::Method::Fec ? r.fec : r.plc)++;
    }

    // Output lags the input by the encoder lookahead.
    const int delay = enc.lookaheadSamples();
    double sum = 0, sumLost = 0;
    int nSpeech = 0, nLost = 0;
    for (int i = 0; i + 1 < frames; ++i) {
        const int16_t* ref = pcm.data() + size_t(i) * kFrame;
        double energy = 0;
        for (int k = 0; k < kFrame; ++k) energy += double(ref[k]) * ref[k];
        if (energy / kFrame < 300.0 * 300.0) continue; // skip pauses (~-40 dBFS)
        const double snr = frameSnr(ref, out.data() + size_t(i) * kFrame + delay, kFrame);
        sum += snr;
        ++nSpeech;
        // With the lookahead shift, a lost packet's samples land in input frames i-1 and i.
        if (lost[size_t(i)] || lost[size_t(i) + 1]) {
            sumLost += snr;
            ++nLost;
        }
    }
    r.segSnr = nSpeech ? sum / nSpeech : 0;
    r.segSnrLost = nLost ? sumLost / nLost : 0;
    r.kbps = double(bytes) * 8 / (double(frames) / 100) / 1000;
    return r;
}

OpusEncoderWrapper::Config opusConfig(int bitrate, int hintPct, LossProtection p = LossProtection::Lbrr)
{
    OpusEncoderWrapper::Config c;
    c.bitrate = bitrate;
    c.expectedLossPct = hintPct;
    c.protection = p;
    return c;
}

void print(const char* label, const Result& r)
{
    std::printf("  %-26s segSNR %5.2f dB  lost-frames %5.2f dB  %4.1f kbps  FB %3.0f%%  <=WB %3.0f%%  LBRR %3.0f%%  "
                "hint %4.1f%%  lost %d (dred %d fec %d plc %d)\n",
                label, r.segSnr, r.segSnrLost, r.kbps, r.fullband * 100, r.wideband * 100, r.lbrr * 100, r.meanHint,
                r.lost, r.dred, r.fec, r.plc);
    std::fflush(stdout);
}

// Mean over |seeds| signals and loss patterns.
Result average(double seconds, double loss, double burst, const OpusEncoderWrapper::Config& cfg, bool adaptive,
               int seeds = 2)
{
    Result acc;
    for (int s = 0; s < seeds; ++s) {
        const auto pcm = speechLike(seconds, 100 + uint32_t(s));
        const auto lost = lossPattern(int(pcm.size()) / kFrame, loss, burst, 200 + uint32_t(s));
        const Result r = run(pcm, lost, cfg, adaptive);
        acc.segSnr += r.segSnr / seeds;
        acc.segSnrLost += r.segSnrLost / seeds;
        acc.kbps += r.kbps / seeds;
        acc.fullband += r.fullband / seeds;
        acc.wideband += r.wideband / seeds;
        acc.lbrr += r.lbrr / seeds;
        acc.meanHint += r.meanHint / seeds;
        acc.finalHint = std::max(acc.finalHint, r.finalHint);
        acc.lost += r.lost;
        acc.dred += r.dred;
        acc.fec += r.fec;
        acc.plc += r.plc;
    }
    return acc;
}

bool reportMode() { return std::getenv("P2P_OPUS_REPORT") != nullptr; }
} // namespace

class TestOpusLoss : public QObject {
    Q_OBJECT
private slots:
    // The old fixed 10% hint narrows the audio to wideband once the bitrate
    // drops to 24 kbps (libopus trades bandwidth for LBRR above a 5% hint),
    // even on a clean link. The adaptive hint settles at 2% and stays fullband.
    void cleanLinkStaysFullbandAtReducedBitrate()
    {
        const auto cfg = opusConfig(24'000, 10);
        const Result fixed = average(12, 0.0, 1, cfg, false);
        const Result adaptive = average(12, 0.0, 1, cfg, true);
        print("24 kbps clean, fixed 10%", fixed);
        print("24 kbps clean, adaptive", adaptive);
        QCOMPARE(adaptive.finalHint, 2);
        QVERIFY(fixed.fullband < 0.1);
        QVERIFY(adaptive.fullband > 0.7);
        QVERIFY(adaptive.segSnr > fixed.segSnr - 0.3);
    }

    // Where 10% already had LBRR and fullband, 2% keeps both, so the first
    // losses after a quiet spell are covered while the hint catches up.
    // (4-5% would lose LBRR at 32 kbps.)
    void cleanLinkKeepsLbrrWhereItWasFree()
    {
        for (int kbps : {32, 40, 48}) {
            const auto cfg = opusConfig(kbps * 1000, 10);
            const Result fixed = average(12, 0.0, 1, cfg, false, 1);
            const Result adaptive = average(12, 0.0, 1, cfg, true, 1);
            char la[64], lb[64];
            std::snprintf(la, sizeof la, "%d kbps clean, fixed 10%%", kbps);
            std::snprintf(lb, sizeof lb, "%d kbps clean, adaptive", kbps);
            print(la, fixed);
            print(lb, adaptive);
            QCOMPARE(adaptive.finalHint, 2);
            QVERIFY(fixed.lbrr > 0.5);
            QVERIFY(adaptive.lbrr >= fixed.lbrr - 0.02);
            QVERIFY(adaptive.fullband >= fixed.fullband - 0.02);
        }
    }

    // Moderate loss: the hint stays at (at least) the old 10%, so nothing
    // changes where LBRR already worked.
    void moderateLossKeepsTheOldProtection()
    {
        for (int kbps : {24, 32, 48}) {
            const auto cfg = opusConfig(kbps * 1000, 10);
            const Result fixed = average(10, 0.05, 1, cfg, false);
            const Result adaptive = average(10, 0.05, 1, cfg, true);
            char la[64], lb[64];
            std::snprintf(la, sizeof la, "%d kbps 5%% loss, fixed 10%%", kbps);
            std::snprintf(lb, sizeof lb, "%d kbps 5%% loss, adaptive", kbps);
            print(la, fixed);
            print(lb, adaptive);
            QVERIFY(adaptive.lbrr >= fixed.lbrr - 0.02);
            QVERIFY(adaptive.segSnrLost > fixed.segSnrLost - 0.2);
        }
    }

    // Heavy random loss: the hint follows the loss up (to ~20-25%), which
    // strengthens LBRR and the SILK long-term-prediction reset.
    void heavyLossRaisesProtection()
    {
        for (int kbps : {48, 16}) {
            const auto cfg = opusConfig(kbps * 1000, 10);
            const Result fixed = average(10, 0.2, 1, cfg, false);
            const Result adaptive = average(10, 0.2, 1, cfg, true);
            char a[64], b[64];
            std::snprintf(a, sizeof a, "%d kbps 20%% loss, fixed 10%%", kbps);
            std::snprintf(b, sizeof b, "%d kbps 20%% loss, adaptive", kbps);
            print(a, fixed);
            print(b, adaptive);
            QVERIFY(adaptive.meanHint > 15);
            QVERIFY(adaptive.segSnrLost > fixed.segSnrLost);
            QVERIFY(adaptive.segSnr > fixed.segSnr);
        }
    }

    // A burst conceals each frame from the same next packet: one DRED parse
    // per burst instead of one per frame. (CPU: the parse is ~25 us against
    // ~250 us of DRED synthesis per frame on an M3, so this saves ~7%.)
    void dredBurstParsesOnce()
    {
        if (p2p::audio::dredRevision() == 0) QSKIP("libopus without DRED");
        const auto pcm = speechLike(4, 7);
        OpusEncoderWrapper enc;
        auto c = opusConfig(48'000, 10, LossProtection::Dred);
        c.sampleRate = kRate;
        c.channels = 1;
        QVERIFY(enc.init(c));
        std::vector<std::vector<uint8_t>> pkts;
        for (size_t i = 0; i + kFrame <= pcm.size(); i += kFrame) {
            uint8_t buf[1500];
            const int n = enc.encode(pcm.data() + i, kFrame, buf, sizeof buf);
            QVERIFY(n > 0);
            pkts.emplace_back(buf, buf + n);
        }
        OpusDecoderWrapper dec;
        QVERIFY(dec.init(kRate, 1));
        int16_t out[kFrame];
        using clock = std::chrono::steady_clock;
        double us = 0;
        int bursts = 0, dred = 0;
        for (size_t i = 10; i + 5 < pkts.size(); i += 5) {
            dec.decode(pkts[i].data(), int(pkts[i].size()), out, kFrame);
            const auto& next = pkts[i + 5];
            const auto t0 = clock::now();
            for (int d = 4; d >= 1; --d) {
                OpusDecoderWrapper::Method m{};
                dec.conceal(next.data(), int(next.size()), d, out, kFrame, &m);
                dred += m == OpusDecoderWrapper::Method::Dred;
            }
            us += std::chrono::duration<double, std::micro>(clock::now() - t0).count();
            ++bursts;
        }
        std::printf("4-frame burst conceal: %.0f us per burst, %llu DRED parses for %d bursts, %d of %d frames via DRED\n",
                    us / bursts, (unsigned long long)dec.dredParses(), bursts, dred, bursts * 4);
        QCOMPARE(dec.dredParses(), uint64_t(bursts));
        QCOMPARE(dred, bursts * 4);
    }

    void reportSweeps()
    {
        if (!reportMode()) QSKIP("set P2P_OPUS_REPORT=1");
        // Clean link: what each fixed hint costs/keeps per rate step.
        std::printf("clean link, LBRR share / fullband share by hint:\n");
        for (auto p : {LossProtection::Lbrr, LossProtection::Dred}) {
            for (int kbps : {12, 16, 20, 24, 32, 40, 48}) {
                std::printf("  %s %2d kbps:", p == LossProtection::Lbrr ? "LBRR" : "DRED", kbps);
                for (int plp : {1, 2, 3, 4, 5, 6, 8, 10}) {
                    // DRED: share of 5% bursty losses recovered by DRED instead of the LBRR share.
                    const bool dred = p == LossProtection::Dred;
                    const Result r = average(6, dred ? 0.05 : 0.0, dred ? 3 : 1, opusConfig(kbps * 1000, plp, p), false, 1);
                    std::printf("  %d%%: %3.0f/%3.0f", plp, (dred ? double(r.dred) / std::max(1, r.lost) : r.lbrr) * 100,
                                r.fullband * 100);
                }
                std::printf("\n");
                std::fflush(stdout);
            }
        }
        for (int kbps : {16, 24, 32, 48}) {
            for (double loss : {0.0, 0.05, 0.2}) {
                std::printf("LBRR %d kbps, random loss %.0f%%:\n", kbps, loss * 100);
                for (int plp : {0, 2, 5, 10, 25}) {
                    char label[64];
                    std::snprintf(label, sizeof label, "fixed hint %d%%", plp);
                    print(label, average(10, loss, 1, opusConfig(kbps * 1000, plp), false));
                }
                print("adaptive", average(10, loss, 1, opusConfig(kbps * 1000, 10), true));
            }
        }
        if (p2p::audio::dredRevision() == 0) return;
        for (double loss : {0.0, 0.05, 0.2}) {
            std::printf("DRED 48 kbps, loss %.0f%% mean burst 3:\n", loss * 100);
            for (int plp : {3, 5, 10, 20}) {
                char label[64];
                std::snprintf(label, sizeof label, "fixed hint %d%%", plp);
                print(label, average(10, loss, 3, opusConfig(48'000, plp, LossProtection::Dred), false));
            }
            auto rld = opusConfig(48'000, 10, LossProtection::Dred);
            rld.restrictedLowDelay = true;
            print("restricted-lowdelay, 10%", average(10, loss, 3, rld, false));
        }
    }
};

QTEST_GUILESS_MAIN(TestOpusLoss)
#include "test_opus_loss.moc"
