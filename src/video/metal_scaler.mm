#include "video/metal_scaler.h"

#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

#include <QLoggingCategory>

#include <algorithm>
#include <cmath>
#include <vector>

Q_LOGGING_CATEGORY(lcMetalScaler, "p2p.video.metalscaler", QtInfoMsg)

namespace p2p::video {

namespace {

// Pass 1 resamples rows (src -> tmp: dst width x src height), pass 2
// columns (tmp -> dst). Per output index: the first source index and |taps|
// weights (normalised; indices past |last| repeat the edge). A threadgroup
// does kGroup consecutive outputs of one row (column): it reads the source
// span they need once into threadgroup memory, then each thread sums its
// taps from there (reading every tap from the texture was ~2x slower). Only
// the picture (|size| of the output, |last| of the input) is touched:
// surfaces may be padded.
constexpr int kGroup = 128;
constexpr int kTile = 2048; // source samples per group, at most
const char* kShader = R"(
#include <metal_stdlib>
using namespace metal;

constant uint kGroup = 128;

template <bool Rows>
void pass(texture2d<float, access::read> src, texture2d<float, access::write> dst, device const int* first,
          device const float* weight, int taps, int last, uint2 size, uint lid, uint2 tg, threadgroup float2* tile)
{
    const uint along = Rows ? size.x : size.y;
    const uint o0 = tg.x * kGroup, line = tg.y;
    const int base = first[o0];
    const int span = first[min(o0 + kGroup - 1, along - 1)] + taps - base;
    for (int i = int(lid); i < span; i += int(kGroup)) {
        const uint j = uint(clamp(base + i, 0, last));
        tile[i] = src.read(Rows ? uint2(j, line) : uint2(line, j)).xy;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint o = o0 + lid;
    if (o >= along) return;
    threadgroup const float2* t = tile + (first[o] - base);
    device const float* w = weight + o * uint(taps);
    float2 acc = 0;
    for (int k = 0; k < taps; ++k) acc += w[k] * t[k];
    dst.write(float4(acc, 0, 1), Rows ? uint2(o, line) : uint2(line, o));
}

kernel void rows(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                 device const int* first [[buffer(0)]], device const float* weight [[buffer(1)]],
                 constant int& taps [[buffer(2)]], constant int& last [[buffer(3)]], constant uint2& size [[buffer(4)]],
                 uint lid [[thread_index_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]])
{
    threadgroup float2 tile[2048];
    pass<true>(src, dst, first, weight, taps, last, size, lid, tg, tile);
}

kernel void cols(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                 device const int* first [[buffer(0)]], device const float* weight [[buffer(1)]],
                 constant int& taps [[buffer(2)]], constant int& last [[buffer(3)]], constant uint2& size [[buffer(4)]],
                 uint lid [[thread_index_in_threadgroup]], uint2 tg [[threadgroup_position_in_grid]])
{
    threadgroup float2 tile[2048];
    pass<false>(src, dst, first, weight, taps, last, size, lid, tg, tile);
}
)";

constexpr double kPi = 3.14159265358979323846;

double sinc(double x) { return x == 0 ? 1 : std::sin(kPi * x) / (kPi * x); }

// One axis: |out| samples from |in|. Output sample i sits at source
// position i * s + offset (in source samples, s = in / out).
struct Table {
    int taps = 0;
    int maxSpan = 0; // source samples one threadgroup reads
    std::vector<int> first;
    std::vector<float> weight;
};

Table makeTable(MetalNv12Scaler::Filter f, int in, int out, double offset)
{
    const double s = double(in) / out;
    const double widen = std::max(1.0, s); // shrinking: the filter spans the output's sample spacing
    const double radius = f == MetalNv12Scaler::Filter::Lanczos3 ? 3 : 2; // in output samples
    const double support = radius * widen;
    Table t;
    t.taps = int(std::ceil(2 * support)) + 1;
    t.first.resize(size_t(out));
    t.weight.assign(size_t(out) * size_t(t.taps), 0.f);
    std::vector<double> w(size_t(t.taps));
    for (int i = 0; i < out; ++i) {
        const double c = i * s + offset;
        const int j0 = int(std::floor(c - support));
        t.first[size_t(i)] = j0;
        double sum = 0;
        for (int k = 0; k < t.taps; ++k) {
            const double d = (j0 + k - c) / widen; // in output samples
            w[size_t(k)] = std::abs(d) < radius ? sinc(d) * sinc(d / radius) : 0;
            sum += w[size_t(k)];
        }
        for (int k = 0; k < t.taps; ++k) t.weight[size_t(i) * size_t(t.taps) + size_t(k)] = float(w[size_t(k)] / sum);
    }
    for (int g = 0; g < out; g += kGroup) {
        const int e = std::min(g + kGroup, out) - 1;
        t.maxSpan = std::max(t.maxSpan, t.first[size_t(e)] + t.taps - t.first[size_t(g)]);
    }
    return t;
}

bool nv12(OSType f)
{
    return f == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || f == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

// Device, queue and compiled kernels: once per process (an encoder is
// reopened on every rung change). Null without Metal.
struct Gpu {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> rows, cols;
};

const Gpu* sharedGpu()
{
    static const Gpu* gpu = []() -> const Gpu* {
        @autoreleasepool {
            auto g = std::make_unique<Gpu>();
            g->device = MTLCreateSystemDefaultDevice();
            if (!g->device) return nullptr;
            g->queue = [g->device newCommandQueue];
            NSError* err = nil;
            id<MTLLibrary> lib = [g->device newLibraryWithSource:[NSString stringWithUTF8String:kShader]
                                                         options:nil
                                                           error:&err];
            if (!lib) {
                qCWarning(lcMetalScaler) << "shader:" << (err ? err.localizedDescription.UTF8String : "?");
                return nullptr;
            }
            g->rows = [g->device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"rows"] error:&err];
            g->cols = [g->device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cols"] error:&err];
            if (!g->queue || !g->rows || !g->cols || g->rows.maxTotalThreadsPerThreadgroup < NSUInteger(kGroup) ||
                g->cols.maxTotalThreadsPerThreadgroup < NSUInteger(kGroup))
                return nullptr;
            return g.release(); // lives as long as the process
        }
    }();
    if (!gpu) {
        static const bool warned = [] {
            qCWarning(lcMetalScaler) << "no Metal: GPU frames scaled by VideoToolbox";
            return true;
        }();
        (void)warned;
    }
    return gpu;
}

} // namespace

struct MetalNv12Scaler::Impl {
    Filter filter;

    // Per plane (0 luma, 1 chroma), for the current sizes.
    struct Plane {
        int sw = 0, sh = 0, dw = 0, dh = 0;
        bool fits = false; // spans within the threadgroup tile
        id<MTLBuffer> hFirst, hWeight, vFirst, vWeight;
        int hTaps = 0, vTaps = 0;
        id<MTLTexture> tmp;
    } planes[2];

    static id<MTLBuffer> buffer(id<MTLDevice> dev, const void* p, size_t n)
    {
        return [dev newBufferWithBytes:p length:std::max<size_t>(n, 4) options:MTLResourceStorageModeShared];
    }

    const Plane& prepare(id<MTLDevice> dev, int p, int sw, int sh, int dw, int dh)
    {
        Plane& pl = planes[p];
        if (pl.sw == sw && pl.sh == sh && pl.dw == dw && pl.dh == dh) return pl;
        pl = Plane{};
        pl.sw = sw, pl.sh = sh, pl.dw = dw, pl.dh = dh;
        // Output sample i at source position (i + 0.5) * s - 0.5 (grids
        // centred on each other), except chroma horizontally: it sits on the
        // even luma column, so (2i + 0.5) * s - 0.5 in luma = i * s + (s - 1)
        // / 4 in chroma samples.
        const double sx = double(sw) / dw, sy = double(sh) / dh;
        const Table h = makeTable(filter, sw, dw, p ? (sx - 1) / 4 : (sx - 1) / 2);
        const Table v = makeTable(filter, sh, dh, (sy - 1) / 2);
        pl.fits = h.maxSpan <= kTile && v.maxSpan <= kTile;
        pl.hTaps = h.taps, pl.vTaps = v.taps;
        pl.hFirst = buffer(dev, h.first.data(), h.first.size() * sizeof(int));
        pl.hWeight = buffer(dev, h.weight.data(), h.weight.size() * sizeof(float));
        pl.vFirst = buffer(dev, v.first.data(), v.first.size() * sizeof(int));
        pl.vWeight = buffer(dev, v.weight.data(), v.weight.size() * sizeof(float));
        MTLTextureDescriptor* td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:p ? MTLPixelFormatRG32Float : MTLPixelFormatR32Float
                                                               width:NSUInteger(dw)
                                                              height:NSUInteger(sh)
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModePrivate;
        pl.tmp = [dev newTextureWithDescriptor:td];
        return pl;
    }

    static id<MTLTexture> planeTexture(id<MTLDevice> dev, IOSurfaceRef s, int p, MTLTextureUsage usage)
    {
        MTLTextureDescriptor* td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm
                                                               width:IOSurfaceGetWidthOfPlane(s, size_t(p))
                                                              height:IOSurfaceGetHeightOfPlane(s, size_t(p))
                                                           mipmapped:NO];
        td.usage = usage;
        return [dev newTextureWithDescriptor:td iosurface:s plane:NSUInteger(p)];
    }

    // |w| x |h| outputs; groups of kGroup along rows (|rows|) or columns.
    static void dispatch(id<MTLComputeCommandEncoder> e, id<MTLComputePipelineState> ps, bool rows, id<MTLTexture> in,
                         id<MTLTexture> out, id<MTLBuffer> first, id<MTLBuffer> weight, int taps, int last, int w,
                         int h)
    {
        [e setComputePipelineState:ps];
        [e setTexture:in atIndex:0];
        [e setTexture:out atIndex:1];
        [e setBuffer:first offset:0 atIndex:0];
        [e setBuffer:weight offset:0 atIndex:1];
        const uint32_t size[2] = {uint32_t(w), uint32_t(h)};
        [e setBytes:&taps length:sizeof taps atIndex:2];
        [e setBytes:&last length:sizeof last atIndex:3];
        [e setBytes:size length:sizeof size atIndex:4];
        const int along = rows ? w : h, across = rows ? h : w;
        [e dispatchThreadgroups:MTLSizeMake(NSUInteger((along + kGroup - 1) / kGroup), NSUInteger(across), 1)
            threadsPerThreadgroup:MTLSizeMake(NSUInteger(kGroup), 1, 1)];
    }
};

MetalNv12Scaler::MetalNv12Scaler(Filter f) : d(std::make_unique<Impl>()) { d->filter = f; }

MetalNv12Scaler::~MetalNv12Scaler() = default;

bool MetalNv12Scaler::scale(void* srcPtr, void* dstPtr)
{
    const Gpu* gpu = sharedGpu();
    if (!gpu) return false;
    auto src = static_cast<CVPixelBufferRef>(srcPtr), dst = static_cast<CVPixelBufferRef>(dstPtr);
    const OSType fmt = CVPixelBufferGetPixelFormatType(src);
    if (!nv12(fmt) || CVPixelBufferGetPixelFormatType(dst) != fmt) return false;
    IOSurfaceRef ss = CVPixelBufferGetIOSurface(src), ds = CVPixelBufferGetIOSurface(dst);
    if (!ss || !ds) return false;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [gpu->queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        for (int p = 0; p < 2; ++p) {
            id<MTLTexture> in = Impl::planeTexture(gpu->device, ss, p, MTLTextureUsageShaderRead);
            id<MTLTexture> out = Impl::planeTexture(gpu->device, ds, p, MTLTextureUsageShaderWrite);
            // The picture's size, not the surface's (which may be padded).
            const int sw = int(CVPixelBufferGetWidthOfPlane(src, size_t(p)));
            const int sh = int(CVPixelBufferGetHeightOfPlane(src, size_t(p)));
            const int dw = int(CVPixelBufferGetWidthOfPlane(dst, size_t(p)));
            const int dh = int(CVPixelBufferGetHeightOfPlane(dst, size_t(p)));
            const Impl::Plane& pl = d->prepare(gpu->device, p, sw, sh, dw, dh);
            if (!in || !out || int(in.width) < sw || int(in.height) < sh || int(out.width) < dw ||
                int(out.height) < dh || !pl.tmp || !pl.fits) {
                [e endEncoding];
                return false; // never committed
            }
            Impl::dispatch(e, gpu->rows, true, in, pl.tmp, pl.hFirst, pl.hWeight, pl.hTaps, sw - 1, dw, sh);
            Impl::dispatch(e, gpu->cols, false, pl.tmp, out, pl.vFirst, pl.vWeight, pl.vTaps, sh - 1, dw, dh);
        }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            qCWarning(lcMetalScaler) << "GPU scale failed:" << (cb.error ? cb.error.localizedDescription.UTF8String : "?");
            return false;
        }
    }
    CVBufferPropagateAttachments(src, dst);
    return true;
}

} // namespace p2p::video
