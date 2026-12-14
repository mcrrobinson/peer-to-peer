# Open-source / academic neural audio and speech codecs for real-time 1:1 voice calls (as of Nov 2026)

Scope: suitability for a C++ real-time call app (Linux now, macOS later), capture-to-playout target ~25-35 ms. Not for TTS/LLM tokenization.

Source-confidence legend used below:
- **[V]** = verified by fetching the primary source during this research session (Nov 2026).
- **[K]** = from prior knowledge of the primary source (paper/repo URL given), NOT re-fetched this session; the report writer should treat numbers as "reported, unverified here".

A critical framing point: a 25-35 ms *end-to-end* budget (capture + encode + network + jitter buffer + decode + playout) leaves roughly 10-20 ms for codec algorithmic latency (frame + lookahead). Almost every "streaming" LLM-era codec has 80 ms or more of algorithmic latency, so it fails this budget before any network delay is counted.

---

## 1. Bitrate, sample rate, frame size, algorithmic latency, causal/streaming support

### Takeaway
Only a small group of codecs are causal *and* have frames of 20 ms or less: Lyra v2 (20 ms), EnCodec/AudioDec/HILCodec in streaming mode (about 13 ms), the LRAC-2025 challenge codecs (30 ms or less in total), and VoCodec (30 ms). The 2024-2026 "low-bitrate, semantic, LLM-era" codecs (Mimi, FocalCodec-Stream, ZipCodec, NanoCodec, TS3-Codec, Stable Codec, BigCodec, WavTokenizer, X-Codec2, SemantiCodec, DAC, SNAC) are either non-causal or have 80 ms or more of latency, so they do not fit a 25-35 ms call target.

### Cited Findings

**Codecs that fit (or nearly fit) a 20-30 ms algorithmic budget**
- **Lyra v2** (current `main` of google/lyra): bitrates 3.2-9.2 kbps; 20 ms feature frames (50 Hz); stated on-device processing latency of 20 ms; examples use 16 kHz audio; "API and bit-stream are **not** guaranteed to be stable" — [V] [google/lyra](https://github.com/google/lyra)
- Lyra v2 is SoundStream-based, with 3.2/6/9.2 kbps modes and reduced latency (20 ms, down from Lyra v1's 100 ms) — [K] [Google Open Source Blog, Lyra V2 (Sept 2022)](https://opensource.googleblog.com/2022/09/lyra-v2-a-better-faster-and-more-versatile-speech-codec.html)
- **Streaming-mode baselines measured in the FocalCodec-Stream paper** (LibriSpeech resynthesis): EnCodec at 1.5 kbps, 13 ms latency, 15M params; AudioDec at 1.6 kbps, 13 ms, 8M params; HILCodec at 1.5 kbps, 13 ms, 11M params; PAST at 1.0 kbps, 20 ms, 126M params — [V] [FocalCodec-Stream, arXiv 2509.16195, Table](https://arxiv.org/html/2509.16195v1)
- **LRAC 2025 Challenge (Cisco-led) constraints**: mono 24 kHz; ultra-low mode of 1 kbps or less and low mode of 6 kbps or less, in a single system with the same decoder; constant bitrate only; Track 1 (transparency) total latency of 30 ms or less, total compute of 700 MFLOP/s or less, receive-side compute of 300 MFLOP/s or less; Track 2 (with enhancement) latency of 50 ms or less, total compute of 2600 MFLOP/s or less, receive-side 600 MFLOP/s or less. Latency and complexity were calculated analytically, not measured on hardware — [V] [LRAC challenge paper, arXiv 2510.23312](https://arxiv.org/html/2510.23312v2)
- LRAC baseline: open-source convolutional encoder-decoder with RVQ, an embedding every 10 ms, 6 RVQ layers × 1024 codewords at 1 kbps each, GAN-trained, in a public ESPnet fork — [V] [arXiv 2510.23312](https://arxiv.org/html/2510.23312v2); see also [Baseline Systems paper, arXiv 2510.00264](https://arxiv.org/html/2510.00264v3)
- LRAC winners: Track 1 teamwzqaq ("IRIS Codec"); Track 2 nju-aalab ("PR-Vocodec"). Other entrants included NanoCodec, PhoenixCodec, Vocodec and KD-Vocodec. In Track 1 the top 3 were within 2.7 MUSHRA points, and all entries beat the baseline by 8-30 points — [V] [2026 LRAC Workshop challenge-overview slides (May 4, 2026)](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Slides-Challenge-Overview.pdf); [results page](https://crowdsourcing.cisco.com/lrac-challenge/2025/results)
- One Track 1 team report describes a system with 698 MFLOPs and 1.48M parameters, with latency under 30 ms (figure truncated in snippet) — [V, partial] [LRAC 2025 combined technical reports](https://crowdsourcing.cisco.com/lrac-challenge/2025/assets/files/2025_lrac_challenge_all_technical_reports_combined.pdf)
- **VoCodec** (Jan 2026): 30 ms latency, 349.29M MACs/s, Vocos backbone with an optional cascaded enhancement front-end; 4th in LRAC Track 1 but the highest MUSHRA on the clean-speech test set — [V] [arXiv 2601.13055](https://arxiv.org/abs/2601.13055)
- **SpectroStream** (Google DeepMind, Aug 2025): successor to SoundStream; 48 kHz stereo at 4-16 kbps; STFT with a 960-sample window and 480-sample hop (100 frames/s, 20 ms hop at 48 kHz); causal convolutions with "a small look-ahead". Aimed at music and used as the Magenta RT tokenizer (16 kbps) — [V] [arXiv 2508.05207](https://arxiv.org/html/2508.05207v1); [Live Music Models / Magenta RT, arXiv 2508.04651](https://arxiv.org/pdf/2508.04651)
- **SoundStream** (2021): causal, streamable, 24 kHz, 3-18 kbps, RVQ with quantizer dropout — [K] [arXiv 2107.03312](https://arxiv.org/abs/2107.03312)

**Streaming, but 80 ms or more of latency (too slow for a 25-35 ms target)**
- **Mimi** (Kyutai/Moshi): 24 kHz, 12.5 Hz frames, 1.1 kbps, 80 ms latency (= frame size), "fully streaming", transformer in both encoder and decoder — [V] [kyutai-labs/moshi](https://github.com/kyutai-labs/moshi); paper [K] [arXiv 2410.00037](https://arxiv.org/abs/2410.00037)
- **FocalCodec-Stream** (Sept 2025): 0.55-0.80 kbps with a single binary codebook; 16 kHz in, 24 kHz out; 50 Hz tokens; 80 ms attention chunks; 80 ms theoretical latency; 249M params — [V] [arXiv 2509.16195](https://arxiv.org/html/2509.16195v1)
- **ZipCodec** (Sept 2026, same group): 0.80 kbps, 6.25 Hz frames, 160 ms theoretical latency, 842M params — [V] [arXiv 2609.11642](https://arxiv.org/abs/2609.11642v1)
- **NVIDIA NanoCodec** (Aug 2025): 12.5 FPS, "partially causal", about 0.6 kbps per a third-party port — [V] [arXiv 2508.05835](https://arxiv.org/abs/2508.05835v1); [nanocodec-torch (3rd party)](https://pypi.org/project/nanocodec-torch/)
- **NVIDIA LFSC** (Low Frame-rate Speech Codec): 21.5 FPS, 1.89 kbps, 22 kHz checkpoint, in NeMo; designed for speech-LLM training rather than RTC — [V] [arXiv 2409.12117](https://arxiv.org/html/2409.12117v1); [HF model card](https://huggingface.co/nvidia/Low-Frame-rate-Speech-Codec)
- **TiCodec / Dual-TIRE** (July 2026): evaluated streaming with 660 ms blocks — [V, snippet] [arXiv 2607.05250](https://arxiv.org/abs/2607.05250)
- **TS3-Codec** (Interspeech 2025): transformer-only streaming single-codebook codec; FocalCodec-Stream's authors note that it lacks released streaming checkpoints — [V] [arXiv 2411.18803](https://arxiv.org/abs/2411.18803); [FocalCodec-Stream intro](https://arxiv.org/html/2509.16195v1)
- **TinyCall** (Sept 2026): streaming via a causally trained codec plus "pseudo-lookahead decoding" and decoder-input caching; RFSQ quantization; as low as 2.3 kbps; latency not quantified in the abstract — [V] [arXiv 2609.25379](https://arxiv.org/abs/2609.25379)

**Non-causal / offline (unsuitable for calls as released)**
- **DAC** (Descript): 44.1 kHz at about 8 kbps (also 16/24 kHz variants), non-causal convolutions — [K] [arXiv 2306.06546](https://arxiv.org/abs/2306.06546); [descriptinc/descript-audio-codec](https://github.com/descriptinc/descript-audio-codec)
- **FocalCodec** (non-streaming, Feb 2025): 0.16-0.65 kbps, 142M params, needs full context — [V for 0.65 kbps/142M] [arXiv 2509.16195 table](https://arxiv.org/html/2509.16195v1); [K] [arXiv 2502.04465](https://arxiv.org/abs/2502.04465)
- **BigCodec** (1.04 kbps, 16 kHz, about 159M params, non-causal) — [K] [arXiv 2409.05377](https://arxiv.org/abs/2409.05377)
- **WavTokenizer** (24 kHz, 40 or 75 tokens/s, about 0.5-0.9 kbps, non-streaming) — [K] [arXiv 2408.16532](https://arxiv.org/abs/2408.16532)
- **SemantiCodec** (diffusion decoder, 0.31-1.43 kbps, offline): per the Moshi README, 50 Hz and 1.3 kbps — [V for 50 Hz/1.3 kbps] [kyutai-labs/moshi](https://github.com/kyutai-labs/moshi); [K] [arXiv 2405.00233](https://arxiv.org/abs/2405.00233)
- **Stable Codec / TAAE** (Stability AI, "Scaling Transformers for Low-Bitrate High-Quality Speech Coding"): about 400-700 bps, 16 kHz, large transformer, not designed for low-latency streaming — [K] [arXiv 2411.19842](https://arxiv.org/abs/2411.19842)
- **SNAC** (multi-scale RVQ, 24 kHz speech at 0.98 kbps, 32/44 kHz music variants) — [K] [arXiv 2410.14411](https://arxiv.org/abs/2410.14411)
- **X-Codec / X-Codec2** (semantic-acoustic, X-Codec2 at 16 kHz, 50 tokens/s, single codebook, used by Llasa TTS) — [K] [X-Codec arXiv 2408.17175](https://arxiv.org/abs/2408.17175); [Llasa/X-Codec2 arXiv 2502.04128](https://arxiv.org/abs/2502.04128)
- **DualCodec** (high-resource LRAC comparator): uses w2v-BERT 2.0 offline; per the LRAC organizers, "4 sec latency without it, offline with the front-end" — [V] [LRAC 2026 slides](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Slides-Challenge-Overview.pdf)
- **U-Codec** (Oct 2025): ultra-low frame rate for speech generation — [V, title only] [arXiv 2510.16718](https://arxiv.org/pdf/2510.16718)

### Inferences
- For a 25-35 ms end-to-end target, the only realistic neural candidates are the 10-20 ms frame-class causal convolutional or recurrent codecs: Lyra v2, streaming EnCodec/AudioDec/HILCodec, LRAC-class designs and VoCodec. Mimi and FocalCodec-Stream (80 ms) roughly triple the codec contribution to latency.
- There is a clear frame-rate vs latency trade-off. Codecs below 1 kbps get there by lowering the frame rate (12.5 Hz or 6.25 Hz), which directly raises algorithmic latency. Below about 1 kbps you effectively cannot also get frames of 20 ms or less with current designs.
- For a C++ call app, Opus 1.5/1.6 with its neural add-ons (LACE/NoLACE post-filters, DRED) remains the baseline any neural codec must beat (see Section 5).

### Gaps
- No primary-source confirmation this session of the exact lookahead and latency for Lyra v2 beyond the README's "20 ms", for SpectroStream's "small look-ahead" value, or for TS3-Codec's frame size.
- NDVQ, LSCodec, APCodec, FreqCodec, HILCodec (beyond the FocalCodec table numbers) and "Penguins" were not verified this session. LSCodec is believed to be arXiv 2410.15764 and APCodec arXiv 2402.10533 [K], but specs were not confirmed. I found nothing on a codec named "Penguins".
- The IRIS Codec and PR-Vocodec (LRAC winners) exact latency and FLOPs were not extracted. They are in the combined technical reports PDF linked above.

---

## 2. Compute: parameters, RTF on CPU / Apple Silicon / GPU; real-time on a laptop CPU at 10-20 ms frames?

### Takeaway
Lyra v2 and LRAC-class codecs (about 1-15M params, under 1 GFLOP/s) run comfortably in real time on a single phone or laptop core. Mimi runs on Apple Silicon via MLX and Rust/Candle, but only at 80 ms frames. Most 2025-2026 semantic codecs (150-850M params) report speed only on GPUs or "consumer CPUs" at large frames, so they cannot be assumed real-time at 10-20 ms on one laptop core.

### Cited Findings
- Lyra v2 on a Pixel 6 Pro: mean total of 0.525 ms per 20 ms frame, about 38x faster than real time; builds with Bazel 5.0.0 on Android, Linux, Mac and Windows — [V] [google/lyra](https://github.com/google/lyra)
- LRAC Track 1 budget of 700 MFLOP/s total and Track 2 budget of 2600 MFLOP/s are explicit "low-resource" targets — [V] [arXiv 2510.23312](https://arxiv.org/html/2510.23312v2)
- LRAC organizers: "Most SOTA high-resource codecs are one to two order of magnitudes more expensive than low-resource codecs in Track 1" — [V] [LRAC 2026 slides](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Slides-Challenge-Overview.pdf)
- VoCodec: 349.29M MACs/s at 30 ms latency — [V] [arXiv 2601.13055](https://arxiv.org/abs/2601.13055)
- Param counts from the FocalCodec-Stream table: EnCodec 15M, AudioDec 8M, HILCodec 11M, Mimi 82M, PAST 126M, FocalCodec-Stream 249M. RTF in that table was measured on a 1/8 H100 MIG slice (GPU), not CPU. Values were about 41-157 (higher is faster); HILCodec was the slowest of the streaming set at 41 — [V] [arXiv 2509.16195](https://arxiv.org/html/2509.16195v1)
- Mimi implementations: PyTorch (needs a GPU with about 24 GB, quantization unsupported), MLX (Mac and iPhone, tested on M3 MacBook Pro), Rust/Candle ("production", int8/bf16 weights, `rustymimi` Python bindings) — [V] [kyutai-labs/moshi](https://github.com/kyutai-labs/moshi)
- T-Mimi (Jan 2026) replaces Mimi's decoder with a transformer for real-time on-phone TTS, citing a transformer codec as needing about 1/7 the compute of a CNN codec at equal params — [V, snippet] [arXiv 2601.20094](https://arxiv.org/html/2601.20094v1)
- TS3-Codec: authors claim comparable or better quality than a convolutional streaming codec with about 12% of the computation and 77% of the bitrate. MACs were counted per second of audio, partly by hand — [V] [arXiv 2411.18803](https://arxiv.org/abs/2411.18803); [Interspeech 2025](https://www.isca-archive.org/interspeech_2025/wu25f_interspeech.html)
- ZipCodec: 842M params, claims "real-time single-stream inference on a consumer-grade CPU" at 160 ms frames. A search snippet cited RTF 1.33 and real time at batch 16, but this was not confirmed on the abstract page — [V for claim] [arXiv 2609.11642](https://arxiv.org/abs/2609.11642v1)
- TinyCall: real-time on a Raspberry Pi 3, ESP32 targeted — [V] [arXiv 2609.25379](https://arxiv.org/abs/2609.25379)
- StreamSE (a streaming enhancement module on a frozen causal low-frame-rate codec): int8 pipeline is real-time on one smartphone CPU core, using 76% of an 80 ms per-frame budget — [V, snippet] [arXiv 2610.37024](https://arxiv.org/html/2610.37024)
- "A High-Quality and Low-Complexity Streamable Neural Speech Codec with Knowledge Distillation" (Sept 2025) is another low-complexity streaming entry (not opened) — [V, title only] [arXiv 2509.13670](https://arxiv.org/pdf/2509.13670)

### Inferences
- On a modern laptop CPU, any codec under about 1 GFLOP/s (Lyra v2, LRAC-class, VoCodec, likely HILCodec and AudioDec) should run at 10-20 ms frames on one core with a large margin. Large transformers (Mimi at 82M, FocalCodec-Stream at 249M) need batching over 80 ms chunks to be efficient, and per-10 ms-frame execution would be inefficient or impossible.
- GPU-only RTF numbers (FocalCodec-Stream table) say nothing about single-core CPU feasibility. Treat them as irrelevant for a laptop call app.

### Gaps
- No independent single-core x86 or Apple Silicon RTF benchmarks were found for Mimi, HILCodec, AudioDec, FocalCodec-Stream or the LRAC winners.
- No measured (rather than analytic) latency for LRAC entries, since the challenge computed them analytically.

---

## 3. Quality evidence vs Opus (MUSHRA, ViSQOL, PESQ, POLQA, UTMOS) and honesty of comparisons

### Takeaway
Most neural-codec papers either do not compare against Opus at all, or compare against Opus at 6 kbps (its weakest point, often the MUSHRA anchor). The most credible large-scale data (LRAC 2025, 186,720 crowdsourced ratings) shows two things. First, low-resource neural codecs are "comparable" to high-resource ones at 6 kbps. Second, at 1 kbps they lag significantly, and there is a "transparency gap" in both quality and intelligibility. Objective metrics (PESQ, non-intrusive MOS predictors) are documented as unreliable for generative codecs.

### Cited Findings
- LRAC final rankings used crowdsourced MUSHRA-1S, DCR, ACR and DRT (intelligibility) tests, with **Opus at 6 kbps as the MUSHRA-1S anchor**. Objective metrics (SCOREQ, UTMOS, SHEET-SSQA, AE-CE, PESQ) were used only in development "because they may be unreliable for generative codecs" — [V] [arXiv 2510.23312](https://arxiv.org/html/2510.23312v2)
- LRAC findings: "High-resource codecs significantly outperform at ULBR [1 kbps]; low-resource codecs comparable at LBR [6 kbps]", in both clean and mild-noise/reverb conditions. There is a "transparency gap for low-resource codecs" affecting quality and intelligibility. Of the evaluation metrics, scoreq_ref correlated best (Pearson 0.87); "intrusive metrics (e.g., PESQ) can be unreliable for generative neural codecs"; and "clean looking spectrograms but non-intelligible speech" was observed — [V] [LRAC 2026 slides](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Slides-Challenge-Overview.pdf)
- FocalCodec-Stream table (UTMOS / dWER / speaker Sim, LibriSpeech): EnCodec 1.5 kbps at 1.58 / 8.08 / 93.8; AudioDec 1.6 kbps at 1.48 / 11.61 / 92.1; HILCodec 1.5 kbps at 2.86 / 6.65 / 95.4; Mimi 0.83 kbps at 3.44 / 4.77 / 96.6; FocalCodec-S 0.80 kbps at 3.85 / 3.68 / 97.0; non-streaming FocalCodec 0.65 kbps at 4.05 / 2.18 / 97.4. No Opus baseline, and no PESQ or STOI — [V] [arXiv 2509.16195](https://arxiv.org/html/2509.16195v1)
- Microsoft's 2022 RTC neural codec paper reported its 6 kbps model as "much better than Opus at 6 kbps" in crowd-sourced tests, on clean speech only — [V, snippet] [arXiv 2201.09429](https://arxiv.org/pdf/2201.09429). A 2024 RTC neural coding paper likewise found Opus at 6 kbps significantly below its codec — [V, snippet] [arXiv 2405.08417](https://arxiv.org/pdf/2405.08417)
- The original Lyra v2 blog compared Lyra v2 at 3.2/6/9.2 kbps against Opus at 6/10/14 kbps (Google's own MUSHRA) — [K] [Lyra V2 blog](https://opensource.googleblog.com/2022/09/lyra-v2-a-better-faster-and-more-versatile-speech-codec.html)
- ECC (June 2026), a learned entropy-coded speech codec, reports BD-rate reductions of 39.9% (ViSQOL) and 76.3% (PESQ) over "conventional and neural codec baselines", which are not named in the abstract — [V] [arXiv 2606.11631](https://arxiv.org/abs/2606.11631)

### Inferences
- "Beats Opus at 6 kbps" is a weak claim. Opus at 6 kbps is narrowband/SILK-only and widely used as the low anchor. A fair comparison for a call app is a neural codec at 6 kbps vs Opus at 12-16 kbps wideband, or vs Opus 1.5+ with NoLACE at 6-9 kbps. No paper found here does that.
- UTMOS and other non-intrusive MOS predictors reward clean-sounding output even when content is wrong. dWER and DRT are better at catching the "inaccurate" failure mode.

### Gaps
- No primary-source POLQA results for any open neural codec vs Opus were found.
- No independent comparison of Lyra v2 vs Opus 1.5/1.6 with NoLACE was found.
- The per-team MUSHRA numbers for LRAC exist only as charts in the slides (not text-extractable). An "outcomes paper" and an "objective metrics paper (47 metrics × 17 codecs)" were announced but not located.

---

## 4. Packet-loss robustness, noise and music handling, generalization, hallucination failure modes

### Takeaway
Almost no open neural codec ships with packet-loss concealment or FEC. LRAC explicitly deferred network resilience to future editions. The defining neural failure mode at low bitrate is **phoneme hallucination**: output that is clean-sounding but wrong, with substituted or suppressed phonemes such as /S/ vs /tS/. This is plausibly what "inaccurate" refers to. Noise and reverb robustness depends heavily on the training data.

### Cited Findings
- LRAC 2025 did not evaluate packet loss; network resilience is "left for future editions" — [V] [arXiv 2510.23312](https://arxiv.org/html/2510.23312v2)
- Phoneme hallucination (PH) is defined as a generative decoder inventing plausible phonemes when codes are too sparse ("clean-sounding but wrong"). It is linked to temporal decimation leaving too low a frame rate per phoneme. The reference codec shows PH at 187.5 bps. Language-model-driven losses reduce it better than semantic distillation — [V, snippet] [arXiv 2602.06213](https://arxiv.org/html/2602.06213)
- SPG-Codec: at ultra-low bitrates the bottleneck shifts from acoustic distortion to semantic loss. Whisper-style priors reduce hallucination and improve noise robustness — [V, snippet] [arXiv 2604.26296](https://arxiv.org/pdf/2604.26296)
- LRAC DRT findings: "Training for enhancement can degrade intelligibility": enhancement-capable codecs degraded intelligibility even in clean conditions. Sustained consonants degraded most in noise (-27.3), with an example of -87 DRT on /S/ "shoes" vs /tS/ "choose". At 1 kbps, "noise and speaker-morphing artifacts are more severe for low-resource codecs" — [V] [LRAC 2026 slides](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Slides-Challenge-Overview.pdf)
- LRAC: a team trained on clean speech only got the best clean MUSHRA but dropped to 4th-5th in noise/reverb. Lack of overlapping-speaker augmentation caused a gap of about 1.5 DMOS — [V] [LRAC 2026 slides](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Slides-Challenge-Overview.pdf)
- Speaker similarity drops for the smallest streaming codecs (AudioDec 92.1, EnCodec 93.8, vs FocalCodec-S 97.0) — [V] [arXiv 2509.16195](https://arxiv.org/html/2509.16195v1)
- Academic error-resilience work exists but is not in mainstream open codecs: [Towards Error-Resilient Neural Speech Coding (2022), arXiv 2207.00993](https://arxiv.org/pdf/2207.00993); [On Improving Error Resilience of Neural End-to-End Speech Coders (2024), arXiv 2406.08900](https://arxiv.org/pdf/2406.08900); [Error-Resilient Semantic Communication for Speech over Packet-Loss Networks (Dec 2025), arXiv 2512.08203](https://arxiv.org/pdf/2512.08203) — [V, titles/snippets]
- Music: SpectroStream is explicitly for 48 kHz stereo music at 4-16 kbps — [V] [arXiv 2508.05207](https://arxiv.org/html/2508.05207v1). Speech-only codecs (FocalCodec, Mimi, LRAC) are trained on and evaluated with speech — [V] [arXiv 2509.16195](https://arxiv.org/html/2509.16195v1), [arXiv 2510.23312](https://arxiv.org/html/2510.23312v2)

### Inferences
- In a neural call codec, a lost packet means a missing token frame. Without a trained PLC, the app must fall back on repetition or silence, or rely on an external neural PLC. The app's existing NACK + RS FEC + Opus DRED stack (Phase 5) would need re-engineering for any neural codec.
- Hallucination risk rises as bitrate falls and frame rate drops. At 3-6 kbps with 20 ms frames (Lyra v2 class) the risk is much lower than at 0.5-1 kbps with 12.5 Hz frames.

### Gaps
- No packet-loss evaluation was found for Lyra v2, Mimi, FocalCodec-Stream or LRAC entries.
- No systematic multilingual or tonal-language generalization data was gathered for the RTC-class codecs.

---

## 5. License, patents, maturity, C/C++ / ONNX / TFLite integrability, repo activity

### Takeaway
Licensing varies widely. Lyra (Apache-2.0) and Mimi (MIT/Apache code, CC-BY 4.0 weights) are permissive and have native C++ or Rust paths. Several research codecs carry non-commercial weights (EnCodec, AudioDec [K]) or are research-quality PyTorch only. Lyra is the only one with a production-style C++ library, but its bitstream is explicitly unstable.

### Cited Findings
- Lyra: Apache-2.0; C++ with Bazel 5.0.0; 4.0k stars, 370 forks, 83 open issues, 5 open PRs; no GitHub releases section; "API and bit-stream are not guaranteed to be stable" — [V] [google/lyra](https://github.com/google/lyra)
- Mimi/Moshi: code is MIT (Python/web) and Apache-2.0 (Rust); weights CC-BY 4.0; Rust/Candle production implementation; MLX for Apple; 11.6k stars, 1.1k forks, 732 commits — [V] [kyutai-labs/moshi](https://github.com/kyutai-labs/moshi)
- FocalCodec-Stream code and checkpoints are released at lucadellalib/focalcodec, with no license stated in the paper — [V] [arXiv 2509.16195](https://arxiv.org/html/2509.16195v1). ZipCodec code and checkpoints are released via [lucadellalib.github.io/zipcodec-web](https://lucadellalib.github.io/zipcodec-web/) — [V] [arXiv 2609.11642](https://arxiv.org/abs/2609.11642v1)
- LRAC baseline is open source in an ESPnet fork — [V] [arXiv 2510.23312](https://arxiv.org/html/2510.23312v2)
- NVIDIA LFSC is public in NeMo / HF — [V] [HF model card](https://huggingface.co/nvidia/Low-Frame-rate-Speech-Codec). License was not confirmed this session.
- TinyCall: no code repository linked — [V] [arXiv 2609.25379](https://arxiv.org/abs/2609.25379)
- SpectroStream: no released checkpoint found — [V, search] [arXiv 2508.05207](https://arxiv.org/html/2508.05207v1)
- EnCodec: code MIT, weights CC-BY-NC 4.0 (non-commercial) — [K] [facebookresearch/encodec](https://github.com/facebookresearch/encodec). DAC: MIT — [K] [descriptinc/descript-audio-codec](https://github.com/descriptinc/descript-audio-codec). AudioDec: CC-BY-NC — [K] [facebookresearch/AudioDec](https://github.com/facebookresearch/AudioDec). Stable Codec: Stability AI community license (commercial threshold) — [K] [Stability-AI/stable-codec](https://github.com/Stability-AI/stable-codec). SNAC: MIT — [K] [hubertsiuzdak/snac](https://github.com/hubertsiuzdak/snac)

### Inferences
- For a C++ app: Lyra v2 links directly as C++, though it requires Bazel and TFLite. Mimi can be wrapped via Rust FFI (Candle). Most other codecs need a PyTorch-to-ONNX export and an ONNX Runtime/Core ML runtime, which is non-trivial for streaming state (conv caches, KV caches).
- Non-commercial weights (EnCodec, AudioDec) rule them out for a product unless retrained.

### Gaps
- No patent analysis was found for any neural codec (Lyra/SoundStream may be covered by Google patents; not investigated).
- Last-commit dates were not visible in the fetched GitHub pages for Lyra or Moshi. Lyra is widely perceived as low-activity since 2022-2023, but this was not verified.
- [K] items above (EnCodec/AudioDec/Stable Codec/SNAC/DAC licenses) should be re-checked against the current LICENSE files.

---

## 6. Deployment in products

### Takeaway
No open-source *neural* end-to-end codec is clearly and verifiably deployed at scale in real-time calls as of late 2026. Opus (with small neural add-ons from 1.5/1.6) still carries most calls. Meta's MLow is deployed but is not an end-to-end neural codec. Lyra's and Satin's production status is contested or opaque.

### Cited Findings
- Meta MLow fully launched on Instagram and Messenger calls, rolling out on WhatsApp (June 2024) — [V, snippet] [Meta Engineering blog](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
- Microsoft (2021) claimed Satin was in use in Teams and Skype 2-way calls. A 2026 vendor blog says neither Lyra nor Satin has shipped in WebRTC: "interesting research; not WebRTC features you can flip on" (secondary source) — [V, snippet] [bloggeek.me](https://bloggeek.me/lyra-satin-webrtc-voice-codecs/); [CallSphere blog (2026)](https://www.callsphere.ai/blog/vw3e-webrtc-lyra-satin-codecs-ai-voice-2026)
- Lyra was originally positioned for Google Duo low-bandwidth calls — [V, snippet] [Google Open Source Blog (2021)](https://opensource.googleblog.com/2021/04/lyra-enabling-voice-calls-for-next-billion-users.html)
- Opus 1.5 (2024) and 1.6 (Dec 2025) added small neural modules, and Opus still carries most real-time calls (secondary source). The same source reports DRED model size reduced from 1,800 kB to 600 kB in Opus 1.6 (vendor-sourced, unverified) — [V, snippet] [Forasoft (Oct 2026)](https://www.forasoft.com/learn/audio-for-video/articles-audio/neural-audio-codecs-lyra-encodec-soundstream); [VoxBooster blog](https://voxbooster.com/blog/webrtc-audio-packet-loss-concealment-plc-statistics-2026/)
- Mimi is deployed in Kyutai's Moshi voice-chat demos and products (TTS/STT), not as a person-to-person call codec — [V] [kyutai-labs/moshi](https://github.com/kyutai-labs/moshi)
- SpectroStream is used in Magenta RT (live music generation), not calls — [V] [arXiv 2508.04651](https://arxiv.org/pdf/2508.04651)
- Cisco is driving low-resource codec research for Webex-type use (the LRAC challenge), and a 2026 keynote by Cullen Jennings covered internet codec requirements — [V, title] [LRAC 2026 keynote slides](https://crowdsourcing.cisco.com/lrac-workshop/2026/assets/files/2026-LRAC-Keynote-Slides-Cullen-Jennings-In-Search-of-Better-Audio-Codecs-Requirements-and-Constraints-for-Modern-Audio-Codecs-on-the-Internet.pdf)

### Inferences
- For this project (already using Opus with DRED, NACK and RS FEC), the pragmatic path is Opus 1.5/1.6 with LACE/NoLACE and DRED. A neural codec makes sense only for a dedicated ultra-low-bandwidth mode (under 6 kbps), where Lyra v2 (20 ms, Apache-2.0, C++) is the only mature drop-in. LRAC-class designs are the most promising next-generation option but have no packaged releases.

### Gaps
- No 2025-2026 primary source confirms current Lyra use in any Google product, Satin's current status, or MLow's WhatsApp completion.
- The HN, Reddit and Hydrogenaudio community discussions suggested in the brief were not reviewed within the tool budget.
