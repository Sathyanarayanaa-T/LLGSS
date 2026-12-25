# AGENTS.md — LLGSS Context & Handoff

> Concise orientation file for AI coding sessions. Read **only** the referenced files you need for your current task—do not preload everything.

## Project Summary
**LLGSS (Low-Latency Game Streaming Service)**: Self-hosted **C++20** daemon capturing 1080p60 video + 48 kHz stereo audio on Linux/Windows and streaming over LAN to an **LG webOS TV browser** via **WebRTC** (<40 ms glass-to-glass latency target, Game Mode).

- **Remote:** `git@github.com:Sathyanarayanaa-T/LLGSS.git` (`origin`, branch `master`)
- **Workspace:** `/home/envee/Project/side_projects/streamer`
- **Stage:** Design, phased execution plan, and test architecture complete; ready for Phase 0.

## File Map (Read On Demand)
| Path | Purpose | When to read |
| --- | --- | --- |
| `AGENTS.md` | Session state, locked decisions, quality gates | Start of every session |
| `README.md` | Public repo overview, latency budget, build usage | Editing user-facing docs |
| `documentations/HLD.tex` | Source of truth: full v1 HLD (371 lines, 8 sections + refs) | Implementing components, interfaces, or changing architecture |
| `documentations/llgss_phased_execution_plan.tex` | Phased build roadmap (Phases 0–7) & exit gates (`.pdf` compiled) | Before starting or finishing any phase |
| `documentations/llgss_testing_verification_architecture.tex` | 5-tier test pyramid, fakes, sanitizers, SLA assertions (`.pdf` compiled) | Writing tests, fakes, or CI workflows |
| `documentations/code/tex_to_pdf.py` | Python wrapper compiling `.tex` → `.pdf` (`tectonic`) | Updating doc build pipeline |
| `CMakePresets.json` | *(Phase 0)* Build, ASan/TSan, and CTest presets | Building or running verification gates |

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
5. **Codec / Tuning:** H.264 (AVC) NV12 4:2:0, Constrained Baseline/Main, 0 B-frames, `rc-lookahead=0`, single-frame VBV, CBR 15–20 Mbps, infinite GOP (IDR on PLI). Opus 48 kHz stereo, 128 kbps, 10–20 ms.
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

## Progress Log
- `[2026-12-25]` `2644782` — Bootstrapped `LLGSS` repo; added initial `documentations/HLD.tex`.
- `[2026-12-25]` `287f896` — Finalized `HLD.tex`, added `tex_to_pdf.py`, compiled `HLD.pdf`, created `README.md`.
- `[2026-12-25]` — Added `AGENTS.md`, `llgss_phased_execution_plan.{tex,pdf}`, and `llgss_testing_verification_architecture.{tex,pdf}`.

## Current State & Next Steps
- **Done:** HLD, phased execution plan, and 5-tier testing architecture documented.
- **Next:** Start **Phase 0** (LG webOS WebRTC/TLS/H.264 spike + CMake/CTest repo scaffolding).

## Maintenance Rules for Agents
- Keep this file **under ~100 lines**; summarize/prune stale details instead of appending endlessly.
- Update **Progress Log**, **Current State & Next Steps**, **File Map**, and **Locked-In Architectural Decisions** after each completed phase.