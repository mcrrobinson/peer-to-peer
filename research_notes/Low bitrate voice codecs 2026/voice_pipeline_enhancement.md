# Non-codec voice pipeline enhancement for low-bandwidth 1:1 calls (state as of Nov 2026)

Scope: neural PLC, bandwidth extension (BWE), noise suppression (NS), echo cancellation (AEC), jitter buffering, and generative/semantic ultra-low-bitrate approaches, for a C++ Opus 1.5 + miniaudio app with a 25-35 ms capture-to-playout target. Research budget was limited to about 20 searches and fetches, so several CPU and latency numbers could not be checked against primary sources. Those are listed under Gaps rather than guessed.

## Neural PLC: challenge results, FARGAN/Opus deep PLC, PLCMOS, other open models, CPU cost

### Takeaway
The cheapest high-quality neural PLC a small C++ project can ship today is the one already in libopus. Deep PLC uses the FARGAN vocoder, at about 600 MFLOPS (one fifth of LPCNet), and turns on at decoder complexity 5 or higher. The Microsoft/ICASSP challenge winners are mostly research systems without permissive code or weights. Their main lasting value is PLCMOS as an evaluation metric.

### Cited Findings
- Opus 1.5 introduced Deep PLC. The FARGAN vocoder uses pitch prediction to reach about 600 MFLOPS, one fifth of LPCNet. Deep PLC needs decoder complexity 5 or more at run time. — [Opus 1.5 demo page](https://opus-codec.org/demo/opus-1.5) (as summarised in search results)
- DRED first shipped in Opus 1.5 as an experimental extension. In Opus 1.6 (released 15 Dec 2025) the DRED model is not compatible with the 1.5 bitstream. A version mismatch produces no artefacts, but a decoder that cannot read the new version simply gets no DRED data. — [Opus 1.6 demo page](https://opus-codec.org/demo/opus-1.6)
- Opus 1.6 DRED changes:
  - Training adds a fourth-power error term to reduce over-smoothed, "slurred" low-bitrate speech.
  - Training mixes clean, noisy and reverberant speech.
  - Models shrank from about 1800 kB to about 600 kB through sparsity and bottleneck layers.

  — [Opus 1.6 demo page](https://opus-codec.org/demo/opus-1.6)
- Opus 1.6 BWE also extends the FARGAN wideband vocoder used for deep PLC and DRED decoding, so concealed or DRED-reconstructed speech can reach fullband. — [Opus 1.6 demo page](https://opus-codec.org/demo/opus-1.6)
- Interspeech 2022 Audio Deep PLC Challenge, final ranking among eligible models: Kuaishou 1st, Amazon 2nd, Alibaba and Oldenburg University tied 3rd, followed by Samsung, UCAS and Shenzhen University. The final score is the mean of normalised CMOS and word accuracy (WAcc). The top team's PLCMOS (4.28) was not the highest PLCMOS in the table, so ranking does not follow PLCMOS alone. — [Microsoft challenge results page](https://microsoft.com/en-us/research/academic-program/audio-deep-packet-loss-concealment-challenge-interspeech-2022/results); [Diener et al., arXiv 2204.05222](https://arxiv.org/abs/2204.05222v1)
- PLCMOS was introduced in that challenge as a data-driven metric that quickly estimates human ratings of PLC systems. — [arXiv 2204.05222](https://arxiv.org/abs/2204.05222v1); [ISCA archive](https://www.isca-archive.org/interspeech_2022/diener22_interspeech.html)
- ICASSP 2024 Audio Deep PLC Grand Challenge:
  - Teams 1024K and NWPU & ByteAudio shared first place.
  - 9 systems were evaluated, and 8 met the strict real-time requirement.
  - Systems could use at most 20 ms of look-ahead.
  - Ranking used crowd-sourced ITU-T P.804 scores plus speech-recognition accuracy.
  - 600 new loss traces were used, plus 200 from 2022.
  - A journal version appeared in IEEE Open Journal of Signal Processing (2025).

  — [arXiv 2402.16927](https://arxiv.org/html/2402.16927v1); [IEEE SPS challenge page](https://signalprocessingsociety.org/index%2ephp/publications-resources/data-challenges/icassp-2024-audio-deep-packet-loss-concealment-grand)

### Inferences
- The app already runs DRED, then FEC, then PLC through Opus. Upgrading to libopus 1.6 and setting decoder complexity ≥5 gets FARGAN PLC, the smaller and more robust DRED, and fullband concealment via BWE at no integration cost. Both peers must run the same DRED model version, because 1.5 and 1.6 DRED are mutually unreadable. Version-gate this during signalling.
- The 20 ms look-ahead cap in the 2024 challenge is close to the whole 25-35 ms budget. Challenge-style PLC with look-ahead would add to playout delay, while Opus's built-in PLC is causal.
- PLCMOS, from Microsoft's DNS/PLC tooling, is useful for offline regression testing of the jitter buffer and concealment chain.

### Gaps
- I found no measured single-core real-time factor for FARGAN PLC on a specific CPU. 600 MFLOPS is the only figure, and it comes from the summarised 1.5 page.
- Code and weight licences for the 2022 and 2024 challenge winners were not found. Most appear to be unreleased industrial systems (Kuaishou, Amazon, ByteDance), but that is unverified.
- Other open neural PLC models (e.g. PLCNet, FRN-based PLC) were not researched within budget.

## Neural bandwidth extension (send narrow/wideband, play fullband)

### Takeaway
Opus 1.6 ships an experimental blind wideband-to-fullband BWE (BBWENet, WASPAA 2025). It needs no side information, so it works on streams from any Opus encoder version, and it is only a decoder-side build and run-time flag. Diffusion-based BWE models (NU-Wave and similar) are far too heavy and high-latency for this budget.

### Cited Findings
- Opus 1.6 BWE generates 8-20 kHz content from wideband (0-8 kHz) speech "without any side information" and can enhance speech from any previous Opus version. — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6)
- To enable it: build with `--enable-osce`, enable it at run time (the `-enable_osce_bwe` option in the demo tool), and set decoder complexity ≥4. It applies only to SILK wideband speech with a 48 kHz decoder output. It never activates for super-wideband or fullband, and it does not replace hybrid-mode highband. — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6)
- BWE combined with NoLACE gives "good fullband speech at as low as 9 kb/s", similar to Opus 1.4 fullband at double the bitrate. — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6)
- The paper "A lightweight and robust method for blind wideband-to-fullband extension of speech" (arXiv 2412.11392) reports that Opus 1.5 plus blind BWE at 9 kb/s statistically ties EVS at 9.6 kb/s and matches Opus 1.4 at 18 kb/s. — [arXiv 2412.11392v4](https://arxiv.org/html/2412.11392v4)
- IETF mlcodec slides describe BWE as replacing the 16→48 kHz resampler. An earlier integration activated at complexity ≥4 with 48 kHz output on SILK-only WB or hybrid streams with PLC/DRED. The slides also warn that blind BWE produces *plausible*, not accurate, high bands. — [IETF 123 slides](https://datatracker.ietf.org/meeting/123/materials/slides-123-mlcodec-speech-enhancement-00); [IETF 126 slides](https://datatracker.ietf.org/meeting/126/materials/slides-126-mlcodec-speech-coding-enhancement-01)
- The Opus 1.6 page gives no latency or CPU figures for BWE. — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6)

### Inferences
- For a low-bandwidth mode, the encoder can cap bandwidth at WB (`OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND)`) at about 9-12 kb/s, and the receiver applies BWE and NoLACE on decode. This saves bits with no protocol change.
- Licence: libopus is BSD-3-Clause, and the model weights ship inside the libopus tree. Verify the licence text of the downloaded model tarball before relying on this.
- Because BWE replaces the resampler, its algorithmic latency is probably close to the resampler's (a few ms), but this is not confirmed.

### Gaps
- No published latency or CPU numbers for BBWENet, LACE or NoLACE were found within budget.
- AERO, NU-Wave 2 and other research BWE models were not researched. Based on general knowledge they are offline or diffusion models unsuitable for real time, but this is unverified here.

## Noise suppression: RNNoise, DeepFilterNet, GTCRN/ultra-light models, NVIDIA Maxine, Krisp

### Takeaway
For ≤10 ms added latency on one CPU core with a permissive licence, RNNoise 0.2 (BSD-3, 10 ms frames, about 40 MFLOPS) is the safe default. GTCRN-class models (about 33 MMACs/s, about 48K params) are higher quality and similarly cheap, but you need your own C/ONNX inference. DeepFilterNet 2/3 (MIT/Apache-2.0 code and weights, Rust with a C header via cbindgen) sounds better, but its default configuration adds about 40 ms of latency, which blows the 25-35 ms budget. NVIDIA Maxine needs an RTX or datacentre GPU. Krisp is commercial and closed.

### Cited Findings
- RNNoise:
  - Licence is BSD-3-Clause.
  - The GitHub repo is a convenience mirror, and the latest source lives on gitlab.xiph.org.
  - The training dataset was updated on 30 Jan 2025.
  - Since v0.1.1 the model format is a binary, machine-endian file.
  - The "little" model has the same size as the regular one but higher sparsity.
  - Builds support AVX2/SSE4.1 via `-march` or `--enable-x86-rtcd`.

  — [xiph/rnnoise GitHub](https://github.com/xiph/rnnoise)
- RNNoise 0.2 release notes cover improved training, SSE4.1/AVX2 optimisations, run-time CPU detection, and models trained only on public datasets. — [gitlab.xiph.org rnnoise tags](https://gitlab.xiph.org/xiph/rnnoise/-/tags); [Phoronix forum](https://Phoronix.com/forums/node/1457537)
- Older RNNoise complexity (2020, pre-0.2): 215 neurons, 88k weights, about 40 MFLOPS for 48 kHz mono, and 1.3% of an x86 CPU with unoptimised C. — [Valin, W3C ML workshop 2020](https://w3.org/2020/06/machine-learning-workshop/talks/rnnoise_neural_speech_enhancement_and_the_browser.html)
- DeepFilterNet:
  - All code and model weights are dual-licensed MIT or Apache-2.0.
  - It ships a LADSPA plugin for real-time noise suppression with a PipeWire filter-chain example.
  - The repo includes `cbindgen.toml`, which suggests C header generation for the Rust library.
  - The prebuilt `deep-filter` binary supports only 48 kHz.
  - Repo activity: 15 open issues and 47 open PRs, with no release dates visible.

  — [Rikorose/DeepFilterNet](https://github.com/Rikorose/DeepFilterNet)
- DeepFilterNet latency and speed:
  - The default configuration uses 48 kHz, 20 ms windows, a 10 ms hop and a 2-frame lookahead, giving 40 ms overall latency.
  - The single-threaded real-time factor (RTF) is 0.19 on an i5-8250U.
  - DFN3 scores PESQ 3.17 and STOI 0.944 on VCTK/DEMAND.

  — [DeepFilterNet: Perceptually Motivated Real-Time SE, arXiv 2305.08227](https://arxiv.org/pdf/2305.08227)
- The original DeepFilterNet paper says the framework supports 5-30 ms STFT windows, with a minimum latency of 5 ms using a 5 ms window and no lookahead, at the cost of 250 Hz frequency resolution. — [arXiv 2110.05588](https://arxiv.org/pdf/2110.05588)
- DPDFNet (Dec 2025) boosts DeepFilterNet2 with a dual-path RNN. Its arXiv page carries a CC BY-NC-ND 4.0 licence, which covers the paper, not necessarily the code. — [arXiv 2512.16420](https://arxiv.org/html/2512.16420v2)
- A community MLX port of DFN3 reports network-only RTF of about 0.036-0.040 on CPU, measured on an Apple M5 Pro. — [HF aufklarer/DeepFilterNet3-MLX](https://huggingface.co/aufklarer/DeepFilterNet3-MLX)
- GTCRN (ICASSP 2024): the official repo reports 48.2K params and 33.0 MMACs/s, revised from the paper's 23.7K params and 39.6 MMACs/s. A Rust port lists 48.8K params and 33.0 MMACs/s. — [GTCRN docs/repo](https://docsearch.algolia.com/mcp/docs/repo/xiaobin-rong/gtcrn); [HF svod port](https://huggingface.co/vpermilp/gtcrn)
- Successors to GTCRN:
  - UL-UNAS (2025) targets about 30 MMACs.
  - CoFi-Lite (arXiv 2607.10142, 2026) beats GTCRN at 40.26% of its complexity.

  — [UL-UNAS arXiv 2503.00340](https://arxiv.org/html/2503.00340v2); [CoFi-Lite arXiv 2607.10142](https://arxiv.org/pdf/2607.10142)
- Ultra-low-latency speech enhancement work (2024) explores sub-5 ms algorithmic latency. — [arXiv 2409.10358](https://arxiv.org/html/2409.10358v1)
- NVIDIA Maxine AFX SDK:
  - Offers noise removal, room echo removal and a combined mode.
  - Is accelerated on RTX GPUs with Tensor Cores. On Linux it supports datacentre GPUs (T4, V100, A100, A10, A30).
  - NVIDIA's own guide points CPU-only and cross-platform RTC deployments to Krisp instead.

  — [NVIDIA MAXINE-AFX-SDK GitHub](https://github.com/NVIDIA/MAXINE-AFX-SDK); [NVIDIA AFX Windows deployment guide](https://docs.nvidia.com/maxine/afx/latest/WindowsAFXSDK/ReleaseReadiness.html)
- Krisp SDK (2020 product sheet, possibly outdated): about 15 ms latency impact and 8-55 MB RAM/storage depending on the model. It is commercial and closed-source. — [Krisp SDK PDF (Wayback 2020)](https://webcf.waybackmachine.org/web/20200808123722/https://krisp.ai/KrispSDK.pdf)

### Inferences
- RNNoise fits the existing 10 ms Opus/AEC framing directly (480 samples at 48 kHz). Its algorithmic delay is small, and it is BSD and plain C, so it is the lowest-risk drop-in.
- GTCRN at 16 kHz, about 33 MMACs/s, runs far under 1% of a modern core. It has to run through ONNX Runtime or a hand port. Check the GTCRN repo licence before shipping, since it was not verified here.
- DeepFilterNet's 40 ms default violates the latency budget. A custom low-latency retrain (5-10 ms window, no lookahead) is possible per the 2022 paper, but that is a training project, not an integration.

### Gaps
- No primary source gave GTCRN's code or weight licence, or its algorithmic latency (likely 16 ms window / 8 ms hop, unverified).
- I found no source with RNNoise 0.2's exact release date or AVX2 CPU figures.
- I did not reach the DNS Challenge 5 (ICASSP 2023) results within budget.
- Krisp's current (2026) latency, CPU and pricing were not found.

## Echo cancellation: WebRTC AEC3 and webrtc-audio-processing packaging, SpeexDSP, neural AEC, macOS VoiceProcessingIO

### Takeaway
WebRTC AEC3 through freedesktop's webrtc-audio-processing (v2.0, Jan 2025, based on WebRTC M131) is still the best permissive DSP AEC. Most "buggy AEC" reports come from integration mistakes, not from AEC3 itself:
- calling `set_stream_delay_ms()` incorrectly or not before every capture frame
- frames that are not 10 ms
- render and capture calls on mismatched threads or clocks

Neural AEC (DeepVQE) is state of the art, but Microsoft has not released official code. On macOS, VoiceProcessingIO gives a free system AEC, at the cost of ducking other apps' audio and adding latency.

### Cited Findings
- WebRTC AudioProcessing v2.0 was announced in January 2025 by the PulseAudio/freedesktop project. Its code is bumped to WebRTC M131. — [pulseaudio-discuss announce](https://lists.freedesktop.org/archives/pulseaudio-discuss/2025-January/032490.html); [freedesktop project page](https://www.freedesktop.org/software/pulseaudio/webrtc-audio-processing/)
- The upstream API says to call `apm->set_stream_delay_ms(delay_ms)` before `ProcessStream()`, on the same thread. — [WebRTC audio_processing.h](https://webrtc.googlesource.com/src/+/main/api/audio/audio_processing.h)
- The Rust wrapper (2.0.4) notes that the C++ library "wants us to set this before every process_capture_frame() call in many cases (Full AEC3 with custom delay, Mobile AECM)". — [docs.rs webrtc-audio-processing 2.0.4 lib.rs](https://docs.rs/crate/webrtc-audio-processing/2.0.4/source/src/lib.rs)
- AEC3 can disable its internal render delay controller and estimator and instead use an external delay estimate passed via `SetAudioBufferDelay`. Commits also redesigned the "delay headroom". — [WebRTC commit 8f32b6c](https://webrtc.googlesource.com/src//+/8f32b6c18c18b280967569fdfd3252ba6a942124); [WebRTC commit 9249fbf](https://webrtc.googlesource.com/src/+/9249fbf3a6b416993578fc36375db93f2ec70d36)
- Pure-Rust AEC3 ports exist (the `aec3` crate). — [docs.rs aec3](https://docs.rs/crate/aec3/0.2.0)
- DeepVQE (Interspeech 2023, Microsoft):
  - A joint AEC, NS and dereverberation CNN+RNN.
  - State of the art on the ICASSP 2023 AEC Challenge non-personalised test sets, though it was not entered as a competitor.
  - DeepVQE-S is real-time on low-end devices and is deployed in Teams for "hundreds of millions" of users.
  - There is no official code release.

  — [arXiv 2306.03177](https://arxiv.org/abs/2306.03177v1); [ISCA Interspeech 2023](https://www.isca-archive.org/interspeech_2023/ristea23_interspeech.html)
- The ICASSP 2023 AEC Challenge (the 4th) added a personalised track and cut the allowed algorithmic plus buffering latency to 20 ms. — [arXiv 2309.12553](https://arxiv.org/html/2309.12553v1)
- LocalVQE, a third-party DeepVQE derivative, handles 16 kHz joint AEC/NS/dereverberation. It has about 1.3M params, a claimed 1-2 ms CPU time per frame, and weights trained on DNS 2023 and AEC challenge data. These details are unverified beyond its Hugging Face page. — [HF LocalVQE](https://huggingface.co/Trondtempia/LocalVQE)
- EchoFree (arXiv 2508.06271, 2025) is an ultra-lightweight neural AEC. — [arXiv 2508.06271](https://arxiv.org/pdf/2508.06271)
- macOS VoiceProcessingIO:
  - Developers report it lowers (ducks) other apps' audio, and that disabling the AGC property did not stop the volume reduction.
  - It is expected to add latency compared with RemoteIO.
  - There are reports of gain and volume trouble, bass loss, and a 2024 thread asking whether it runs at 22 kHz internally.

  — [Apple forum 93995](https://developer.apple.com/forums/thread/93995); [Apple forum 664346](https://developer.apple.com/forums/thread/664346); [Apple forum 733733](https://developer.apple.com/forums/thread/733733); [coreaudio-api 2024-Nov](https://lists.apple.com/archives/coreaudio-api/2024/Nov/msg00000.html); [coreaudio-api 2020-Jan](https://lists.apple.com/archives/coreaudio-api/2020/Jan/msg00001.html)
- Apple documents a "Configuring ducking of other audio" section for the Voice I/O unit. Its contents were not retrieved. — [Apple audio-unit-voice-i-o docs](https://developer.apple.com/documentation/audiotoolbox/audio-unit-voice-i-o.md)

### Inferences
- Likely causes of the app's "buggy" AEC, to check in order:
  - (a) The render (far-end) path must be fed with `ProcessReverseStream` in exact 10 ms chunks at the *same* rate as the capture side, and what is fed must be the audio actually sent to the speaker, after the jitter buffer and mixing.
  - (b) With miniaudio duplex, use one duplex callback so capture and playback share a clock. With separate devices, clock drift breaks AEC3's delay estimator.
  - (c) Set the stream delay to roughly the sum of the playback and capture buffer latencies before every `ProcessStream`, or leave it at 0 and let AEC3's estimator work, but stay consistent.
  - (d) Do not run AGC1 analog mode without real mic gain control. Prefer AGC2.
  - (e) Keep the NS and AEC order inside the APM rather than inserting RNNoise *before* the APM. RNNoise is non-linear and breaks the echo path.
- If RNNoise or GTCRN is adopted, run it *after* the AEC3 capture output, on the near-end signal.
- On macOS, VoiceProcessingIO is the pragmatic AEC, but it replaces miniaudio's CoreAudio backend for the call path. The likely approach is a dedicated AUHAL/VPIO path, with ducking control via `kAUVoiceIOProperty_OtherAudioDuckingConfiguration` (macOS 14+, from prior knowledge, unverified here).

### Gaps
- The full webrtc-audio-processing 2.0 changelog could not be fetched (403), so 2.x API breaks (e.g. the switch to an `AudioProcessing::Config` builder and the abseil dependency) were not confirmed. I found no 2.1/2.2 release info for 2025-2026.
- SpeexDSP AEC (MDF) was not researched within budget. Its licence is BSD-style per general knowledge, and quality is generally reported as below AEC3, but this is unsourced.
- I found no official open-source DeepVQE, and no numeric CPU figures for DeepVQE-S.

## Jitter buffers: WebRTC NetEq and adaptive playout

### Takeaway
NetEq's current design:
- relative arrival delay measured against a resettable reference packet
- a 2-second packet arrival history window
- a target delay from the DelayManager
- accelerate and decelerate time-stretching when the filtered buffer level drifts from target
- an acceleration threshold set to max(target, max arrival delay in history), which avoids accelerating right after an underrun

These are well-proven ideas to copy into a custom adaptive buffer.

### Cited Findings
- NetEq defines relative arrival delay against the first received packet, treated as zero delay. The reference can be reset to avoid clock drift. — [NetEq API neteq.h](https://webrtc.googlesource.com/src/+/lkgr/api/neteq/neteq.h)
- The newer design keeps a packet arrival history, windowed to 2 s by default, and estimates playout delay from the gap between the current playout timestamp and the earliest packet in the history. The acceleration threshold is max(target delay, max packet arrival delay in history). — [NetEq g3doc](https://webrtc.googlesource.com/src/+/HEAD/modules/audio_coding/neteq/g3doc/index.md)
- The decision logic compares the filtered buffer level with the target delay and accelerates or decelerates the sync buffer. — [NetEq g3doc](https://chromium.googlesource.com/external/webrtc/+/master/modules/audio_coding/neteq/g3doc/index.md)
- A webrtcHacks article (June 2025) explains NetEq's evolution, including the 2022 decision-logic change. It was not fetched. — [webrtcHacks NetEq](https://webrtchacks.com/how-webrtcs-neteq-jitter-buffer-provides-smooth-audio/)
- DelayManager source. — [delay_manager.h](https://webrtc.googlesource.com/src/+/dddbbebe2ba7ff77093198efaa8d66800bb2ee55/modules/audio_coding/neteq/delay_manager.h)

### Inferences
- With a 25-35 ms end-to-end target, the jitter buffer budget is only about 10-20 ms. That implies 10 ms Opus frames, quantile-based target delay (NetEq uses a high quantile of the arrival-delay histogram), and fast reaction through time-stretch rather than bulk discards.
- DRED makes running the buffer "lean" more viable, because late packets become losses that DRED recovers.

### Gaps
- Recent (2024-2026) academic adaptive-playout papers, such as RL- or ML-based playout control, were not researched within budget.

## Generative/semantic ultra-low-bitrate (<1 kbps) speech for calls

### Takeaway
Research systems now report intelligible, natural-sounding speech at about 80 bps (STCTS) and good quality around 1.5 kbps (SACodec, SPG-Codec). None has been shown to meet a 25-35 ms real-time latency budget, and the text-based ones need sentence- or word-level buffering. Risks include hallucination (wrong words), loss of paralinguistics, and voice-cloning or spoofing concerns. They are practical only as an emergency fallback, not as the main call path.

### Cited Findings
- STCTS (arXiv 2512.00451, Nov/Dec 2025) splits speech into text (about 70 bps), prosody keyframes (0.7-14 bps) and a one-time timbre embedding, for about 80 bps total. It claims 75x lower bitrate than Opus at 6 kbps and 12x lower than EnCodec at 1 kbps, with NISQA MOS above 4.26 on LibriSpeech. It does not establish real-time latency. — [arXiv 2512.00451](https://arxiv.org/html/2512.00451v2)
- SACodec (AAAI) reports better reconstruction than baselines at 1.5 kbps. — [AAAI SACodec](https://ojs.aaai.org/index.php/AAAI/article/download/40308/44269)
- SPG-Codec (arXiv 2604.26296, 2026) uses frozen semantic priors (HuBERT, Whisper) at about 1.5 kbps and reduces WER by up to about 10% relative. — [arXiv 2604.26296](https://arxiv.org/abs/2604.26296)
- EG-GRVQ (arXiv 2603.01476, 2026) builds on Mimi for its causal, low-latency design. — [arXiv 2603.01476](https://arxiv.org/html/2603.01476v1)
- A semantic compression approach for ultra-low-bandwidth voice communication (arXiv 2509.15462). — [arXiv 2509.15462](https://arxiv.org/pdf/2509.15462)
- In the Opus world, the IETF mlcodec work and Opus 1.6 DRED/BWE reach fullband speech at about 9 kb/s, plus DRED redundancy at very low side-channel bitrates. — [Opus 1.6 demo](https://opus-codec.org/demo/opus-1.6); [IETF 126 mlcodec slides](https://datatracker.ietf.org/meeting/126/materials/slides-126-mlcodec-speech-coding-enhancement-01)

### Inferences
- An ASR-to-TTS chain inherently adds at least one word of latency (hundreds of ms) and can substitute words silently, which is worse than audible loss for a call.
- Neural codec approaches (Mimi-style, about 1.1 kbps at 12.5 Hz frames) are causal but use 80 ms frames, which exceeds the 25-35 ms target.
- For this app, the realistic low-bandwidth floor is Opus SILK-WB at about 6-9 kb/s with BWE, NoLACE and DRED.

### Gaps
- No source confirmed real-time streaming latency or CPU for any sub-1 kbps system.
- Licences for STCTS, SACodec and SPG-Codec code and weights were not checked.
- No practitioner reports (HN, Reddit) on deploying such systems in calls were found within budget.
