# Opus as a real-time voice codec (late 2026): "slow and inaccurate"? plus the neural features (1.5 / 1.6) and IETF mlcodec work

Research date: 2026-11-22. Older findings are dated inline. "Measured" means numbers from a paper, test or benchmark. "Vendor" means a claim from a party with a product to sell.

## 1. Latency and CPU cost: is Opus "slow"?

### Takeaway
No. Opus's algorithmic delay is frame size + 2.5 to 6.5 ms. That is 26.5 ms at the 20 ms default, about 16.5 ms at 10 ms frames, and as low as 5 ms in RESTRICTED_LOWDELAY with 2.5 ms frames. Encode/decode costs tens of microseconds per 20 ms frame on a modern ARM core, a small fraction of one percent of a core. The neural add-ons (deep PLC, DRED, LACE/NoLACE) each cost about 0.15% to 1% of a laptop core. "Slow" is not true for latency or compute. The only real cost is the jitter-buffer latency you choose to give up in exchange for DRED's loss protection.

### Cited Findings
- Default libopus delay is 26.5 ms with 20 ms frames. SILK adds 5.0 ms of lookahead and 1.5 ms for resampling. CELT adds 2.5 ms of window-overlap lookahead plus a 4.0 ms delay so it lines up with SILK. RESTRICTED_LOWDELAY removes the 4.0 ms delay and disables SILK, for a 5.0 ms minimum (2.5 ms frame + 2.5 ms lookahead) — [Wikipedia: Opus](https://en.wikipedia.org/wiki/Opus_(audio_format))
- Frame sizes: SILK 10/20/40/60 ms, CELT 2.5/5/10/20 ms, hybrid 10/20 ms only. Packets can hold up to 120 ms. Frames shorter than 10 ms always use CELT — [Wikipedia](https://en.wikipedia.org/wiki/Opus_(audio_format)). The libopus source enforces the CELT-only rule even when a mode is forced: `if (st->mode != MODE_CELT_ONLY && frame_size < st->Fs/100) st->mode = MODE_CELT_ONLY;` — [libopus opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c)
- OPUS_APPLICATION_RESTRICTED_LOWDELAY (2051) is documented as "Only use when lowest-achievable latency is what matters most. Voice-optimized modes cannot be used." Current libopus also has the expert-only OPUS_APPLICATION_RESTRICTED_SILK (2052) and RESTRICTED_CELT (2053), which skip allocating the other layer's state — [opus_defines.h](https://raw.githubusercontent.com/xiph/opus/main/include/opus_defines.h)
- Measured, Apple Silicon (chip not named), 48 kHz stereo, 20 ms frames: native encode 15,741 ops/s (about 64 µs/frame) and decode 41,280 ops/s (about 24 µs/frame). WASM reached about 97% and 93% of native. Version, bitrate and complexity are not stated, and the authors call it a regression check rather than a portable benchmark — [libopus-wasm benchmark](https://libopus-wasm.dev/benchmark.html)
- Older ARM data (2013, libopus 1.1, Cortex-A9 at 1.2 GHz): 96 kbit/s stereo decode became 68% faster and encode 29% faster than 1.0. Relative figures only — [Xiph Opus 1.1 demo](https://people.xiph.org/~xiphmont/demo/opus/demo3.shtml)
- A third-party fork PR (not upstream, unreviewed) reports x86 encode times such as "celt/stereo/128k 302.8 µs → 165.1 µs" against 1.6.0. This is only an order-of-magnitude reference — [darui3018823/opus PR #32](https://github.com/darui3018823/opus/pull/32)
- Opus 1.5 added AVX2/FMA with run-time detection, which speeds up both the DNN code and the SILK encoder. It also re-enabled ARMv7 NEON optimisations on AArch64, and its DNN code uses Arm dot-product instructions on Cortex-A75 and newer — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- Neural feature cost (Xiph figures, laptop core): deep PLC/FARGAN 600 MFLOPS, under 1% of a core. LACE 100 MFLOPS, about 0.15%. NoLACE 400 MFLOPS, about 0.75%. DRED about 1% at run time. Binary size grows by about 1 MB (deep PLC), 2 MB (DRED) and 1.6 MB (OSCE) — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- DRED paper: about 100 MFLOPS to encode and about 50 MFLOPS worst-case average to decode the latents. The receiver cost is dominated by FARGAN at 600 MFLOPS worst case, about 1/5 of LPCNet — [Valin et al., DRED, arXiv 2212.04453v3](https://arxiv.org/html/2212.04453v3)
- The NoLACE paper reports LACE at about 280 MFLOPS / 900K parameters and NoLACE at about 620 MFLOPS / 1.8M parameters for its comparison-size models. The original LACE paper used a 100 MFLOPS / 300K-parameter version. These do not match the 400 MFLOPS that Xiph gives for shipped NoLACE, which suggests the shipped models differ in size from the paper's — [NoLACE arXiv 2309.14521](https://arxiv.org/html/2309.14521v2); [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- DRED data enters the jitter buffer like late packets, and only after a loss has been seen. Xiph describes this as trading latency for loss protection. The DRED paper says DRED needs an adaptive jitter buffer — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/); [DRED paper](https://arxiv.org/html/2212.04453v3)
- Meta says MLow has 10% lower computational complexity than Opus (vendor claim, no independent check) — [Meta Engineering, 2024-06-13](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)

### Inferences
- At 10 ms frames in hybrid or SILK mode: 10 ms frame + 5 ms SILK lookahead + 1.5 ms resampler ≈ 16.5 ms algorithmic delay. In CELT-only mode at 10 ms it is about 12.5 to 16.5 ms depending on whether the 4 ms alignment delay applies. For a 1:1 call, network delay and the jitter buffer dominate, not the codec.
- At about 64 µs per 20 ms stereo frame on Apple Silicon, encode uses roughly 0.3% of one core. Mono at 10 ms frames would cost about the same per second, with per-frame overhead slightly higher. Even all neural features together (DRED + deep PLC + NoLACE) stay at a few percent of a core on laptop-class CPUs. Low-end MCUs are the exception.
- A meta-observation: web searches for "Opus 1.6 release notes" return Anthropic's "Claude Opus" LLM pages. "Opus is slow and inaccurate" may be a complaint about the LLM wrongly applied to the codec. It is worth checking where the claim came from.

### Gaps
- I found no upstream or independent benchmark giving µs/frame per encoder complexity level (0 to 10) on modern x86 and ARM, or for 10 ms mono frames. Measure with `opus_demo` or a small harness on the target device.
- No CPU figure is published for the 1.6 BWE model.

## 2. Quality evidence by bitrate: where is Opus weak, and what could "inaccurate" mean?

### Takeaway
At about 16 to 20 kbps and above, Opus is competitive with or better than legacy speech codecs (AMR-WB, G.722.1, G.719, Speex). Fullband at 32 kbps was "nearly transparent" for speech in 2011 tests. At 48 kbps mono it is far into the high-quality range. Its known weakness is very low bitrates (under about 12 kbps). There, older libopus falls back to narrowband, and EVS, MLow and Lyra v2 beat it (mostly in vendor tests). Opus 1.5's NoLACE and 1.6's BWE close much of that gap, but only on the decoder side. "Inaccurate" has no clear technical meaning. Possible readings are the lossy perceptual coding itself (not waveform-matching), the narrowband fallback at 6 to 8 kbps, or the fixed-point build being less accurate than the float build (improved in 1.6).

### Cited Findings
- 2011 Google Mandarin tests (dated): NB MUSHRA put Opus NB 11 kbps VBR at 77.90, iLBC 15.2 kbps at 76.76 and Speex NB 11 kbps at 63.60. WB/FB BS.1587 scores: Opus WB 20 kbps 81.59, G.722.1 24 kbps 72.55, Speex WB 24 kbps 53.63, G.719 32 kbps 93.43, Opus FB 32 kbps CBR 98.13 — [draft-ietf-codec-results-03 (May 2013)](https://datatracker.ietf.org/doc/html/draft-ietf-codec-results-03)
- 2011 tandem test: Opus WB at 19.85 kbps scored 78.38 and AMR-WB at 19.85 kbps scored 65.26 — [draft-ietf-codec-results-03](https://datatracker.ietf.org/doc/html/draft-ietf-codec-results-03)
- 2011 Nokia (Interspeech 2011): Opus WB at 20 kbps beat AMR-WB, but AMR-WB was better at 12 kbps and below. Opus NB at 6 kbps was poorer than AMR-NB at 5.9 kbps — [draft-ietf-codec-results-03](https://datatracker.ietf.org/doc/html/draft-ietf-codec-results-03)
- 2011 Tübingen binaural MUSHRA: Opus 12 kbps 16.99 vs AMR-WB+ 12 kbps 35.40, Opus 32 kbps hybrid 55.42 vs AMR-WB+ 32 kbps 80.11. The draft itself says these results "are not valid anymore" because the implementation changed — [draft-ietf-codec-results-03](https://datatracker.ietf.org/doc/html/draft-ietf-codec-results-03)
- A neural codec paper reports clean-speech MUSHRA of 76.5 for Opus at 12 kbps and 84.4 for EVS at 9.6 kbps. The OpenACE benchmark says EVS usually gives better quality than Opus at the same bitrate, that LC3 does significantly worse than Opus and EVS at low bitrates, and that LC3 leads at 64 kbps (summary via search, full paper not read) — [OpenACE (ResearchGate)](https://www.researchgate.net/publication/384057845_OpenACE_An_Open_Benchmark_for_Evaluating_Audio_Coding_Performance)
- Meta (vendor, 2024): POLQA MOS at 6 kbps was Opus 1.89 vs MLow 3.9, but Opus was narrowband and MLow wideband. Meta says quality is the same at 25 kbps. InfoQ notes Meta does not say which Opus version it used, which matters given 1.5's low-bitrate gains — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/); [InfoQ](https://www.infoq.com/news/2024/08/meta-mlow-audio-codec)
- Google (vendor, 2022): Lyra v2 at 3.2, 6 and 9.2 kbps "measures up to" Opus at 10, 13 and 14 kbps — [Google Open Source blog](https://opensource.googleblog.com/2022/09/lyra-v2-a-better-faster-and-more-versatile-speech-codec.html)
- Opus 1.5 + NoLACE (Xiph MOS test, uncompressed reference 4.06): NoLACE makes Opus usable down to 6 kb/s. At 9 kb/s it is "close to transparent" and beats unenhanced 12 kb/s — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- NoLACE paper (P.808): NoLACE gets about 92% of the MOS gain of non-causal LPCNet resynthesis and LACE about 66%, tested at 6/9/12 kb/s. Both improve ASR word error rate at the lowest bitrate — [arXiv 2309.14521](https://arxiv.org/html/2309.14521v2)
- Opus 1.6 BWE: NoLACE + BWE at 9 kb/s matches Opus 1.4 fullband at 18 kb/s. Xiph says Opus "now exceeds EnCodec's quality" at 9 kb/s and above. Xiph's own test, numeric MOS not given in text — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)
- Opus 1.6 "significantly improved" fixed-point accuracy, bringing it closer to the floating-point implementation — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)
- libopus mono voice bandwidth thresholds: NB/MB→WB at 9 kbps, WB→SWB at 13.5 kbps, SWB→FB at 14 kbps (with hysteresis). For mono voice the encoder stays in SILK/hybrid below 64 kbps (`mode_thresholds` voice mono = 64000) — [libopus opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c)

### Inferences
- For speech at 24 kbps and above (and certainly 32 to 64 kbps), no published evidence shows Opus as meaningfully "inaccurate". Its weakness is confined to about 6 to 12 kbps, and 1.5/1.6 decoder enhancement largely addresses it when both ends run the new decoder. Encoder-side bitstream compatibility is unaffected.
- Most comparison numbers are old (2011 to 2013) or from vendors (Meta, Google). Treat "X is 2x better than Opus" claims as low-bitrate, older-libopus, possibly mismatched-bandwidth comparisons.

### Gaps
- I found no recent independent MUSHRA/POLQA/ViSQOL sweep across 6/8/12/16/24/32/48/64 kbps that compares current libopus (1.5/1.6 with OSCE) against EVS, LC3, MLow, Satin and neural codecs.
- I found no Hydrogenaudio speech-specific test for libopus 1.5+. HA tests cover music at 64 to 96 kbps; see the links in [Wikipedia](https://en.wikipedia.org/wiki/Opus_(audio_format)).
- I did not find Satin (Microsoft) vs Opus numbers in this pass.

## 3. Opus 1.5 (March 2024) neural features: DRED, LACE/NoLACE (OSCE), deep PLC (FARGAN)

### Takeaway
Opus 1.5 (released 2024-03-04) added three opt-in ML features, each needing a compile flag plus a run-time setting. Deep PLC and OSCE run only in the decoder and stay fully compatible with RFC 6716. DRED adds a payload in packet padding that old decoders ignore. In 1.5 that payload was experimental and is incompatible with 1.6 and the coming standard.

### Cited Findings
- Release 2024-03-04: DRED, deep PLC, low-bitrate speech enhancement down to 6 kb/s WB, AVX2/NEON optimisations, and 4th/5th-order ambisonics — [Opus 1.5 release](https://opus-codec.org/release/stable/2024/03/04/libopus-1_5.html)
- All ML features are off by default and stay compatible with RFC 6716 — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- **Deep PLC:** build with `--enable-deep-plc`; turn on with decoder complexity ≥ 5. FARGAN vocoder; placed second in the Interspeech 2022 PLC challenge. Decoder-only — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- **OSCE:** build with `--enable-osce`. Decoder complexity 6 gives LACE, ≥ 7 gives NoLACE. Applies only to 20 ms frames at wideband or higher. Independent of the encoder — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- The speech-enhancement draft says SILK enhancement "MUST NOT modify the output of pure CELT frames". A bandwidth-extending algorithm "may modify the combination of a SILK-decoded wideband signal with a CELT decoded highband signal in hybrid mode". The conformance guideline is pass at ≥ 9 kb/s with 20 ms frames — [draft-ietf-mlcodec-opus-speech-coding-enhancement-07](https://datatracker.ietf.org/doc/html/draft-ietf-mlcodec-opus-speech-coding-enhancement)
- **DRED:** build with `--enable-dred`, which also enables deep PLC. Each packet carries up to 1 s of redundancy at about 12 to 32 kb/s overhead. It is aimed at burst loss, since LBRR sends each frame only twice. Version mismatches are detected and the payload ignored — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- How DRED works: a rate-distortion-optimised VAE compresses acoustic (vocoder) features into Laplace-distributed latents, which the decoder turns into speech with FARGAN. Latents come every 20 ms, each covering 40 ms with a stride of 2. Each packet carries one initial state plus every other latent. Bitrate per latent is about 1.8 kb/s at the finest quantiser and about 150 b/s at the coarsest. The most recent frames get about 1250 b/s, the oldest about 150 b/s. In the evaluation, 1.04 s of redundancy (52 copies of each frame) cost about 32 kb/s on top of 24 kb/s Opus — [DRED paper](https://arxiv.org/html/2212.04453v3)
- Encoder API: `OPUS_SET_DRED_DURATION` (4050): "If non-zero, enables Deep Redundancy (DRED) and use the specified maximum number of 10-ms redundant frames." `OPUS_SET_DNN_BLOB` (4052) loads external weights in builds made without them — [opus_defines.h](https://raw.githubusercontent.com/xiph/opus/main/include/opus_defines.h)
- The encoder takes DRED's bitrate from the overall target: `target_dred_bitrate = dred_frac*(bitrate_bps-bitrate_offset)`. The fraction is adjusted for frame size. If fewer than 2 "chunks" are affordable, DRED is dropped ("If we can't afford enough bits, don't bother with DRED at all") — [opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c)
- Loss simulator: `--enable-lossgen`, then `opus_demo -sim-loss <pct>` (a generative model under 10k parameters) — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)

### Inferences
- DRED's bitrate comes out of `OPUS_SET_BITRATE`. Enabling it at 48 kbps lowers the primary-layer bitrate rather than adding bits on top (inferred from `compute_dred_bitrate`). Budget accordingly.
- With 10 ms frames, OSCE (LACE/NoLACE) will not run under the 1.5 rule (20 ms frames only). At 48 kbps it would add little anyway, since NoLACE targets 6 to 12 kb/s.

### Gaps
- I could not confirm whether the 1.6 OSCE code relaxed the 20 ms-only rule.
- I found no documented minimum frame size for DRED encoding. The draft only says a decoder "SHOULD handle having less than one feature vector of look-ahead" for frames under 20 ms. Test DRED at 10 ms frames empirically.

## 4. Opus 1.6 (Dec 2025) and 1.6.1 (Jan 2026)

### Takeaway
Opus 1.6 (2025-12-15) added: an experimental ML bandwidth extension from WB to FB speech with no side information; a new DRED model, 3x smaller, more robust to noise and reverberation, and incompatible with 1.5's; an experimental "Opus HD" (QEXT) layer for 96 kHz, beyond-20 kHz bandwidth and up to 2 Mb/s; a 24-bit integer API; and more accurate fixed point. 1.6.1 followed on 2026-01-14. I found no 1.7 release as of November 2026.

### Cited Findings
- Release date 2025-12-15. Features: BWE, Opus HD 96 kHz, a significant DRED improvement, a 24-bit API and fixed-point improvements. Phoronix calls the BWE experimental — [Phoronix](https://www.phoronix.com/news/Opus-1.6-Released); [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)
- **BWE:** a neural model generates 8 to 20 kHz content from wideband speech. It works with streams from any earlier Opus version and never activates for SWB/FB. It is also applied to FARGAN output, so DRED and PLC can reach fullband. It closes about half the WB-to-FB quality gap on uncoded speech. Build with `--enable-osce`, run with `-enable_osce_bwe` / `OPUS_SET_OSCE_BWE` (4054). Needs decoder complexity ≥ 4, SILK wideband only, and a 48 kHz decoder. Presented at WASPAA 2025 — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/); [opus_defines.h](https://raw.githubusercontent.com/xiph/opus/main/include/opus_defines.h)
- **DRED 1.6:** the model is signalled in the bitstream and does not work with 1.5's DRED. A mismatch produces no artefacts; DRED is simply unavailable. Xiph "hopes" the model won't change before the final standard but does not promise it. Training used a fourth-power error term for intelligibility and a mix of clean and noisy/reverberant speech. The model shrank from 1800 kB to 600 kB — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)
- **Opus HD/QEXT:** build with `--enable-qext`, enable with `OPUS_SET_QEXT(1)`. Quantiser resolution goes up to 20 bits per coefficient, against about 8 bits at 510 kb/s in RFC 6716. It is a scalable extension layer that legacy decoders ignore. `OPUS_SET_IGNORE_EXTENSIONS(1)` turns it off at the decoder (DRED is not affected). The header warns that QEXT "will *hurt* audio quality unless operating at" very high bitrate — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/); [opus_defines.h](https://raw.githubusercontent.com/xiph/opus/main/include/opus_defines.h)
- **24-bit API:** `opus_encode24()` / `opus_decode24()` with `opus_int32` samples using the low 24 bits. Also covers multistream, projection, custom and `opus_decoder_dred_decode24()`. Internal `__opus` macros were renamed, so libopusenc 0.3 is needed — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)
- 1.6.1 is the stable release from 2026-01-14 (secondary sources, release notes not found) — [Wikipedia](https://en.wikipedia.org/wiki/Opus_(audio_format)); [OpenEmbedded layer index](https://layers.openembedded.org/layerindex/recipe/1163/)

### Inferences
- Stereo was not mentioned in the 1.6 notes, and none of the ML features target stereo or music.
- For a call app, the useful parts of 1.6 are the new DRED model (a wire-format change against 1.5, so both peers need ≥ 1.6) and BWE (decoder-only, relevant only if the stream drops to WB).

### Gaps
- I did not find 1.6.1 changelog contents or any 1.7 or later release.
- No BWE CPU figure is published.

## 5. IETF mlcodec working group status (Nov 2026)

### Takeaway
Three drafts are in WG Last Call as Proposed Standard: DRED, the extension format and Opus HD scalable quality. The enhancement draft and a test-battery draft are still WG documents. No mlcodec RFC has been published yet. I found no evidence of an "Opus 2" or "Opus NG" replacement codec; the work is extensions to RFC 6716.

### Cited Findings
- WG documents: draft-ietf-mlcodec-opus-dred-07 (2026-08-04, WGLC); draft-ietf-mlcodec-opus-extension-06 (2026-07-23, WGLC); draft-ietf-mlcodec-opus-scalable-quality-extension-02 (2026-06-12, WGLC); draft-ietf-mlcodec-opus-speech-coding-enhancement-07 (2026-11-18, WG document); draft-ietf-mlcodec-test-battery-00 (2026-06-23). No RFCs — [IETF mlcodec WG](https://datatracker.ietf.org/wg/mlcodec/)
- DRED draft -07: updates RFC 6716 and travels as padding extension ID 32 (experimental implementations use 126 until IANA assigns it, with a temporary "D"+version-12 prefix). Offsets are in 2.5 ms units, with a maximum of about 20.5 s. Overhead is about 1/50 of the regular bitrate. The feature decoder is normative with fixed weights (SHA-256 listed); the vocoder is non-normative. SDP parameters `ext32-dred-duration` / `sprop-ext32-dred-duration` cap duration. The draft describes LBRR as one frame of redundancy at about 2/3 of the primary bitrate but sets no LBRR+DRED rules. Appendix A still has a FIXME about the weights' location — [draft-ietf-mlcodec-opus-dred](https://datatracker.ietf.org/doc/html/draft-ietf-mlcodec-opus-dred)
- The enhancement draft -07 updates RFC 6716 and RFC 7587, and sets conformance tests rather than mandating a specific model — [draft-ietf-mlcodec-opus-speech-coding-enhancement](https://datatracker.ietf.org/doc/html/draft-ietf-mlcodec-opus-speech-coding-enhancement)
- DRED was adopted as draft-ietf-mlcodec-opus-dred-00 in April 2024 — [datatracker](https://datatracker.ietf.org/doc/draft-ietf-mlcodec-opus-dred/)

### Inferences
- Because the DRED wire format is not yet final, any DRED you ship now may break against a future libopus. Fallback is graceful: the payload is ignored.

### Gaps
- I did not read the mlcodec charter or milestones; the WG page fetch did not expose them. I found no IESG dates.

## 6. Loss robustness: LBRR vs DRED vs deep PLC (measured)

### Takeaway
LBRR (one frame of redundancy, about 16 kb/s at a 24 to 40 kb/s total) handles isolated losses well. DRED (up to about 1 s of redundancy for about 12 to 32 kb/s) handles bursts and very high loss. Deep PLC beats classic PLC but is beaten by both. LBRR + DRED is best and comes close to no-loss quality in Xiph's tests.

### Cited Findings
- DRED paper test: PLC Challenge dev set, 18.4% average loss, bursts from 20 ms to 1 s. DRED "significantly outperforms" deep PLC and LBRR (p < .05) and comes close to the uncompressed upper bound. The LBRR comparison used a 40 kb/s total, with LBRR averaging about 16 kb/s. The authors call the two complementary: LBRR is more efficient for short losses, DRED for long ones — [DRED paper](https://arxiv.org/html/2212.04453v3)
- Xiph 1.5 test (24 kb/s base, +16 kb/s LBRR, +32 kb/s DRED): DRED was well above neural PLC alone and above LBRR + PLC. DRED + LBRR approached the no-loss quality. With PLCMOS v2 at 48 kb/s (DRED+LBRR at 64 kb/s), DRED stayed acceptable even at 90% loss — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- LBRR applies only to the LPC (SILK) layer. INBAND_FEC=1 may switch to SILK under high loss even at high rates; INBAND_FEC=2 avoids that switch for music — [opus_defines.h](https://raw.githubusercontent.com/xiph/opus/main/include/opus_defines.h); [opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c)
- `decide_fec()` returns 0 when FEC is off, when packet loss percentage is 0, or in CELT-only mode. The LBRR threshold scales with `125 - min(PacketLoss_perc, 25)` — [opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c)
- libopus 1.4 (2023-04-20) improved LBRR tuning and added OPUS_SET_INBAND_FEC(2) — [Wikipedia](https://en.wikipedia.org/wiki/Opus_(audio_format))

### Inferences
- LBRR does nothing unless `OPUS_SET_PACKET_LOSS_PERC` is above 0. It also does nothing if the encoder lands in CELT-only mode (any frame under 10 ms, RESTRICTED_LOWDELAY, or mono voice at ≥ 64 kbps).

### Gaps
- I found no measured comparison at 10 ms frames, or in real WebRTC network traces with numbers (the paper's WebRTC results are qualitative).

## 7. Practical tuning for a 1:1 call: 48 kHz mono, 10 ms frames, 48 kbps VBR + LBRR (+ optional DRED)

### Takeaway
The configuration is sensible and on the generous side for speech. 48 kbps mono voice is in hybrid FB territory, where 32 kbps FB was already "nearly transparent" in 2011. 10 ms frames cut about 10 ms of delay compared with 20 ms but cost some efficiency and disable OSCE. The setting most likely to bite is that LBRR stays inactive unless `OPUS_SET_PACKET_LOSS_PERC` is above 0.

### Cited Findings
- Mono voice stays in SILK/hybrid below 64 kbps, and hybrid supports 10 ms frames, so LBRR (SILK layer) is available at 48 kbps / 10 ms — [opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c); [Wikipedia](https://en.wikipedia.org/wiki/Opus_(audio_format))
- With FEC on, the hybrid SILK share rises. At 64 kbps total the SILK rate table gives 50000 with FEC vs 38000 without — [opus_encoder.c](https://raw.githubusercontent.com/xiph/opus/main/src/opus_encoder.c)
- OSCE runs only on 20 ms frames; deep PLC needs decoder complexity ≥ 5; BWE needs decoder complexity ≥ 4 and WB SILK at 48 kHz — [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/); [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)
- DRED needs an adaptive jitter buffer that can take DRED-reconstructed frames like late packets — [DRED paper](https://arxiv.org/html/2212.04453v3); [Opus 1.5 demo](https://opus-codec.org/demo/opus-1.5/)
- 1.5 and 1.6 DRED payloads are mutually incompatible but fail silently — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6/)

### Inferences (recommendations)
- Set `OPUS_SET_PACKET_LOSS_PERC` from measured loss (e.g. a 5 to 20% floor, driven by your transport-wide feedback). Without it LBRR is effectively off.
- Use `OPUS_SET_INBAND_FEC(1)` for voice-only calls; switch to (2) if music or screen-share audio matters.
- Use `OPUS_APPLICATION_VOIP`, encoder complexity 10 (CPU is negligible), and `OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE)` for mic audio.
- Set decoder complexity ≥ 5 (deep PLC) if built with `--enable-deep-plc` or `--enable-dred`.
- On LAN, 10 ms frames are fine. On lossy WAN, 20 ms frames give better efficiency per bit, enable NoLACE, and match what DRED was designed and evaluated around. The extra 10 ms is usually small next to jitter-buffer depth.
- Enable DRED only if both peers run libopus ≥ 1.6 and your jitter buffer can insert recovered frames. Size `OPUS_SET_DRED_DURATION` (10 ms units) to the bursts you expect, e.g. 10 to 50 (100 to 500 ms) for a call, rather than the full 100 (1 s).
- Raise the bitrate target when enabling DRED (e.g. 48 → about 56 to 64 kbps). DRED takes its bits from the configured bitrate, and Xiph's own heavy-loss test ran at 48 kbps primary with 64 kbps total.
- Your existing congestion-control rate ladder can drop Opus to 24 to 32 kbps under congestion without obvious quality loss. Below about 14 kbps the stream drops to WB, where BWE (1.6) helps.

### Gaps
- I did not retrieve explicit Valin, xiph-list, Hydrogenaudio or HN recommendations on 10 ms vs 20 ms frames, or on bitrate for 1:1 calls. The recommendations above are inferences from the source code and Xiph's demo pages and need validating with `opus_demo -sim-loss` and PLCMOS/ViSQOL on your own material.
