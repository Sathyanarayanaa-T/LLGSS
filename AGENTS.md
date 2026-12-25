# AGENTS.md — LLGSS Context & Handoff

> Concise orientation file for AI coding sessions. Read **only** the referenced files you need for your current task—do not preload everything.

## Project Summary
**LLGSS (Low-Latency Game Streaming Service)**: Self-hosted **C++20** daemon capturing 1080p60 video + 48 kHz stereo audio on Linux/Windows and streaming over LAN to an **LG webOS TV browser** via **WebRTC** (<40 ms glass-to-glass latency target, Game Mode).

- **Remote:** `git@github.com:Sathyanarayanaa-T/LLGSS.git` (`origin`, branch `master`)
- **Workspace:** `/home/envee/Project/side_projects/streamer`
- **Stage:** Phase 3 implemented on branch `phase-3-webrtc-transport` (ready to review/commit/PR before Phase 4).

## File Map (Read On Demand)
| Path | Purpose | When to read |
| --- | --- | --- |
| `AGENTS.md` | Session state, locked decisions, quality gates | Start of every session |
| `README.md` | Public repo overview, latency budget, build usage | Editing user-facing docs |
| `documentations/HLD.tex` | Source of truth: full v1 HLD (371 lines, 8 sections + refs) | Implementing components, interfaces, or changing architecture |
| `documentations/llgss_phased_execution_plan.tex` | Phased build roadmap (Phases 0–7) & exit gates (`.pdf` compiled) | Before starting or finishing any phase |
| `documentations/llgss_testing_verification_architecture.tex` | 5-tier test pyramid, fakes, sanitizers, SLA assertions (`.pdf` compiled) | Writing tests, fakes, or CI workflows |
| `documentations/code/tex_to_pdf.py` | Python wrapper compiling `.tex` → `.pdf` (`tectonic`) | Updating doc build pipeline |
| `CMakeLists.txt` | Root C++20 build (`FetchContent` `libdatachannel` v0.25.0 + GTest v1.18.0, `pkg-config` FFmpeg/Opus/PipeWire headers) | Adding targets or dependencies |
| `CMakePresets.json` | Build, ASan/UBSan, TSan, Release, Windows MSVC presets & CTest config | Building or running verification gates |
| `cmake/CheckNoProprietaryLinkage.cmake` | `readelf -d` audit blocking `libcuda`/`libnvidia-encode`/`libnvcuvid` | Auditing binary linkage |
| `cmake/tsan_suppressions.txt` | Narrow TSan suppression for upstream `libdatachannel` v0.25.0 race | Running `linux-tsan` |
| `spikes/webos_webrtc_probe/` | Phase 0 standalone LG webOS HTTP/WS + self-signed HTTPS/WSS WebRTC probe | Re-testing TV browser compatibility |
| `src/core/` | Shared C++20 clock, video/audio interfaces, `NetworkConfig`, `SpscRingBuffer`, `PipelineCoordinator` | Implementing codecs, transport, or platform adapters |
| `src/codec/` | `h264_annexb`, `encoder_config`, `HardwareProber`, `FFmpegVideoEncoder`, `OpusAudioEncoder`, `ffmpeg_raii.hpp` | Tuning encoding, probing, or Phase 4/6 HW frames |
| `src/net/` | `rtp_timestamp`, `sdp_profile`, `signaling_protocol`, `http_static`, `tls_cert`, `WebRtcTransport`, `SignalingServer` | Modifying WebRTC transport, TLS, signaling, or v2 input DC |
| `web/` | Zero-dependency HTML5/JS client (`index.html`, `app.js`) with auto-reconnect & HUD | Updating browser/LG webOS streaming UI |
| `scripts/linux/` | Unprivileged-daemon `ufw` lifecycle helpers (`llgss-firewall.sh`, `run-with-firewall.sh`, `llgss.service.example`) | Running LAN-only TV tests or deploying on Linux |
| `tests/fakes/` | Headless `SyntheticVideoCapture` (1080p60 NV12 barcode) & `SyntheticAudioCapture` (48 kHz 440 Hz) | Writing unit, integration, or E2E tests |
| `tests/e2e/` | Playwright headless Chromium E2E test (`test_webrtc_e2e.py`, skips cleanly w/ exit 77 if missing) | Running or extending browser E2E checks |

### `HLD.tex` Section Guide (for targeted reads)
- `L54–65`: Engineering tenets · `L66–82`: v1 scope & future hooks
- `L83–122`: Architecture diagram & 4-thread SPSC ring-buffer model
- `L123–226`: Architectural decision trade-offs (Decisions 1–6)
- `L227–296`: C++20 interfaces (`DisplayTarget`, `GpuFrame`, `IVideoCapture`, `EncodedPacket`, `IVideoEncoder`), runtime HW probing, encoder tuning
- `L297–319`: Latency budget (23.5–40.5 ms) · `L320–344`: Failure modes, `/metrics`, v2 roadmap

## Locked-In Architectural Decisions
1. **Stack:** C++20 + FFmpeg (`libavcodec`) + `libdatachannel` (no GStreamer, Rust, or monolithic `libwebrtc`).
2. **Packaging:** Native binary (AppImage/Flatpak on Linux, standalone EXE on Windows); no Docker.
3. **Linux Capture:** XDG Desktop Portal + PipeWire (`DMA-BUF` zero-copy with `SHM` fallback); PipeWire audio.
4. **Windows Capture:** DXGI Desktop Duplication (`ID3D11Texture2D` zero-copy); WASAPI loopback audio.
5. **Codec / Tuning:** H.264 (AVC) NV12 4:2:0 — **Constrained Baseline (`42e02a`/`42e028`), Main (`4d002a`), and High (`64002a`) all work on LG webOS** when the encoded SPS matches the SDP `profile-level-id` (*mandatory:* enforce `cabac=1` for Main / `cabac=1:8x8dct=1` for High under `libx264` `ultrafast`, and advertise fallback profiles). 0 B-frames, `rc-lookahead=0`, single-frame VBV, CBR 15–20 Mbps, infinite GOP (IDR on PLI). Opus 48 kHz stereo, 128 kbps, 10–20 ms.
6. **Transport:** WebRTC (UDP/SRTP) + embedded HTTP/WebSocket signaling; vanilla HTML5/JS client.
7. **Core Tenets:** Zero-copy VRAM pipeline · drop frames over buffering (SPSC depth 1–2) · >80% shared core · runtime GPU probing (`NVENC` → `VA-API`/`AMF`/`QSV` → `libx264`).
8. **v1 Deferred (Keep Hooks):** Input injection (reserve WebRTC DataChannel) and virtual extended display (`DisplayTarget` handle). LAN only (no TURN).

## Test & Quality Gates (Mandatory Per Phase)
- Implement **one phase per branch/PR** per `documentations/llgss_phased_execution_plan.tex`. Never mark a phase done until all cumulative gates pass:
  - **Unit + Integration:** `ctest --preset linux-debug -L "unit|integration" --output-on-failure`
  - **Sanitizers:** `ctest --preset linux-asan -L "unit|sanitizer"` and `ctest --preset linux-tsan -L "unit|sanitizer"`
  - **E2E (Phase 3+):** `ctest --preset linux-debug -L "e2e"`
- Every OS adapter must expose a headless fake in `tests/fakes/` and keep >80% code in `src/core`, `src/codec`, `src/net`.
- Verify zero hard-linked proprietary GPU libraries (`readelf -d` has no `libcuda`/`libnvidia-encode`).

## Tooling & Environment Gotchas
- **LaTeX compiler:** `tectonic` at `/home/envee/.local/bin/tectonic` (only installed TeX engine). `tex_to_pdf.py` patches LuaTeX-only `babel` directives in a temp copy so `tectonic` succeeds.
- **Rebuild PDFs:** `python3 documentations/code/tex_to_pdf.py` after editing any `.tex` file.
- **Git SSH:** Remote pushes/fetches require network access outside strict sandboxes.
- **Dependencies:** `libopus` pkg-config module is `opus`; `libdatachannel` uses `PREFER_SYSTEM_LIB=OFF` (bundled `plog`/`usrsctp`/`libjuice`/`libsrtp`). OpenSSL 4.x returns `const X509_NAME*` from `X509_get_subject_name()`.
- **FFmpeg 63 (`libavcodec` 63.24.100):** `FF_PROFILE_H264_*` is replaced by `AV_PROFILE_H264_*`; use `AV_FRAME_FLAG_KEY` over `key_frame`. Both `libx264` and `h264_nvenc` emit SPS `42c02a` (CB), `4d402a` (Main), `64002a` (High) for L4.2 — `MatchesProfileLevelId()` validates `profile_idc`/`level_idc` + RFC 6184 constraint flags.
- **TSan (`libdatachannel` v0.25.0):** `synchronized_stored_callback` lacks `using synchronized_callback::operator=;`, suppressed narrowly in `cmake/tsan_suppressions.txt`. In live DTLS+SCTP loopback (`WebRtcLoopbackTest`), uninstrumented OpenSSL 4.x (`libcrypto.so.4+0x233b37`) and bundled `usrsctp` (`deps/usrsctp/usrsctplib/netinet/*`) also trigger upstream TSan reports — zero races in LLGSS code; do NOT broaden `cmake/tsan_suppressions.txt` silently.
- **`libjuice` loopback:** `libdatachannel` skips `127.0.0.1` unless `rtc::Configuration::bindAddress = "127.0.0.1"` is explicitly set (`SignalingServer` forwards non-`0.0.0.0` `--bind` into `WebRtcTransportConfig::bind_address`).
- **E2E (`Playwright`):** Chromium exists at `/usr/bin/chromium`, but Python `playwright` is not installed (`llgss_e2e_webrtc` returns exit `77` / `Skipped`).
- **Firewall (`ufw`):** Active on dev host; use `scripts/linux/llgss-firewall.sh` (or `run-with-firewall.sh`) to open/close `LLGSS-MANAGED` LAN-only rules for `8080`/`8443` TCP and `50000:50031` UDP. Never run `sudo` inside the C++ daemon.

## Progress Log
- `[2026-12-25]` `2644782` — Bootstrapped `LLGSS` repo; added initial `documentations/HLD.tex`.
- `[2026-12-25]` `287f896` — Finalized `HLD.tex`, added `tex_to_pdf.py`, compiled `HLD.pdf`, created `README.md`.
- `[2026-12-25]` — Added `AGENTS.md`, `llgss_phased_execution_plan.{tex,pdf}`, and `llgss_testing_verification_architecture.{tex,pdf}`.
- `[2026-12-25]` `a2ca022` — **Phase 0** merged to `master`: CMake/CTest/presets, smoke tests, linkage audit, TSan suppression, and `spikes/webos_webrtc_probe/` (5/5 CTest gates + LG webOS validated).
- `[2026-12-25]` `3d70387` — **Phase 1** merged to `master` (PR #2): `src/core/`, `tests/fakes/`, `scripts/linux/`, `llgss_core_tests` (26/26 CTest gates).
- `[2026-12-25]` `c19e5cc` — **Phase 2** merged to `master` (PR #3, `0f28227`): `src/codec/`, codec unit/integration/HIL tests, `llgss_codec_linkage_audit` (51/51 + HIL `h264_nvenc` p50=3.10ms/p95=4.62ms/p99=5.92ms).
- `[2026-12-25]` — **Phase 3** (`phase-3-webrtc-transport`): Added `src/net/` (`rtp_timestamp`, `sdp_profile`, `signaling_protocol`, `http_static`, `tls_cert`, `WebRtcTransport`, `SignalingServer`), `web/` client, `src/main.cpp` `--synthetic` daemon, `llgss_net` unit/integration/linkage tests, and `tests/e2e/test_webrtc_e2e.py`. Passed `linux-debug` 69/69, `linux-asan` 69/69 (0 leaks), `linux-tsan` 68/69 (0 LLGSS races; loopback hits uninstrumented `libcrypto.so.4` + upstream `usrsctp`), PLI IDR recovery=1 frame, E2E skipped (exit 77, Playwright missing).

## LG webOS Phase 0 Findings
- **TLS / Signaling:** Self-signed HTTPS/WSS (`:8443`) works after accepting the TV browser cert prompt. *(Confirm whether plain HTTP/WS `:8080` also works when locking Phase 3 signaling defaults.)*
- **H.264 `profile-level-id`:** `42e02a`, `42e028`, `4d002a`, and **`64002a` all work** once the encoded SPS matches the SDP `fmtp`! Initial `64002a` black-screen/no-audio failure was caused by `libx264` `preset=ultrafast` disabling `cabac`/`8x8dct` and silently emitting `42c02a` under a `64002a` SDP offer. Fix verified in `spikes/webos_webrtc_probe/` (`x264-params` + `auto` multi-profile SDP fallback).
- **Phase 2/3 Guardrail:** Always assert encoded SPS `nal[1..3]` matches negotiated SDP `profile-level-id` and offer fallback profiles (`64002a` → `4d002a` → `42e02a`) in WebRTC SDP. **Phase 3 (`WebRtcTransport`) must wire `rtc::Configuration::portRangeBegin`/`portRangeEnd` to `NetworkConfig` (`50000–50031`) and reject non-LAN peers when `lan_only == true`.**
- **Audio & Recovery:** 48 kHz stereo Opus plays cleanly; page reload/reconnect cleans up and recovers without restarting the probe.

## Current State & Next Steps
- **Done:** Docs, Phase 0 (`a2ca022`), Phase 1 (`3d70387`), Phase 2 (`c19e5cc`), and Phase 3 (`phase-3-webrtc-transport`, ready for review).
- **Next:** Review/decide TSan suppression policy for uninstrumented `libcrypto.so.4`/`usrsctp` (if desired), install Playwright for browser E2E, manual LG webOS smoke check, commit/push/merge Phase 3 PR, then start **Phase 4** (Linux Portal + PipeWire DMA-BUF/audio).

## Maintenance Rules for Agents
- Keep this file **under ~100 lines**; summarize/prune stale details instead of appending endlessly.
- Update **Progress Log**, **Current State & Next Steps**, **File Map**, and **Locked-In Architectural Decisions** after each completed phase.