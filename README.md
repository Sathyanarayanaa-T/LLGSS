# LLGSS — Low-Latency Game Streaming Service

A lean, self-hosted **C++20** game streaming daemon that captures desktop video (**1080p @ 60 FPS**) and system audio (**48 kHz stereo**) on a Linux (and planned Windows) gaming PC and streams them over LAN to an **LG webOS TV browser** (or any modern desktop browser) via **WebRTC** with a target glass-to-glass latency of **under 40 ms**.

No Docker, no GStreamer, no monolithic `libwebrtc`, and no hard-linked proprietary GPU libraries (`libcuda` / `libnvidia-encode` / `libnvcuvid`).

---

## Current Status

**Linux end-to-end streaming works today** (video + desktop audio + A/V sync + auto-reconnect), verified against both desktop browsers and an LG webOS TV browser.

| Phase | Milestone | Status |
| --- | --- | --- |
| **Phase 0** | LG webOS WebRTC spike, CMake/CTest skeleton, linkage audit | ✅ Done |
| **Phase 1** | Core interfaces, monotonic clock, lock-free SPSC ring buffer, 4-thread pipeline, synthetic fakes | ✅ Done |
| **Phase 2** | `FFmpegVideoEncoder`, `OpusAudioEncoder`, runtime GPU probing (`NVENC` → `VA-API` → `libx264`) | ✅ Done |
| **Phase 3** | `libdatachannel` WebRTC transport, HTTP/HTTPS/WS/WSS signaling server, vanilla HTML5/JS client | ✅ Done |
| **Phase 4** | Linux capture adapter: XDG Desktop Portal (`sd-bus`) + PipeWire (`DMA-BUF` / `SHM`) video & monitor audio | ✅ Done |
| **Phase 5** | `/metrics` JSON telemetry endpoint, adaptive bitrate controller, GPU-reset recovery, 30-min soak harness | ⏳ Planned |
| **Phase 6** | Windows capture adapter: DXGI Desktop Duplication (`ID3D11Texture2D`) + WASAPI loopback audio | ⏳ Planned |
| **Phase 7** | Cross-distro packaging (AppImage/Flatpak, Windows ZIP) & GitHub Actions CI matrix | ⏳ Planned |

### What Works Right Now
- Live Wayland desktop/window screen capture via **XDG Desktop Portal (`ScreenCast`)** with atomic `restore_token` persistence (`~/.local/state/llgss/portal_token`, `0600` perms).
- **PipeWire** video capture negotiating `DMA-BUF` zero-copy with modifier discovery (`SPA_POD_PROP_FLAG_DONT_FIXATE`) and automatic fallback to `MemFd`/SHM (`BGRx`/`BGRA`/`RGBx`/`RGBA`/`xRGB`/`ARGB` → BT.709 `NV12`).
- **PipeWire** desktop monitor audio capture at **48 kHz stereo** (`F32`/`S16` → 10 ms `int16_t` PCM blocks with sample-accurate timestamps and burst headroom for 1024–2048 sample quanta) encoded with **Opus** (128 kbps CBR, `OPUS_APPLICATION_RESTRICTED_LOWDELAY`).
- Runtime hardware encoder probing (**`h264_nvenc` → `h264_vaapi` → `libx264`**) with 0 B-frames, `rc-lookahead=0`, single-frame VBV, infinite GOP (IDR on RTCP PLI), and H.264 SPS `profile-level-id` verification.
- Embedded **HTTP/WS (`:8080`)** and self-signed **HTTPS/WSS (`:8443`)** signaling server with LAN-only RFC1918 peer filtering and bounded WebRTC UDP port range (`50000–50031`).
- Zero-dependency HTML5/JS client (`web/`) with full-screen `<video>`, auto-reconnect, low-latency receiver hints (`playoutDelayHint = 0`, `jitterBufferTarget = 0`), and a toggleable HUD (`m` key) showing FPS, jitter-buffer delay, resolution, decoded frames, audio state, and negotiated H.264 profile.
- Headless **`--synthetic`** mode (1080p60 NV12 color-bar barcode + 440 Hz stereo sine wave) for testing without a Wayland session or GPU.
- Zero-privilege **`ufw` firewall wrapper** (`scripts/linux/run-with-firewall.sh`) so the daemon never runs as root.

### Deferred to v2 (Hooks Kept in Place)
- **Virtual Extended Display:** Abstract `DisplayTarget` handle is ready for future virtual monitors (VDD on Windows, compositor virtual outputs / `VKMS` on Linux).
- **Remote Input Injection:** An unordered, unreliable (`maxRetransmits = 0`) WebRTC DataChannel (`llgss-input`) is already negotiated and reserved for future gamepad/keyboard/mouse forwarding.
- **LAN Only:** No STUN/TURN relays are configured when `--lan-only` is active (default).

---

## Prerequisites

### Linux Dependencies
Required tools & development libraries:
- CMake ≥ 3.24, Ninja, `pkg-config`, C++20 compiler (`g++` or `clang++`), Git, OpenSSL
- FFmpeg (`libavcodec`, `libavutil`, `libswscale`, `libswresample`)
- `libopus` (`opus`)
- `libpipewire-0.3` & `libspa-0.2`
- `libsystemd` (`sd-bus`)
- `libdrm`
- Optional: `readelf` (`binutils`, for linkage audits), `pactl` (for PipeWire null-sink audio loopback test), `python3` + `playwright` (for headless Chromium E2E test), `tectonic` (to rebuild documentation PDFs)

`libdatachannel` (`v0.25.0`, bundled `libjuice`/`libsrtp`/`usrsctp`/`plog`) and GoogleTest (`v1.18.0`) are fetched automatically via CMake `FetchContent` on the first configure (requires internet access).

#### Package Install Examples

**Arch / CachyOS:**
```bash
sudo pacman -S --needed base-devel cmake ninja pkgconf git openssl ffmpeg opus pipewire libdrm systemd binutils
```

**Fedora:**
```bash
sudo dnf install -y gcc-c++ cmake ninja-build pkgconf-pkg-config git openssl-devel ffmpeg-free-devel opus-devel pipewire-devel libdrm-devel systemd-devel binutils
```

**Ubuntu / Debian:**
```bash
sudo apt update && sudo apt install -y build-essential cmake ninja-build pkg-config git libssl-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev libopus-dev libpipewire-0.3-dev libspa-0.2-dev libdrm-dev libsystemd-dev binutils
```

> **Windows:** CMake presets (`windows-msvc-debug`, `windows-msvc-release`) exist for building the shared core/codec/net libraries and synthetic mode using `FFMPEG_ROOT` / `OPUS_ROOT` (or vcpkg). Live DXGI/WASAPI capture is planned for Phase 6.

---

## Build

Clone the repository and configure + build with CMake presets:

```bash
git clone https://github.com/Sathyanarayanaa-T/LLGSS.git
cd LLGSS

# Optimized release build (recommended for streaming)
cmake --preset linux-release
cmake --build --preset linux-release
```

Other available presets in [CMakePresets.json](CMakePresets.json):

| Preset | Purpose |
| --- | --- |
| `linux-release` | Optimized streaming binary + HIL benchmark tests |
| `linux-debug` | Debug build for unit, integration, and E2E tests |
| `linux-asan` | Debug build with AddressSanitizer + UBSan + leak detection |
| `linux-tsan` | Debug build with ThreadSanitizer (`cmake/tsan_suppressions.txt`) |
| `windows-msvc-debug` / `windows-msvc-release` | Windows MSVC builds (shared core + synthetic mode) |

---

## Running LLGSS (Linux)

### 1. Live Desktop Streaming over LAN (with `ufw`)

If `ufw` is active on your host, use the wrapper script to temporarily add LAN-scoped `LLGSS-MANAGED` rules for TCP `8080`/`8443` and UDP `50000:50031`, run the daemon unprivileged, and remove those rules cleanly on exit (`Ctrl+C`):

```bash
# Auto-detects your RFC1918 LAN subnet from the default route
./scripts/linux/run-with-firewall.sh -- \
  ./build/linux-release/llgss --profile auto
```

Or specify the subnet explicitly:
```bash
./scripts/linux/run-with-firewall.sh --subnet 192.168.1.0/24 -- \
  ./build/linux-release/llgss --profile auto
```

To force the `MemFd`/SHM capture path (skipping DMA-BUF negotiation):
```bash
./scripts/linux/run-with-firewall.sh -- \
  ./build/linux-release/llgss --force-shm --profile auto
```

If you do not use `ufw` (or already allow those ports on your LAN), run the binary directly:
```bash
./build/linux-release/llgss --profile auto
```

### 2. Connect from LG webOS TV (or Any Browser)

1. Find your host's LAN IP (`ip -4 addr`).
2. Open **`https://<host-lan-ip>:8443/`** (recommended for LG webOS; accept the self-signed certificate prompt once) or **`http://<host-lan-ip>:8080/`**.
3. On your Linux desktop, accept the **XDG ScreenCast** share prompt (first run only; a `restore_token` is saved atomically to `~/.local/state/llgss/portal_token`).
4. On an LG TV, enable **Game Mode** for the lowest display scanout latency.

**Browser Client Controls:**
- **`m`** key (or HUD button): toggle the live stats overlay (WS/ICE/connection state, resolution, FPS, jitter-buffer delay, decoded frame count, audio state, negotiated H.264 profile).
- **Unmute button / `Space` / `Enter`:** unlock autoplay audio if blocked by the browser.
- **Keyframe button:** manually request an immediate IDR keyframe.

### 3. Synthetic Test Mode (No Display / Portal Needed)

Stream a deterministic 1080p60 NV12 color-bar test pattern with a 440 Hz stereo sine wave:
```bash
./build/linux-release/llgss --synthetic --bind 127.0.0.1 --profile auto
```
Then open `http://127.0.0.1:8080/` in a local browser.

### 4. CLI Reference

```text
Usage: llgss [options]
  --synthetic                 Stream synthetic 1080p60 NV12 + 440 Hz stereo audio
  --force-shm                 Force MemFd/SHM capture path (skip DMA-BUF negotiation)
  --portal-token-path <path>  Override XDG ScreenCast restore_token path
  --audio-target <node>       Override PipeWire audio target/monitor node
  --no-audio                  Disable desktop audio capture (video-only)
  --web-dir <path>            Static web client directory (default: <repo>/web)
  --bind <ip>                 Bind address (default: 0.0.0.0)
  --http-port <port>          HTTP/WS port (default: 8080, 0 = ephemeral)
  --https-port <port>         HTTPS/WSS port (default: 8443, 0 = ephemeral)
  --rtc-port-begin <port>     WebRTC UDP port range start (default: 50000)
  --rtc-port-end <port>       WebRTC UDP port range end (default: 50031)
  --profile <id>              auto | 64002a | 4d002a | 42e02a | 42e028 (default: auto)
  --encoder <name>            auto | nvenc | vaapi | libx264 (default: auto)
  --width <px>                Video width (default: 1920)
  --height <px>               Video height (default: 1080)
  --fps <fps>                 Target frame rate (default: 60)
  --bitrate-kbps <kbps>       Target CBR video bitrate (default: 18000)
  --no-tls                    Disable HTTPS/WSS listener
  --no-http                   Disable plain HTTP/WS listener
  --lan-only                  Restrict peers to RFC1918 + loopback (default: on)
  --allow-non-lan             Disable LAN-only peer IP filter
  --duration-sec <sec>        Optional auto-exit duration (0 = run until signal)
  --help                      Show this help message
```

---

## Testing & Verification

LLGSS uses a 5-tier CTest verification suite (`unit`, `sanitizer`, `integration`, `hil`, `e2e`):

```bash
# 1. Unit + Integration (Debug) + proprietary GPU linkage audits
cmake --preset linux-debug && cmake --build --preset linux-debug
ctest --preset linux-debug -L "unit|integration" --output-on-failure

# 2. AddressSanitizer + UBSan + leak detection
cmake --preset linux-asan && cmake --build --preset linux-asan
ctest --preset linux-asan -L "unit|sanitizer" --output-on-failure

# 3. ThreadSanitizer
cmake --preset linux-tsan && cmake --build --preset linux-tsan
ctest --preset linux-tsan -L "unit|sanitizer" --output-on-failure

# 4. Headless Chromium E2E (skips cleanly with exit 77 if Python playwright is not installed)
ctest --preset linux-debug -L "e2e" --output-on-failure

# 5. Hardware-in-the-Loop (live GPU encode <= 6.0 ms p95 + live Wayland/PipeWire capture)
ctest --preset linux-release -L "hil" --output-on-failure
```

**Notes on expected test behavior:**
- `llgss_pipewire_audio_loopback` and `llgss_linux_capture_hil` skip cleanly (exit `77`) in headless environments without a live Wayland/D-Bus/PipeWire session. Run them inside your desktop session to test live capture and verify flat FD counts across 5 start/stop cycles.
- `llgss_e2e_webrtc` skips cleanly (exit `77`) unless Python `playwright` is installed.
- Under `linux-tsan`, `WebRtcLoopbackTest` may report upstream data races inside uninstrumented OpenSSL 4.x (`libcrypto.so.4`) and bundled `usrsctp`; LLGSS code itself reports zero races.
- All `*_linkage_audit` tests run `readelf -d` to guarantee `libcuda`, `libnvidia-encode`, and `libnvcuvid` are never hard-linked.

---

## Troubleshooting & Notes

- **LG webOS shows `profile-level-id=64001f` in logs/HUD:** Expected under `level-asymmetry-allowed=1`. The TV advertises `64001f` (High L3.1) as its send cap while `h264_nvenc`/`libx264` continues encoding `64002a` (High L4.2) 1080p60 cleanly.
- **Black screen or `0 fps` on Wayland:** Run with `[llgss][pw-video]` terminal logs visible to inspect the negotiated format, modifier, and buffer state. Make sure you shared an active monitor/window in the portal prompt and are running the latest build (supports `0/1` variable/damage-driven Wayland framerates).
- **DMA-BUF vs SHM on NVIDIA:** Direct `AV_PIX_FMT_DRM_PRIME` zero-copy import targets `h264_vaapi` (AMD/Intel/Mesa). On proprietary NVIDIA (`h264_nvenc`) or software (`libx264`), LLGSS automatically falls back to `MemFd`/SHM → `NV12` without hard-linking `libcuda`.
- **High latency on Wi-Fi:** Try lowering bitrate (e.g. `--bitrate-kbps 10000`) and check the `jb XXms` jitter-buffer readout in the browser HUD (`m` key).
- **Firewall rules left behind after a hard kill:** Run `sudo ./scripts/linux/llgss-firewall.sh down` (only removes rules tagged `LLGSS-MANAGED`).
- **Systemd service example:** See [scripts/linux/llgss.service.example](scripts/linux/llgss.service.example) for running LLGSS as a user service.

---

## Repository Layout

```text
LLGSS/
├── CMakeLists.txt
├── CMakePresets.json              # linux-{debug,asan,tsan,release}, windows-msvc-*
├── cmake/                         # Linkage audit script & narrow TSan suppressions
├── src/
│   ├── core/                      # Clock, video/audio interfaces, SPSC ring buffer, PipelineCoordinator, NetworkConfig
│   ├── codec/                     # HardwareProber, FFmpegVideoEncoder, OpusAudioEncoder, H.264 Annex-B helpers
│   ├── net/                       # WebRtcTransport, SignalingServer, SDP profile & protocol helpers, TLS cert gen
│   ├── platform/linux/            # UniqueFd, SPA parser/RGB32->NV12, token store, DMA-BUF fallback, Portal & PipeWire
│   └── main.cpp                   # Daemon CLI (--synthetic, live Linux capture flags)
├── web/                           # Vanilla HTML5/JS WebRTC client (index.html, app.js)
├── scripts/linux/                 # Unprivileged-daemon ufw wrappers & systemd user unit example
├── spikes/webos_webrtc_probe/     # Phase 0 standalone LG webOS WebRTC validation spike
├── tests/
│   ├── fakes/                     # SyntheticVideoCapture & SyntheticAudioCapture
│   ├── unit/                      # GoogleTest unit & sanitizer suites
│   ├── integration/               # Codec, WebRTC loopback, PipeWire audio, and HIL tests
│   └── e2e/                       # Playwright Chromium E2E test
└── documentations/                # HLD, phased execution plan, testing architecture (.tex + .pdf)
```

---

## Architecture & Target Latency Budget

| Layer | Linux (Implemented) | Windows (Planned Phase 6) |
| --- | --- | --- |
| **Video Capture** | XDG Desktop Portal + PipeWire (`DMA-BUF` / `SHM`) | DXGI Desktop Duplication (`ID3D11Texture2D`) |
| **Audio Capture** | PipeWire monitor sink (48 kHz stereo PCM) | WASAPI Loopback (48 kHz stereo PCM) |
| **Video Encode** | FFmpeg: `h264_nvenc` / `h264_vaapi` / `libx264` | FFmpeg: `h264_nvenc` / `h264_amf` / `h264_qsv` / `libx264` |
| **Audio Encode** | `libopus` (48 kHz stereo, 128 kbps, 10 ms) | `libopus` (48 kHz stereo, 128 kbps, 10 ms) |
| **Transport** | `libdatachannel` (WebRTC UDP/SRTP) + HTTP/WS/HTTPS/WSS | `libdatachannel` (WebRTC UDP/SRTP) + HTTP/WS/HTTPS/WSS |
| **Client** | Vanilla HTML5/JS (LG webOS / desktop browsers) | Vanilla HTML5/JS (LG webOS / desktop browsers) |

| Pipeline Stage | Target Budget (1080p60 LAN) |
| --- | --- |
| Frame Capture (PipeWire / DXGI) | 1.0 – 2.0 ms |
| Color Conversion (RGB → NV12) | 0.5 – 1.5 ms |
| Hardware Video Encode (H.264, 0 B-frames, CBR 15–20 Mbps) | 3.0 – 6.0 ms |
| RTP Packetization & LAN Transit (UDP/SRTP) | 1.0 – 3.0 ms |
| LG webOS Jitter Buffer + HW Decode | 10.0 – 16.0 ms |
| TV Display Scanout (Game Mode) | 8.0 – 12.0 ms |
| **Total Glass-to-Glass Latency** | **23.5 – 40.5 ms** |

---

## Documentation

- High-Level Design: [documentations/HLD.pdf](documentations/HLD.pdf) ([source](documentations/HLD.tex))
- Phased Execution Plan: [documentations/llgss_phased_execution_plan.pdf](documentations/llgss_phased_execution_plan.pdf) ([source](documentations/llgss_phased_execution_plan.tex))
- Testing & Verification Architecture: [documentations/llgss_testing_verification_architecture.pdf](documentations/llgss_testing_verification_architecture.pdf) ([source](documentations/llgss_testing_verification_architecture.tex))

To rebuild PDFs after editing any `.tex` file (uses `tectonic`, or falls back to `xelatex`/`lualatex`/`pdflatex`):

```bash
python3 documentations/code/tex_to_pdf.py
```
