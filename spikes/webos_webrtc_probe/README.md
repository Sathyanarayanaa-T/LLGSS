# LG webOS WebRTC Validation Spike (Phase 0)

Standalone C++20 probe using the exact LLGSS Phase 0 stack (`libdatachannel`, `libavcodec`/`libx264`, `libopus`, OpenSSL) to validate LG webOS TV browser behavior before Phase 1 begins.

- **Same-port HTTP + WS** (default `:8080`) and optional **same-port self-signed HTTPS + WSS** (`--tls`, default `:8443`) so the TV only needs to trust one certificate warning.
- Streams **1920x1080 @ 60 FPS H.264** (default Constrained Baseline L4.2 `42e02a`, switchable live in the UI or via `--profile`) with SMPTE-style color bars, bouncing motion bar, binary frame-ID barcode, and large `FRAME` / monotonic `MS` overlay.
- Streams **48 kHz stereo Opus** (128 kbps, 10 ms frames, `OPUS_APPLICATION_RESTRICTED_LOWDELAY`) with a continuous 440 Hz tone + 1 Hz 880 Hz sync blip.

## Build

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug --target webos_webrtc_probe
```

## Run

### 1. Test plain LAN HTTP + WS first
```bash
./build/linux-debug/spikes/webos_webrtc_probe/webos_webrtc_probe --http-port 8080
```
Open `http://<YOUR_PC_LAN_IP>:8080/` on the LG webOS browser.

### 2. Test self-signed HTTPS + WSS (if plain HTTP blocks `RTCPeerConnection`)
```bash
./build/linux-debug/spikes/webos_webrtc_probe/webos_webrtc_probe --tls --https-port 8443
```
A self-signed RSA-2048 certificate with SANs for `localhost`, `127.0.0.1`, and detected LAN IPv4 addresses is generated automatically in `/tmp/llgss_webos_probe/`. Open `https://<YOUR_PC_LAN_IP>:8443/` on the LG TV and accept the certificate prompt if shown.

### Useful flags
- `--profile 42e02a|42e028|4d002a|64002a` — Initial H.264 `profile-level-id` (also switchable in the web HUD).
- `--encoder libx264|h264_nvenc|h264_vaapi` — Video encoder backend (default `libx264`).
- `--bitrate 15000` — Target CBR bitrate in kbps (default `15000`).
- `--fps 60` — Frame rate (default `60`).
- `--tls-only` — Disable plain HTTP listener when `--tls` is enabled.
- `--cert <file> --key <file>` — Use your own TLS certificate and key.
- `--duration-sec <N>` — Auto-exit after `N` seconds (for scripted smoke tests).

## LG webOS Manual Checklist

1. **Signaling & TLS:** Confirm whether plain `http://` + `ws://` allows `RTCPeerConnection` and connects, or whether `https://` + `wss://` is required (and whether self-signed certs are accepted).
2. **Video Decode:** Enable TV **Game Mode**. Confirm 1080p60 plays smoothly with no macroblocking and record which `profile-level-id` values decode cleanly (`42e02a`, `42e028`, `4d002a`, `64002a`).
3. **Audio Sync:** Unmute if prompted. Confirm 48 kHz stereo Opus tone plays cleanly without crackling or progressive A/V drift over 5 minutes.
4. **Recovery:** Toggle TV Wi-Fi or reload the page. Confirm the host logs clean peer teardown and reconnects without restarting the probe.
5. **Latency Check:** Put PC browser and LG TV side by side on the same URL, point a 120/240 FPS phone camera at both displaying the `MS` / `FRAME` overlay, and note the glass-to-glass delta (target <= 40 ms).
