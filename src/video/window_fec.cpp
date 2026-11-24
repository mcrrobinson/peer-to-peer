#include "video/window_fec.h"

#include "net/fec.h"
#include "video/video_packetizer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

namespace p2p::video {

namespace {
using net::fec::gfInv;
using net::fec::gfMul;
using net::fec::gfMulAdd;

constexpr size_t kLenPrefix = 2;
constexpr int kMaxWindow = 16;
constexpr int32_t kKeepPacketsFrames = 32; // received packets kept, in frames
constexpr int32_t kKeepEqFrames = 16;      // parity kept, in frames (past any grace period)

void putU16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
void putU32(uint8_t* p, uint32_t v) { putU16(p, uint16_t(v >> 16)); putU16(p + 2, uint16_t(v)); }
uint16_t getU16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t getU32(const uint8_t* p) { return uint32_t(getU16(p)) << 16 | getU16(p + 2); }

uint64_t key(uint32_t frame, uint16_t index) { return uint64_t(frame) << 16 | index; }
uint32_t keyFrame(uint64_t k) { return uint32_t(k >> 16); }

uint8_t coefficient(uint32_t seed, uint32_t frame, uint16_t index)
{
    uint64_t z = (uint64_t(seed) << 32 | frame) * 0x9e3779b97f4a7c15ull + index + 1;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z ^= z >> 31;
    return uint8_t(1 + z % 255);
}

// [u16 length | packet]
std::vector<uint8_t> symbol(const uint8_t* packet, size_t len)
{
    std::vector<uint8_t> s(kLenPrefix + len);
    putU16(s.data(), uint16_t(len));
    std::memcpy(s.data() + kLenPrefix, packet, len);
    return s;
}

void addScaled(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src, uint8_t c)
{
    if (dst.size() < src.size()) dst.resize(src.size(), 0);
    gfMulAdd(dst.data(), src.data(), c, src.size());
}
} // namespace

// ------------------------------------------------------------ encoder

size_t WindowFecEncoder::overhead(int windowFrames)
{
    // Parity: header + descriptor + length prefix, around the packet.
    return FragmentHeader::kSize + 1 + 2 * size_t(windowFrames) + 4 + 2 + kLenPrefix;
}

void WindowFecEncoder::add(uint32_t frameId, const uint8_t* payload, size_t len)
{
    if (frames_.empty() || frames_.back().id != frameId) {
        if (!frames_.empty() && frames_.back().id + 1 != frameId) frames_.clear(); // not consecutive
        auto h = FragmentHeader::read(payload, len);
        frames_.push_back({frameId, h ? h->captureUs : 0, {}});
        while (int(frames_.size()) > std::min(window_, kMaxWindow)) frames_.pop_front();
    }
    frames_.back().packets.emplace_back(payload, payload + len);
}

std::vector<std::vector<uint8_t>> WindowFecEncoder::endFrame(uint32_t frameId, double rate, size_t maxPayload)
{
    std::vector<std::vector<uint8_t>> out;
    if (frames_.empty() || frames_.back().id != frameId) return out;
    if (rate <= 0) {
        credit_ = 0;
        return out;
    }
    size_t total = 0;
    for (const auto& f : frames_) total += f.packets.size();
    credit_ += rate * double(frames_.back().packets.size());
    int n = int(std::floor(credit_));
    credit_ -= n;
    n = std::min<int>(n, int(total));

    for (int j = 0; j < n; ++j) {
        // Cover as many of the newest frames as fit in one packet.
        size_t first = 0;
        size_t symLen = 0;
        for (;; ++first) {
            if (first == frames_.size()) return out;
            symLen = 0;
            for (size_t f = first; f < frames_.size(); ++f)
                for (const auto& p : frames_[f].packets) symLen = std::max(symLen, kLenPrefix + p.size());
            const size_t nf = frames_.size() - first;
            if (FragmentHeader::kSize + 1 + 2 * nf + 4 + 2 + symLen <= maxPayload) break;
        }
        const size_t nf = frames_.size() - first;
        const uint32_t seed = seed_ = seed_ * 1664525u + 1013904223u;
        std::vector<uint8_t> pkt(FragmentHeader::kSize + 1 + 2 * nf + 4 + 2 + symLen, 0);
        FragmentHeader h;
        h.frameId = frameId;
        h.index = 0;
        h.count = 1;
        h.flags = FragmentHeader::kWindowParity;
        h.captureUs = frames_.back().captureUs;
        h.encodeDelay10Us = uint16_t(std::clamp<int64_t>((frames_.back().captureUs - frames_[first].captureUs) / 10, 0, 0xffff));
        h.write(pkt.data());
        uint8_t* p = pkt.data() + FragmentHeader::kSize;
        *p++ = uint8_t(nf);
        for (size_t f = first; f < frames_.size(); ++f, p += 2) putU16(p, uint16_t(frames_[f].packets.size()));
        putU32(p, seed);
        putU16(p + 4, uint16_t(symLen));
        uint8_t* sym = p + 6;
        for (size_t f = first; f < frames_.size(); ++f)
            for (size_t i = 0; i < frames_[f].packets.size(); ++i) {
                const auto& src = frames_[f].packets[i];
                const uint8_t c = coefficient(seed, frames_[f].id, uint16_t(i));
                uint8_t len[2];
                putU16(len, uint16_t(src.size()));
                gfMulAdd(sym, len, c, kLenPrefix);
                gfMulAdd(sym + kLenPrefix, src.data(), c, src.size());
            }
        out.push_back(std::move(pkt));
    }
    return out;
}

// ------------------------------------------------------------ decoder

namespace {
using Coefs = std::vector<std::pair<uint64_t, uint8_t>>;

Coefs::iterator findCoef(Coefs& c, uint64_t k)
{
    return std::lower_bound(c.begin(), c.end(), k, [](const auto& e, uint64_t v) { return e.first < v; });
}

uint8_t coefOf(Coefs& c, uint64_t k)
{
    auto it = findCoef(c, k);
    return it != c.end() && it->first == k ? it->second : 0;
}

// dst += f * src
void axpy(Coefs& dst, const Coefs& src, uint8_t f)
{
    Coefs sum;
    sum.reserve(dst.size() + src.size());
    auto a = dst.cbegin();
    auto b = src.cbegin();
    while (a != dst.cend() || b != src.cend()) {
        if (b == src.cend() || (a != dst.cend() && a->first < b->first)) {
            sum.push_back(*a++);
        } else if (a == dst.cend() || b->first < a->first) {
            sum.emplace_back(b->first, gfMul(f, b->second));
            ++b;
        } else {
            if (const uint8_t x = a->second ^ gfMul(f, b->second)) sum.emplace_back(a->first, x);
            ++a;
            ++b;
        }
    }
    dst.swap(sum);
}
} // namespace

// Rows of parity too old to matter.
void WindowFecDecoder::advance(uint32_t newest)
{
    if (!haveNewest_ || int32_t(newest - newest_) > 0) {
        newest_ = newest;
        haveNewest_ = true;
    }
    // Dropping a row leaves the rest reduced: its pivot is in no other row.
    rows_.erase(std::remove_if(rows_.begin(), rows_.end(),
                               [&](const Row& r) { return int32_t(newest_ - r.newest) > kKeepEqFrames; }),
                rows_.end());
}

void WindowFecDecoder::prune(uint32_t newest)
{
    advance(newest);
    for (auto it = known_.begin(); it != known_.end();)
        it = int32_t(newest_ - keyFrame(it->first)) > kKeepPacketsFrames ? known_.erase(it) : std::next(it);
}

// Makes row |i| (reduced against every other pivot, not empty) a pivot
// row: scaled to 1 on its first packet, which is then cleared from the
// other rows.
void WindowFecDecoder::pivotOn(size_t i, std::vector<std::vector<uint8_t>>& out)
{
    Row& r = rows_[i];
    r.pivot = r.coef.front().first;
    if (const uint8_t c = r.coef.front().second; c != 1) {
        const uint8_t inv = gfInv(c);
        for (auto& [k, x] : r.coef) x = gfMul(x, inv);
        std::vector<uint8_t> scaled(r.rhs.size(), 0);
        gfMulAdd(scaled.data(), r.rhs.data(), inv, r.rhs.size());
        r.rhs.swap(scaled);
    }
    for (size_t j = 0; j < rows_.size(); ++j) {
        Row& q = rows_[j];
        if (j == i) continue;
        if (const uint8_t f = coefOf(q.coef, r.pivot)) {
            axpy(q.coef, r.coef, f);
            addScaled(q.rhs, r.rhs, f);
            if (int32_t(r.newest - q.newest) > 0) q.newest = r.newest;
        }
    }
    takeSolved(out);
}

// Rows down to their pivot are rebuilt packets.
void WindowFecDecoder::takeSolved(std::vector<std::vector<uint8_t>>& out)
{
    for (size_t i = 0; i < rows_.size();) {
        if (rows_[i].coef.size() != 1) {
            ++i;
            continue;
        }
        std::vector<uint8_t> sym = std::move(rows_[i].rhs);
        const uint64_t k = rows_[i].pivot;
        rows_.erase(rows_.begin() + std::ptrdiff_t(i));
        if (sym.size() < kLenPrefix) continue;
        const size_t plen = getU16(sym.data());
        if (plen == 0 || kLenPrefix + plen > sym.size()) continue; // not a packet: give up on it
        sym.resize(kLenPrefix + plen);
        out.emplace_back(sym.begin() + kLenPrefix, sym.end());
        ++recovered_;
        known_.emplace(k, std::move(sym)); // a pivot: in no other row
    }
}

void WindowFecDecoder::learn(uint64_t k, std::vector<uint8_t> sym, std::vector<std::vector<uint8_t>>& out)
{
    auto [it, fresh] = known_.emplace(k, std::move(sym));
    if (!fresh) return;
    std::optional<size_t> lostPivot;
    for (size_t j = 0; j < rows_.size(); ++j) {
        Row& r = rows_[j];
        auto c = findCoef(r.coef, k);
        if (c == r.coef.end() || c->first != k) continue;
        addScaled(r.rhs, it->second, c->second);
        r.coef.erase(c);
        if (r.pivot == k) lostPivot = j; // then in no other row
    }
    if (lostPivot) {
        // What is left of that row is non-pivot packets: pick a new pivot.
        if (!rows_[*lostPivot].coef.empty()) return pivotOn(*lostPivot, out);
        rows_.erase(rows_.begin() + std::ptrdiff_t(*lostPivot));
    }
    takeSolved(out);
}

std::vector<std::vector<uint8_t>> WindowFecDecoder::onData(const uint8_t* payload, size_t len)
{
    std::vector<std::vector<uint8_t>> out;
    auto h = FragmentHeader::read(payload, len);
    if (!h || (h->flags & FragmentHeader::kWindowParity) || h->isParity()) return out;
    // Exactly as first sent (a resend sets kRetransmit).
    std::vector<uint8_t> sym = symbol(payload, len);
    sym[kLenPrefix + 16] &= uint8_t(~FragmentHeader::kRetransmit);
    learn(key(h->frameId, h->index), std::move(sym), out);
    prune(h->frameId);
    return out;
}

std::vector<std::vector<uint8_t>> WindowFecDecoder::onParity(const uint8_t* payload, size_t len)
{
    std::vector<std::vector<uint8_t>> out;
    auto h = FragmentHeader::read(payload, len);
    if (!h || !(h->flags & FragmentHeader::kWindowParity)) return out;
    size_t off = FragmentHeader::kSize;
    if (len < off + 1) return out;
    const size_t nf = payload[off++];
    if (nf == 0 || nf > size_t(kMaxWindow) || len < off + 2 * nf + 6) return out;
    std::vector<uint16_t> counts(nf);
    for (size_t f = 0; f < nf; ++f, off += 2) counts[f] = getU16(payload + off);
    const uint32_t seed = getU32(payload + off);
    const size_t symLen = getU16(payload + off + 4);
    off += 6;
    if (symLen < kLenPrefix || len < off + symLen) return out;

    spanUs_ = int64_t(h->encodeDelay10Us) * 10;
    Row e;
    e.newest = h->frameId;
    std::vector<std::pair<const std::vector<uint8_t>*, uint8_t>> knownIn;
    for (size_t f = 0; f < nf; ++f) {
        const uint32_t frame = h->frameId - uint32_t(nf - 1 - f);
        for (uint16_t i = 0; i < counts[f]; ++i) {
            const uint64_t k = key(frame, i);
            const uint8_t c = coefficient(seed, frame, i);
            if (auto it = known_.find(k); it != known_.end()) {
                if (it->second.size() > symLen) return out; // inconsistent with what we have
                knownIn.emplace_back(&it->second, c);
            } else {
                e.coef.emplace_back(k, c);
            }
        }
    }
    if (e.coef.empty()) {
        prune(h->frameId);
        return out;
    }
    advance(h->frameId);
    std::sort(e.coef.begin(), e.coef.end()); // distinct keys
    // Reduced against the pivots on the coefficients first: the symbol
    // work (a pass over every packet covered) only for a new pivot.
    std::vector<std::pair<size_t, uint8_t>> steps;
    for (size_t j = 0; j < rows_.size(); ++j)
        if (const uint8_t f = coefOf(e.coef, rows_[j].pivot)) {
            axpy(e.coef, rows_[j].coef, f); // brings in no other pivot
            steps.emplace_back(j, f);
        }
    if (e.coef.empty()) {
        // A combination of the rows we have: keep what it says as long as
        // it would have been kept, in the rows it is made of.
        for (const auto& [j, f] : steps)
            if (int32_t(e.newest - rows_[j].newest) > 0) rows_[j].newest = e.newest;
        prune(h->frameId);
        return out;
    }
    e.rhs.assign(payload + off, payload + off + symLen);
    for (const auto& [sym, c] : knownIn) gfMulAdd(e.rhs.data(), sym->data(), c, sym->size());
    for (const auto& [j, f] : steps) addScaled(e.rhs, rows_[j].rhs, f);
    prune(h->frameId);
    rows_.push_back(std::move(e));
    pivotOn(rows_.size() - 1, out);
    return out;
}

} // namespace p2p::video
