#pragma once

#include <memory>

namespace p2p::video {

// macOS: NV12 (420v / 420f) CVPixelBuffer -> NV12 CVPixelBuffer of another
// size on the GPU (Metal compute on the IOSurfaces, no CPU copy). Separable
// two-pass Lanczos, widened by the scale when shrinking (no aliasing),
// samples placed on the right grid: luma centred, chroma at the MPEG-2 /
// HEVC default siting (horizontally on the even luma column, vertically
// centred). Replaces VTPixelTransferSession, which samples each plane on a
// corner-aligned grid (picture shifted up-left by (s - 1) / 2 source pixels,
// chroma vertically by s - 1, so misregistered) and blurs and aliases below
// 1/2 (tests/test_gpu_scaler.cpp). One thread at a time per scaler.
class MetalNv12Scaler {
public:
    enum class Filter { Lanczos2, Lanczos3 };
    explicit MetalNv12Scaler(Filter f = Filter::Lanczos2);
    ~MetalNv12Scaler();
    MetalNv12Scaler(const MetalNv12Scaler&) = delete;
    MetalNv12Scaler& operator=(const MetalNv12Scaler&) = delete;

    // Scales |src| into the whole of |dst| (CVPixelBufferRefs, IOSurface-
    // backed, both the same 8-bit bi-planar 4:2:0 format) and waits for the
    // GPU. False if Metal is missing or the buffers don't fit that: the
    // caller then scales another way.
    bool scale(void* src, void* dst);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace p2p::video
