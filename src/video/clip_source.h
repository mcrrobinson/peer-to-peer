#pragma once

// A raw NV12 clip, memory-mapped: a realistic source for quality tests
// (the synthetic pattern compresses unrealistically). The sender plays it
// in a loop with the test pattern's frame-number code stamped over the
// top-left strip; the receiver maps the same file and scores frame
// (code % frameCount) against what it decoded.

#include "video/video_source.h"

#include <QString>

#include <cstddef>
#include <cstdint>
#include <memory>

namespace p2p::video {

class ClipFile {
public:
    ~ClipFile();
    ClipFile(const ClipFile&) = delete;
    ClipFile& operator=(const ClipFile&) = delete;

    // nullptr (and |error|) unless the file holds at least one whole frame.
    static std::unique_ptr<ClipFile> open(const QString& path, int width, int height, QString* error);

    int width() const { return w_; }
    int height() const { return h_; }
    uint32_t frameCount() const { return frames_; }
    size_t frameBytes() const { return size_t(w_) * size_t(h_) * 3 / 2; }
    const uint8_t* frame(uint32_t i) const { return base_ + size_t(i % frames_) * frameBytes(); } // Y, then UV

private:
    ClipFile() = default;
    const uint8_t* base_ = nullptr;
    size_t mapped_ = 0;
    int w_ = 0, h_ = 0;
    uint32_t frames_ = 0;
};

struct ClipConfig {
    QString path;
    int width = 1280, height = 720;
    int fps = 30;
};

// Plays |cfg|'s clip in a loop at its frame rate. start() fails if the file
// is missing / short or the frame is too small for the code strip.
std::unique_ptr<VideoSource> createClipSource(const ClipConfig& cfg);

} // namespace p2p::video
