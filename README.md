# LLGSS — Low-Latency Game Streaming Service

A lean, self-hosted C++20 game streaming daemon designed to capture real-time desktop video (**1080p @ 60 FPS**) and system audio (**48 kHz stereo**) on a Linux or Windows gaming PC and stream them over LAN to an **LG webOS TV browser** via **WebRTC** with a target glass-to-glass latency of **under 40 ms**.

## Documentation

- High-Level Design (PDF): [documentations/HLD.pdf](documentations/HLD.pdf)
- High-Level Design (LaTeX source): [documentations/HLD.tex](documentations/HLD.tex)
- LaTeX-to-PDF converter: [documentations/code/tex_to_pdf.py](documentations/code/tex_to_pdf.py)

## Core Engineering Tenets

- **Zero-Copy Over Convenience:** Keep video frames in GPU VRAM from capture through hardware encoding (`DMA-BUF` on Linux, `D3D11` textures on Windows).
- **Drop Frames Over Buffering:** Internal queues are bounded to 1–2 frames (drop-oldest) with no B-frames or lookahead buffers.
- **Thin OS Adapters, Thick Shared Core:** Platform-specific capture APIs sit behind narrow C++20 interfaces while rate control, WebRTC transport, signaling, and the web client are shared across OSes.
- **Graceful Hardware Degradation:** Dynamically probe GPU encoders at runtime (`NVENC` → `VA-API`/`AMF`/`QSV` → `libx264`).

## Architecture Overview

| Layer | Linux | Windows |
| --- | --- | --- |
| **Video Capture** | XDG Desktop Portal + PipeWire (`DMA-BUF`) | DXGI Desktop Duplication (`ID3D11Texture2D`) |
| **Audio Capture** | PipeWire (48 kHz PCM) | WASAPI Loopback (48 kHz PCM) |
| **Video Encode** | FFmpeg (`libavcodec`): NVENC / VA-API / `libx264` | FFmpeg (`libavcodec`): NVENC / AMF / QSV / `libx264` |
| **Audio Encode** | `libopus` (48 kHz stereo, 10–20 ms frames) | `libopus` (48 kHz stereo, 10–20 ms frames) |
| **Transport & Signaling** | `libdatachannel` (WebRTC UDP/SRTP) + embedded HTTP/WebSocket server | `libdatachannel` (WebRTC UDP/SRTP) + embedded HTTP/WebSocket server |
| **Client** | Vanilla HTML5/JS served over LAN to LG webOS TV browser | Vanilla HTML5/JS served over LAN to LG webOS TV browser |

## Target Latency Budget (1080p60 LAN)

| Pipeline Stage | Target Budget |
| --- | --- |
| Frame Capture (PipeWire / DXGI) | 1.0 – 2.0 ms |
| Color Conversion (RGB → NV12 on GPU) | 0.5 – 1.5 ms |
| Hardware Video Encode (H.264, 0 B-frames, CBR 15–20 Mbps) | 3.0 – 6.0 ms |
| RTP Packetization & LAN Transit (UDP/SRTP) | 1.0 – 3.0 ms |
| LG webOS Jitter Buffer + HW Decode | 10.0 – 16.0 ms |
| TV Display Scanout (Game Mode) | 8.0 – 12.0 ms |
| **Total Glass-to-Glass Latency** | **23.5 – 40.5 ms** |

## Scope

### v1 (Current Design)
- **Video:** 1920×1080 @ up to 60 FPS, H.264 (AVC) YUV 4:2:0, low-latency CBR (15–20 Mbps)
- **Audio:** 48 kHz stereo loopback encoded with Opus (128 kbps, 10–20 ms)
- **Host:** Single native C++20 binary for Linux and Windows 10/11
- **Client:** Zero-install HTML5/JS client in the LG webOS browser
- **Observability:** JSON telemetry endpoint (`/metrics`) tracking capture/encode latency, dropped frames, bitrate, and RTCP RTT/packet loss

### v2 (Planned Extensions)
- **Wireless Extended Display (Second Screen):** Virtual monitor support via the abstract `DisplayTarget` interface (VDD on Windows, compositor virtual outputs / `VKMS` on Linux).
- **Input Capture & Injection:** Controller/keyboard/mouse events over an unordered, zero-retransmit WebRTC DataChannel injected via `uinput` (Linux) or `SendInput` / ViGEmBus (Windows).

## Compiling the HLD PDF

The Python script in `documentations/code/` uses `tectonic` (or falls back to `xelatex`, `lualatex`, or `pdflatex`):

```bash
python3 documentations/code/tex_to_pdf.py
```

You can also specify a custom `.tex` file or output directory:

```bash
python3 documentations/code/tex_to_pdf.py path/to/doc.tex -o documentations/
```
