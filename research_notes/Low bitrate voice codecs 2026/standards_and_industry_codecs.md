# Standards-body and proprietary/industry voice codecs vs Opus (as of Nov 2026)

Scope: 1:1 low-latency P2P call app in C++ (Linux now, macOS later). The question is which non-Opus codecs exist, what the big products actually ship, and whether a small independent app can use any of them.

Research notes: about 19 tool calls. Items marked "[unverified background]" come from the researcher's prior knowledge and were NOT confirmed by a source fetched in this session. The report writer should treat them as such or drop them.

---

## 1. 3GPP codecs: EVS, IVAS, and post-IVAS / AI codec work

### Takeaway
EVS and IVAS are mature, high-quality, low-delay telecom codecs, and IVAS reached real-IMS-network calls at MWC 2026. Both are patent-pooled through Via LA and have no permissively licensed implementation, which makes them impractical for a small independent OTT app. 3GPP's only AI-codec activity is a Release 20 study and work item on ultra-low-bitrate speech for GEO satellite voice. There is no general "6G AI codec" yet.

### Cited Findings
- **IVAS bitrates:** 13.2, 16.4, 24.4, 32, 48, 64, 80, 96, 128, 160, 192, 256, 384 and 512 kbps — [3GPP IVAS article, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026)
- **IVAS sample rates:** 8 kHz (EVS-interoperable coding only), 16, 32 and 48 kHz — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026)
- **IVAS delay:** algorithmic delay of 38 ms or less — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026)
- **IVAS formats:** stereo, binaural, 5.1 to 7.1.4, Ambisonics up to 3rd order, MASA, objects, OSBA/OMASA, and head-tracked binaural rendering — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026)
- **IVAS system features:** DTX/CNG, jitter buffer management, RTP payload format and SDP — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026)
- **IVAS Release 19:** adds fixed-point reference C code that is bit-exact for EVS mono (ETSI TS 126 251 v19.0.0, Jan 2026), and a new non-bit-exact conformance method for floating-point implementations — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026); [ETSI TS 126 251 v19.0.0](https://etsi.org/deliver/etsi_ts/126200_126299/126251/19.00.00_60/ts_126251v190000p.pdf)
- **IVAS characterization:** TR 26.997 reports subjective tests in 13 labs, with more than 1,000 listeners and 9 languages — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026); [ETSI TR 126 997 v19.0.0](https://etsi.org/deliver/etsi_tr/126900_126999/126997/19.00.00_60/tr_126997v190000p.pdf)
- **IVAS deployment status:** MWC Barcelona 2026 had "the first IVAS calls over real 3GPP IMS networks". The article calls IVAS "ready for deployment now" but names no operators or commercial devices. It is authored by member companies (Ericsson, vivo), so it reads as promotional — [3GPP, Jun 2026](https://www.3gpp.org/technologies/ivas-06-2026)
- **Spec corrections:** a Feb 2026 CR to TS 26.253 fixes mismatches between the algorithm description and the source code. It warns that implementers "may be confused and incorrectly implement" IVAS — [3GPP S4-260298 draft CR](https://www.3gpp.org/ftp/Meetings_3GPP_SYNC/SA4/Inbox/Drafts/Audio/Draft%20S4-260298%20CR26253-0032R1.docx)
- **IVAS lineage:** IVAS extends the EVS mono codec — [Nokia IVAS page](https://www.nokia.com/multimedia/audio/technology-and-standards/ivas-codec/); [Fraunhofer IIS IVAS](https://www.iis.fraunhofer.de/en/ff/amm/communication/ivas.html)
- **EVS/IVAS licensing:**
  - The Via Licensing Alliance "Voice Codec" pool covers EVS and IVAS. It replaces MPEG LA's earlier EVS pool, and patents can also be licensed bilaterally — [ipfray on Via LA voice codec pool](https://ipfray.com/?p=1103); [DCD on Via LA pool expansion](https://www.datacenterdynamics.com/en/product-news/via-licensing-alliance-expands-voice-codec-program-with-new-licensee-new-licensors-the-comprehensive-pool-rate-structure/); [ITWeb on MPEG LA EVS pool](https://www.itweb.co.za/article/mpeg-la-facilitating-development-of-enhanced-voice-services-patent-pool-licence/KrxP3jqBY6wMA2ye)
  - Named licensors include Dolby, ETRI, Huawei, JVCKenwood and NTT — [ipfray](https://ipfray.com/?p=1103)
  - EVS was a joint candidate from 12 companies, including Fraunhofer, Huawei, Nokia, NTT and DOCOMO, licensed under the ETSI IPR (FRAND) policy — [Fraunhofer IIS patent licensing](https://www.iis.fraunhofer.de/en/ff/amm/lizenz/patent.html)
- **EVS vs Opus, published evidence (older):**
  - A Nokia Bell Labs subjective test (c. 2015) compared EVS with Opus, AMR and AMR-WB on clean and noisy speech and on mixed content — [Nokia Bell Labs](https://www.nokia.com/bell-labs/publications-and-media/publications/subjective-quality-evaluation-of-the-3gpp-evs-codec/)
  - An Interspeech 2016 paper compared EVS native and channel-aware modes with Opus (13.2 kbps CBR). EVS channel-aware mode beats native mode at high frame-erasure rates — [Interspeech 2016, Ramo et al.](https://www.isca-archive.org/interspeech_2016/ramo16_interspeech.pdf)
  - OpenACE (2024) is an open benchmark comparing Opus, EVS, LC3 and LC3+ with objective metrics — [arXiv 2409.08374](https://arxiv.org/html/2409.08374v2)
  - EVS AMR-WB-IO improves speech quality, offers bandwidth up to 20 kHz, and improves jitter and packet-loss handling — [Rohde & Schwarz, 2023](https://www.rohde-schwarz.com/at/loesungen/kritische-infrastrukturen/mobile-network-testing/stories-insights/article-evs-amr-wb-io-speech-quality-improvements_256507.html)
- **Post-IVAS / AI codec work in 3GPP:**
  - TR 26.940, "Study on Ultra Low Bit rate Speech Codecs" (Release 20), covers AI-based codecs, including noise-suppression effects and a complexity analysis of the DAC neural codec — [TR 26.940 v1.0 (Rel-20, 2026-09)](https://www.3gpp.org/ftp/specs/PDF/2026-09/Rel-20/26_series/26940-k10.pdf); [early draft](https://www.3gpp.org/ftp/tsg_SA/WG4_CODEC/TSGS4_134_Dallas/Docs/TR26.940-V0.5.0_cl.docx)
  - The study's motivation: the lowest existing 3GPP codec rate is AMR-NB at 4.75 kbps, and the target is voice over GEO satellite — [TR 26.940 draft v0.2.0](https://www.3gpp.org/ftp/Meetings_3GPP_Sync/SA4/Inbox/Drafts/Audio/TR26.940-V0.2.0_rm.docx)
  - A follow-on work item for a ULBC codec for Voice over GEO was reportedly approved as SP-260696. This comes from a search summary of SA TdocsByAgenda and was not fetched directly — [3GPP SA Tdocs by agenda](https://www.3gpp.org/ftp/meetings_3gpp_sync/SA/TdocsByAgenda.htm)
  - Release 20 is the 6G study phase, and 6G specifications are expected in Release 21 — [Qualcomm on Rel-20](https://www.qualcomm.com/news/onq/2025/06/3gpp-release-20-completing-5g-advanced-evolution-preparing-for-global-6g-standardization); [arXiv 2506.11828](https://arxiv.org/pdf/2506.11828)

### Inferences
- IVAS's 38 ms algorithmic delay is worse than Opus's (about 26.5 ms default), and IVAS's lowest rate is 13.2 kbps. For 1:1 mono voice, IVAS adds nothing over EVS except spatial formats.
- A small app would need a Via LA pool licence or bilateral licences to ship EVS or IVAS. The 3GPP reference C code is downloadable, but that does not grant patent rights. This rules them out unless the app interworks with VoLTE/IMS.
- A 3GPP AI ULBC codec for satellite will not be a finished spec before 2027 or later. It will probably be patent-pooled too, so it is irrelevant to the near-term app.
- [unverified background] EVS runs 5.9 to 128 kbps (5.9 VBR is the lowest), with about 32 ms algorithmic delay (20 ms frames) and an AMR-WB-interoperable mode. It also has a "channel-aware" 13.2 kbps mode with partial redundancy. Check against 3GPP TS 26.441/26.445.
- [unverified background] No mainstream permissively licensed EVS codec exists. FFmpeg has no native EVS. Some GitHub mirrors of the 3GPP reference code exist but carry no patent grant.

### Gaps
- Via LA pool royalty rates for EVS/IVAS and whether there is a free tier for small volumes: not found.
- Named commercial IVAS operator launches or handsets in 2026: none found. The 3GPP article names none.
- No independent 2024-2026 listening test of EVS vs modern Opus 1.5/1.6 (with LACE/NoLACE/DRED) was found.
- Whether SP-260696 approval was confirmed, and its timeline: not fetched directly.

---

## 2. LC3 and LC3plus (Bluetooth LE Audio / ETSI TS 103 634)

### Takeaway
LC3plus has very low delay (2.5 and 5 ms frames), and ETSI recommends it for DECT and VoIP. Google's liblc3 implements LC3 and LC3plus (including High-Resolution mode) under Apache-2.0 and builds on Linux. Apache-2.0 covers the code, but the patents are separate: Fraunhofer licenses LC3plus patents directly and only HR-mode-only use is stated as royalty-free. For P2P VoIP it is technically attractive for latency and patent-encumbered in practice.

### Cited Findings
- **liblc3:**
  - Apache-2.0. Implements LC3 (Bluetooth SIG, LE Audio) and LC3 Plus (ETSI TS 103 634) — [github.com/google/liblc3](https://github.com/google/liblc3)
  - Adds LC3plus 2.5 ms and 5 ms frame durations and High-Resolution mode at 48/96 kHz. Both can be disabled at build time (`LC3_PLUS=0`, `LC3_PLUS_HR=0`) — [github.com/google/liblc3](https://github.com/google/liblc3)
  - Builds on Linux (GCC/Meson), Android NDK, WASM and Zephyr, with a Python wrapper. Bluetooth-qualified as part of Google Fluoride (QDID 194161). The README says nothing about patents — [github.com/google/liblc3](https://github.com/google/liblc3)
  - FFmpeg gained liblc3 encode/decode wrapper patches in March 2024 — [FFmpeg-devel](https://ffmpeg.org/pipermail/ffmpeg-devel/2024-March/324749.html)
- **LC3plus origin and licensing:**
  - Co-developed by Fraunhofer IIS and Ericsson and standardized by ETSI as TS 103 634. Fraunhofer licenses its related patents directly — [Fraunhofer IIS patent licensing](https://www.iis.fraunhofer.de/en/ff/amm/lizenz/patent.html)
  - Fraunhofer's licensing sheet (Dec 2021) says use limited to High-Resolution mode (clause 5.8 of TS 103 634) is royalty-free, with 5-year licence terms. Contact: lc3-licensing@iis.fraunhofer.de — [Fraunhofer LC3plus Licensing PDF](https://www.iis.fraunhofer.DE/content/dam/iis/en/img/ff/Audio/patent-lizenz/Fraunhofer-LC3plus-Licensing.pdf)
- **VoIP suitability:** ETSI TC STQ recommends LC3plus for global deployment in DECT and VoIP — [Fraunhofer LC3plus brochure](https://www.digitalmedia.fraunhofer.de/content/dam/dcinema/en/documents/ibc2020/FraunhoferIIS_Product-Brochure_LC3plus.pdf)
- **Comparison data:** OpenACE compares LC3/LC3+ against Opus and EVS across bitrates with objective metrics — [arXiv 2409.08374](https://arxiv.org/html/2409.08374v2)

### Inferences
- LC3plus at 5 ms or 2.5 ms frames gives single-digit-ms codec delay, far lower than Opus's default 20 ms frame plus 6.5 ms lookahead. But Opus CELT mode at 2.5/5 ms frames is also available royalty-free. The latency edge over Opus is real but smaller than it looks.
- LC3 and LC3plus are transform codecs tuned for about 16 kbps and up. They are not low-bitrate speech codecs, and below about 16 to 24 kbps they lose to Opus SILK/hybrid and to MLow.
- Patent risk: Apache-2.0 on liblc3 grants only Google's own patents. Fraunhofer and Ericsson (and Bluetooth SIG membership terms for LC3) are separate. A small app shipping LC3plus normal-resolution mode should get a Fraunhofer licence.
- [unverified background] LC3 uses 7.5/10 ms frames at 8 to 48 kHz and is roughly 16 to 345 kbps per channel. LC3plus adds PLC improvements and robustness tools. Check against the Bluetooth LC3 spec and ETSI TS 103 634.

### Gaps
- Current (2025-2026) Fraunhofer LC3plus royalty rates for non-HR mode: not found.
- No published MUSHRA comparing LC3plus to Opus at matched low bitrates (16 to 32 kbps) was found in this session.

---

## 3. What major products actually use (in-house and proprietary codecs)

### Takeaway
At the low end, the big platforms have mostly moved to proprietary codecs: Meta MLow (CELP-based) and Microsoft Satin (AI-assisted). Cisco runs a neural codec that switches in under heavy loss. Google stays on open Opus plus RED, with Lyra only in Duo. Discord uses Opus with Krisp. Apple uses the AAC-ELD/LD family natively and Opus for FaceTime-on-web. Nearly every quality claim is self-reported. None of the proprietary codecs (MLow, Satin, Webex AI Codec, Agora Nova) is available for a third party to license or use. Lyra (Apache-2.0) and Agora SOLO (open source) are the exceptions.

### Cited Findings

#### Meta MLow (June 2024)
- **Design:**
  - Built on CELP with improved excitation generation, quantization and coding, using split-band coding and a range coder — [Meta Engineering, 13 Jun 2024](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
  - Delivers super-wideband audio at 32 kHz sampling — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
- **Claims (self-reported):**
  - "Two times better" than Opus at 6 kbps: POLQA MOS 3.9 vs 1.89 (Opus). At 6 kbps Opus falls to narrowband (0 to 4 kHz) — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
  - About 10% lower compute than Opus — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
  - Parity with Opus at about 25 kbps — [InfoQ](https://www.infoq.com/news/2024/08/meta-mlow-audio-codec)
- **Packet loss:** lower bitrate leaves budget for FEC. Meta demoed MLow at 14 kbps with 30% loss and says Opus needs at least 19 kbps to carry in-band FEC at 10% loss — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
- **Deployment:** fully launched on Instagram and Messenger calls and rolling out to WhatsApp (as of June 2024) — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/); [TechCrunch](https://techcrunch.com/2024/06/13/whatsapp-add-new-features-to-the-calling-experience-including-support-for-32-person-video-calls)
- **Not disclosed:**
  - Frame size, algorithmic latency and licensing or open-source status — [Meta Engineering](https://engineering.fb.com/2024/06/13/web/mlow-metas-low-bitrate-audio-codec/)
  - Which Opus version was compared. Critics note that newer Opus (1.5 LACE/NoLACE) improved low-bitrate quality — [InfoQ](https://www.infoq.com/news/2024/08/meta-mlow-audio-codec)

#### Microsoft Satin (Teams/Skype, 2021)
- **Bitrates and bandwidth:**
  - "AI-powered" codec with "great audio quality at a bitrate as low as 6 kbps" — [Microsoft Teams blog](https://techcommunity.microsoft.com/t5/microsoft-teams-blog/satin-microsoft-s-latest-ai-powered-audio-codec-for-real-time/ba-p/2141382)
  - Wideband voice at 6 to 36 kbps, with full-band stereo music planned from 17 kbps at 48 kHz (2021 figures) — [Wikipedia: Satin](https://en.wikipedia.org/wiki/Satin_(codec)); [InfoQ 2021](https://www.infoq.com/news/2021/02/microsoft-satin-coded-ai/)
- **Deployment:** used for all two-party Teams and Skype calls as of February 2021 — [Wikipedia: Satin](https://en.wikipedia.org/wiki/Satin_(codec)); [UC Today](https://www.uctoday.com/collaboration/microsoft-extends-ai-powered-satin-codec-rollout/)
- **Still in use:** a Microsoft Q&A thread shows the Teams Call Health panel reporting SATIN as the receive codec — [Microsoft Learn Q&A](https://learn.microsoft.com/en-us/answers/questions/5849006/media-relay-fallback-and-satin-codec-degradation-o)
- **Availability:** proprietary. No public SDK or licence was found.

#### Cisco Webex AI Codec (announced Oct 2023, then GA)
- **Design:** maps audio to learned "speech vectors" trained on millions of hours of multilingual speech — [Webex blog: availability](https://blog.webex.com/collaboration/hybrid-work/announcing-the-availability-of-industry-first-webex-ai-codec-transforming-your-audio-experiences/)
- **Bitrate and redundancy:** about 6 kbps primary plus about 1 kbps copies of previous frames for redundancy — [heise](https://heise.de/-9848886)
- **Activation:** switches on automatically above 30% packet loss — [Webex diagnostics help](https://help.webex.com/x32k6/); [heise](https://heise.de/-9848886)
- **Marketing claims:**
  - "94% less bandwidth than industry standard codec at comparable quality" — [Webex AI Codec at a glance (PDF)](https://www.webex.com/content/dam/www/us/en/documents/pdf/webex-ai-codec-at-a-glance.pdf)
  - An executive talks of 1 kbps instead of 16 kbps, and surviving 80 to 90% loss — [TechCrunch Oct 2023](https://techcrunch.com/2023/10/25/cisco-announces-several-new-ai-tools-to-enhance-webex-experience)
- **Availability:** proprietary, inside the Webex app only.

#### Google
- **Lyra:**
  - Open source (Apache-2.0, C++/Bazel). V2 (Sept 2022) is based on SoundStream, and later versions break bitstream compatibility — [Google Open Source Blog: Lyra V2](https://opensource.googleblog.com/2022/09/lyra-v2-a-better-faster-and-more-versatile-speech-codec.html); [Phoronix](https://www.phoronix.com/news/Google-Lyra-1.3)
  - The last release found is 1.3.2 (Dec 2022) — [Wikipedia: Lyra](https://en.wikipedia.org/wiki/Lyra_(codec))
  - Google Duo used Lyra for audio on low-bandwidth calls — [Wikipedia: Lyra](https://en.wikipedia.org/wiki/Lyra_(codec)); [Google Research blog](https://www.research.google/blog/lyra-a-new-very-low-bitrate-codec-for-speech-compression/)
- **WebRTC/Chrome:**
  - Opus+RED (RFC 2198) audio redundancy has been on by default since M96 — [discuss-webrtc PSA](https://groups.google.com/g/discuss-webrtc/c/5761etCrSuA); [webrtcHacks on RED](https://webrtchacks.com/red-improving-audio-quality-with-redundancy/)
- **Opus DRED:**
  - Shipped in libopus 1.5 (Mar 2024) behind `--enable-dred`. It carries up to about 1 s of redundancy at about 1/50 of the Opus bitrate — [BlogGeek.me DRED glossary](https://bloggeek.me/webrtcglossary/dred/)
  - IETF draft co-authored by J.-M. Valin — [draft-ietf-mlcodec-opus-dred-02](https://ftp.sjtu.edu.cn/pub/internet-drafts/draft-ietf-mlcodec-opus-dred-02.html)
  - Not yet in libwebrtc/Chrome as of the latest sources (2026 guess: "not unlikely to happen in 2026") — [BlogGeek.me](https://bloggeek.me/webrtcglossary/dred/); [discuss-webrtc request for Opus 1.5/1.6 features](https://groups.google.com/g/discuss-webrtc/c/dgOqXzxKpLo)
  - No evidence found of DRED in Google Meet.

#### Discord
- **Krisp:** noise suppression runs on-device, beta in 2020, later on mobile — [Discord blog](https://discord.com/blog/talking-to-each-other-during-covid-19); [Discord: Krisp on mobile](https://discord.com/blog/tune-into-discord-with-krisp-noise-suppression-on-ios-and-android); [Discord Krisp FAQ](https://support.discord.com/hc/en-us/articles/360040843952)
- **Opus:** Discord relies on Opus and Krisp — [GamesBeat](https://gamesbeat.com/discord-launches-noise-suppression-for-mobile-audio-calls)
- **Bitrate caps:** third-party guides only (for example, 64 kbps default and 96 kbps max, higher with boosts). Unverified against Discord docs — [voxbooster 2026](https://voxbooster.com/blog/discord-audio-quality-optimization-2026/)

#### Apple FaceTime
- **Native codec:** FaceTime uses the AAC-LD/ELD family — [Wikipedia: AAC-LD](https://en.wikipedia.org/wiki/AAC-LD); [Fraunhofer: AAC-ELD on iOS](https://www.iis.fraunhofer.DE/content/dam/iis/de/doc/ame/wp/FraunhoferIIS_Application-Bulletin_AAC-ELD-on-iOS.pdf)
- **Web client:** FaceTime-on-web uses Opus, which was added to the native client for interop — [webrtcHacks](https://webrtchacks.com/?p=3525)
- **Platform API:** Apple exposes AAC-ELD as a Core Audio format ID (`kAudioFormatMPEG4AAC_ELD`) — [Apple audio format identifiers](https://developer.apple.com/documentation/coreaudiotypes/audio-format-identifiers.md)
- **Fraunhofer positioning:** AAC-ELD family for low-delay teleconferencing and OTT — [Fraunhofer AAC-ELD](https://iis.fraunhofer.de/en/ff/amm/communication/aaceld.html); [Fraunhofer AAC-ELD technical paper](https://www.iis.fraunhofer.DE/content/dam/iis/de/doc/ame/wp/FraunhoferIIS_Technical-Paper_AAC-ELD-family.pdf)

#### Agora
- **SOLO:** open source, built on SILK with bandwidth extension and Multiple Description Coding. It takes 40 ms input (2 frames) and outputs two complementary MDC streams for loss resilience — [github.com/AgoraIO-Community/Solo](https://github.com/AgoraIO-Community/Solo); [SegmentFault](https://segmentfault.com/a/1190000040935225/en)
- **Nova:** Agora's separate proprietary HD voice codec for RTC — [SegmentFault](https://segmentfault.com/a/1190000040935225/en)
- **Loss claims:** Agora advertises FEC and retransmission and claims tolerance of up to 80% loss (marketing) — [Agora Unity release notes](https://docs.agora.io/en/realtime-media/voice/reference/release-notes/unity.md); [Agora blog](https://www.agora.io/en/what-is-packet-loss/)

#### Zoom
- No public in-house or AI audio codec announcement was found. Zoom's 2024-2026 announcements cover AI Companion, AV1 video and AI services APIs — [Zoom AI services changelog, Mar 2026](https://devforum.zoom.us/t/changelog-ai-services-zoom-ai-services-now-available-to-all-developers/142743); [Zoomtopia news](https://news.zoom.com/zoom-unveils-new-ai-innovations-for-zoom-workplace-zoomtopia/)

### Inferences
- **Industry pattern:** the low-bitrate (6 to 14 kbps) wideband/SWB regime, plus spending the saved bitrate on redundancy, is where in-house codecs differentiate. Above about 25 kbps, Opus is at parity (Meta's own admission).
- **What a small app can actually use:**
  - Opus 1.5/1.6, including LACE/NoLACE, DRED and in-band FEC (BSD, royalty-free per the Opus pool terms).
  - Lyra v2 (Apache-2.0), though it looks unmaintained since Dec 2022.
  - Agora SOLO (open source; check its licence).
  - LC3/LC3plus via liblc3, with the patent caveat above.
  - AAC-ELD via Apple AudioToolbox on macOS. Apple pays the licence for its OS codecs, but there is no AudioToolbox on Linux.
  - MLow, Satin, Webex AI Codec and Agora Nova are not available.
- **Measurement caveat:** Meta's POLQA comparison against a 2012-era Opus at 6 kbps NB is a best case for MLow. Opus 1.5's NoLACE/LACE post-filters target exactly that regime, and no independent re-test was found.
- [unverified background] On Linux, AAC-ELD needs fdk-aac. Its licence (the "Fraunhofer FDK AAC Codec Library" licence) is considered non-free by FSF/Debian and grants no patent rights, so AAC patents (Via LA AAC pool) still need licensing. That makes AAC-ELD cross-platform shipping awkward compared with Opus.
- [unverified background] Signal and WhatsApp historically used Opus over WebRTC-derived stacks. WhatsApp now uses MLow at low rates per Meta, while Signal stays on Opus via RingRTC. No source was fetched this session to confirm Signal's current codec.

### Gaps
- MLow and Satin algorithmic latency and frame size: not published in the sources fetched.
- Independent (non-vendor) MUSHRA/POLQA results for MLow, Satin or Webex AI Codec: none found. All figures are self-reported.
- Dolby voice codec (Dolby Voice / DVC) details and xHE-AAC low-delay status: not researched (call budget).
- Whether Lyra's GitHub repo is archived: not verified.
- Zoom's actual codec (believed to be proprietary/SILK-derived): no primary source found.
- Signal's current codec: not verified this session.

---

## 4. 2025-2026 low-bitrate / AI codec announcements

### Takeaway
No new major commercial RTC codec launch from big tech was found for 2025-2026. Activity is (a) 3GPP's Release 20 ULBC study for satellite voice and IVAS moving to deployment, and (b) many academic neural codecs at 0.3 to 10 kbps, most with latency or compute that does not suit a 1:1 call app yet.

### Cited Findings
- **ZipCodec (arXiv, Sept 2026):** 0.80 kbps streaming with a theoretical latency of 160 ms. It has 842M parameters and runs real-time for one stream on a consumer CPU — [arXiv 2609.11642](https://arxiv.org/abs/2609.11642v1)
- **TinyCall / "Narrowband Voice Communication Using Streaming Neural Compression" (2026):** about 2.3 kbps, real-time on a Raspberry Pi 3 and targeting ESP32-class hardware — [arXiv 2609.25379](https://arxiv.org/abs/2609.25379)
- **P2PSynCodec (2026):** 0.5 kbps at 16 kHz, but not yet causal or real-time — [arXiv 2606.05876](https://arxiv.org/html/2606.05876)
- **VoCodec (Jan 2026):** lightweight low-bitrate codec for RTC — [arXiv 2601.13055](https://arxiv.org/pdf/2601.13055)
- **300 bps RL-optimised neural codec (2026)** — [arXiv 2605.19541](https://arxiv.org/pdf/2605.19541)
- **VChangeCodec:** 9.5 kbps with 40 ms algorithmic latency. Claims to beat Opus at 16 kbps (self-reported) — [ResearchGate](https://www.researchgate.net/publication/414516701_A_Lightweight_Neural_Speech_Codec_with_Timbre_Adaptation_for_Customized_Real-Time_Communication_Customized_Real-_Time_Communication_Education_Content_Creation_Gaming_Virtual_Worlds_Privacy)
- **3GPP Rel-20 ULBC:** study and work item, covered in section 1 — [TR 26.940](https://www.3gpp.org/ftp/specs/PDF/2026-09/Rel-20/26_series/26940-k10.pdf)

### Inferences
- For a 2026 independent app, the practical "AI codec" path is Opus 1.5/1.6 neural extensions (DRED for loss, LACE/NoLACE for low-rate quality). The proprietary in-house codecs cannot be licensed, and the academic ones are not production-ready at 1:1-call latency (often 40 to 160 ms).

### Gaps
- No 2025-2026 big-tech codec blog posts (Meta, Microsoft, Google, Apple, Zoom) were found. The searches may have missed them, so the report should not state definitively that none exist.
