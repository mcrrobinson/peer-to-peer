#pragma once

namespace p2p::audio {

// Pitch-synchronous time-scale compression ("accelerate", as in WebRTC
// NetEq): removes one pitch period from a block of audio by cross-fading it
// into the next one, which shortens the audio without changing its pitch.
// Used to drain a jitter-buffer backlog quickly instead of speeding playout
// up (a 2 % resample is a ~34 cent pitch shift and drains only 20 ms/s).
//
// The lag is the best normalised autocorrelation in 2.5..15 ms (coarse at
// 4 kHz, refined at the full rate). A cut is only made where it is
// inaudible: the signal is periodic (correlation >= minCorrelation; voiced
// speech, steady tones) or quiet (any lag). Noisy or polyphonic audio
// (music, unvoiced speech) is left alone; the resampler drains that.
struct TimeStretch {
    struct Params {
        int sampleRate = 48000;
        double minLagMs = 2.5;
        double maxLagMs = 15.0;
        double minCorrelation = 0.9;
        double quietRms = 100.0; // int16 units (~ -50 dBFS): cut regardless of shape
    };

    struct Cut {
        int removed = 0;
        int lag = 0;
        double correlation = 0;
        bool quiet = false;
    };

    // Rewrites x[0, n) in place and returns what was removed; the first
    // sample is unchanged, so x may directly follow already-played audio.
    // The lag is at most n / 2 and |maxRemove|; n >= 30 ms searches fully.
    static Cut accelerate(float* x, int n, int maxRemove, const Params& p);
    static Cut accelerate(float* x, int n, int maxRemove) { return accelerate(x, n, maxRemove, Params{}); }
};

} // namespace p2p::audio
