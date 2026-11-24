#pragma once

// The window-FEC decoder as it was before the incremental solver: a dense
// Gaussian elimination over every pending parity equation on each packet.
// Kept only as the tests' reference (what it rebuilds) and benchmark
// baseline. Must stay wire-compatible with WindowFecEncoder.

#include "net/fec.h"
#include "video/video_packetizer.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

namespace p2p::video::reference {

namespace detail {
using net::fec::gfInv;
using net::fec::gfMul;
using net::fec::gfMulAdd;

inline constexpr size_t kLenPrefix = 2;
inline constexpr int kMaxWindow = 16;
inline constexpr int32_t kKeepPacketsFrames = 32;
inline constexpr int32_t kKeepEqFrames = 16;

inline void putU16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline uint16_t getU16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t getU32(const uint8_t* p) { return uint32_t(getU16(p)) << 16 | getU16(p + 2); }
inline uint64_t key(uint32_t frame, uint16_t index) { return uint64_t(frame) << 16 | index; }
inline uint32_t keyFrame(uint64_t k) { return uint32_t(k >> 16); }

inline uint8_t coefficient(uint32_t seed, uint32_t frame, uint16_t index)
{
    uint64_t z = (uint64_t(seed) << 32 | frame) * 0x9e3779b97f4a7c15ull + index + 1;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    z ^= z >> 31;
    return uint8_t(1 + z % 255);
}

inline std::vector<uint8_t> symbol(const uint8_t* packet, size_t len)
{
    std::vector<uint8_t> s(kLenPrefix + len);
    putU16(s.data(), uint16_t(len));
    std::memcpy(s.data() + kLenPrefix, packet, len);
    return s;
}

inline void addScaled(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src, uint8_t c)
{
    if (dst.size() < src.size()) dst.resize(src.size(), 0);
    gfMulAdd(dst.data(), src.data(), c, src.size());
}
} // namespace detail

class ReferenceWindowFecDecoder {
public:
    std::vector<std::vector<uint8_t>> onData(const uint8_t* payload, size_t len);
    std::vector<std::vector<uint8_t>> onParity(const uint8_t* payload, size_t len);
    uint64_t recovered() const { return recovered_; }

private:
    struct Eq {
        uint32_t newest = 0;
        std::map<uint64_t, uint8_t> unknown;
        std::vector<uint8_t> rhs;
    };
    void learn(uint64_t key, std::vector<uint8_t> symbol);
    void solve(std::vector<std::vector<uint8_t>>& out);
    void prune(uint32_t newest);

    std::map<uint64_t, std::vector<uint8_t>> known_;
    std::vector<Eq> eqs_;
    bool haveNewest_ = false;
    uint32_t newest_ = 0;
    uint64_t recovered_ = 0;
};

inline void ReferenceWindowFecDecoder::prune(uint32_t newest)
{
    using namespace detail;
    if (!haveNewest_ || int32_t(newest - newest_) > 0) {
        newest_ = newest;
        haveNewest_ = true;
    }
    for (auto it = known_.begin(); it != known_.end();)
        it = int32_t(newest_ - keyFrame(it->first)) > kKeepPacketsFrames ? known_.erase(it) : std::next(it);
    eqs_.erase(std::remove_if(eqs_.begin(), eqs_.end(),
                              [&](const Eq& e) { return e.unknown.empty() || int32_t(newest_ - e.newest) > kKeepEqFrames; }),
               eqs_.end());
}

inline void ReferenceWindowFecDecoder::learn(uint64_t k, std::vector<uint8_t> sym)
{
    using namespace detail;
    auto [it, fresh] = known_.emplace(k, std::move(sym));
    if (!fresh) return;
    for (Eq& e : eqs_) {
        auto u = e.unknown.find(k);
        if (u == e.unknown.end()) continue;
        addScaled(e.rhs, it->second, u->second);
        e.unknown.erase(u);
    }
}

inline std::vector<std::vector<uint8_t>> ReferenceWindowFecDecoder::onData(const uint8_t* payload, size_t len)
{
    using namespace detail;
    std::vector<std::vector<uint8_t>> out;
    auto h = FragmentHeader::read(payload, len);
    if (!h || (h->flags & FragmentHeader::kWindowParity) || h->isParity()) return out;
    std::vector<uint8_t> sym = symbol(payload, len);
    sym[kLenPrefix + 16] &= uint8_t(~FragmentHeader::kRetransmit);
    const uint64_t k = key(h->frameId, h->index);
    if (known_.count(k)) return out;
    bool touches = false;
    for (const Eq& e : eqs_) touches |= e.unknown.count(k) != 0;
    learn(k, std::move(sym));
    if (touches) solve(out);
    prune(h->frameId);
    return out;
}

inline std::vector<std::vector<uint8_t>> ReferenceWindowFecDecoder::onParity(const uint8_t* payload, size_t len)
{
    using namespace detail;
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

    Eq e;
    e.newest = h->frameId;
    e.rhs.assign(payload + off, payload + off + symLen);
    for (size_t f = 0; f < nf; ++f) {
        const uint32_t frame = h->frameId - uint32_t(nf - 1 - f);
        for (uint16_t i = 0; i < counts[f]; ++i) {
            const uint64_t k = key(frame, i);
            const uint8_t c = coefficient(seed, frame, i);
            if (auto it = known_.find(k); it != known_.end()) {
                if (it->second.size() > symLen) return out;
                addScaled(e.rhs, it->second, c);
            } else {
                e.unknown.emplace(k, c);
            }
        }
    }
    prune(h->frameId);
    if (e.unknown.empty()) return out;
    eqs_.push_back(std::move(e));
    solve(out);
    return out;
}

inline void ReferenceWindowFecDecoder::solve(std::vector<std::vector<uint8_t>>& out)
{
    using namespace detail;
    for (;;) {
        std::vector<uint64_t> cols;
        for (const Eq& e : eqs_)
            for (const auto& [k, c] : e.unknown) cols.push_back(k);
        std::sort(cols.begin(), cols.end());
        cols.erase(std::unique(cols.begin(), cols.end()), cols.end());
        const size_t rows = eqs_.size(), nc = cols.size();
        if (nc == 0 || rows == 0) return;

        std::vector<std::vector<uint8_t>> a(rows, std::vector<uint8_t>(nc, 0)), comb(rows, std::vector<uint8_t>(rows, 0));
        for (size_t r = 0; r < rows; ++r) {
            for (const auto& [k, c] : eqs_[r].unknown)
                a[r][size_t(std::lower_bound(cols.begin(), cols.end(), k) - cols.begin())] = c;
            comb[r][r] = 1;
        }
        size_t rank = 0;
        std::vector<size_t> pivotCol;
        for (size_t c = 0; c < nc && rank < rows; ++c) {
            size_t p = rank;
            while (p < rows && a[p][c] == 0) ++p;
            if (p == rows) continue;
            std::swap(a[p], a[rank]);
            std::swap(comb[p], comb[rank]);
            const uint8_t inv = gfInv(a[rank][c]);
            for (auto& x : a[rank]) x = gfMul(x, inv);
            for (auto& x : comb[rank]) x = gfMul(x, inv);
            for (size_t r = 0; r < rows; ++r) {
                if (r == rank || a[r][c] == 0) continue;
                const uint8_t f = a[r][c];
                for (size_t j = 0; j < nc; ++j) a[r][j] ^= gfMul(f, a[rank][j]);
                for (size_t j = 0; j < rows; ++j) comb[r][j] ^= gfMul(f, comb[rank][j]);
            }
            pivotCol.push_back(c);
            ++rank;
        }
        bool progress = false;
        for (size_t r = 0; r < rank; ++r) {
            const size_t nz = size_t(std::count_if(a[r].begin(), a[r].end(), [](uint8_t x) { return x != 0; }));
            if (nz != 1) continue;
            std::vector<uint8_t> sym;
            for (size_t j = 0; j < rows; ++j)
                if (comb[r][j]) addScaled(sym, eqs_[j].rhs, comb[r][j]);
            if (sym.size() < kLenPrefix) continue;
            const size_t plen = getU16(sym.data());
            if (plen == 0 || kLenPrefix + plen > sym.size()) continue;
            sym.resize(kLenPrefix + plen);
            out.emplace_back(sym.begin() + kLenPrefix, sym.end());
            ++recovered_;
            learn(cols[pivotCol[r]], std::move(sym));
            progress = true;
        }
        eqs_.erase(std::remove_if(eqs_.begin(), eqs_.end(), [](const Eq& e) { return e.unknown.empty(); }), eqs_.end());
        if (!progress) return;
    }
}

} // namespace p2p::video::reference
