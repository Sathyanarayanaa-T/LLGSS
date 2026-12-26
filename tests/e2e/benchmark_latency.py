#!/usr/bin/env python3
"""Automated latency benchmark and 30-minute soak validator for LLGSS `/metrics`.

Supports two modes:
  1. Managed daemon: --binary <path/to/llgss> --web-dir <path/to/web>
     Spawns `llgss --synthetic`, connects Playwright headless Chromium if installed
     (unless --no-browser is set), polls `/metrics` and `/proc/<pid>/status` (VmRSS).
  2. Live attach: --url http://<host>:<port> [--pid <daemon_pid>]
     Polls an already-running daemon's `/metrics` endpoint (e.g. during an LG webOS session).
"""

import argparse
import json
import os
import signal
import socket
import subprocess
import sys
import time
import urllib.request
from typing import Any, Dict, List, Optional

REQUIRED_METRIC_KEYS = (
    "capture_ms_p50",
    "capture_ms_p95",
    "capture_ms_p99",
    "encode_ms_p50",
    "encode_ms_p95",
    "encode_ms_p99",
    "packetize_ms_p50",
    "packetize_ms_p95",
    "packetize_ms_p99",
    "video_frames_captured",
    "video_frames_dropped",
    "video_packets_encoded",
    "video_packets_dropped",
    "video_packets_dispatched",
    "audio_frames_captured",
    "audio_packets_encoded",
    "audio_packets_dropped",
    "audio_packets_dispatched",
    "current_bitrate_kbps",
    "target_bitrate_kbps",
    "min_bitrate_kbps",
    "max_bitrate_kbps",
    "active_encoder",
    "profile_level_id",
    "capture_mode",
    "zero_copy_active",
    "zero_copy_frames",
    "shm_fallback_frames",
    "pli_count",
    "idr_count",
    "encoder_reinit_count",
    "session_reconnect_count",
    "rtcp_rtt_ms",
    "rtcp_packet_loss_pct",
)


def find_free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def fetch_json(url: str, timeout_s: float = 2.0) -> Dict[str, Any]:
    with urllib.request.urlopen(url, timeout=timeout_s) as resp:
        if resp.status != 200:
            raise RuntimeError(f"Unexpected HTTP status {resp.status} from {url}")
        return json.loads(resp.read().decode("utf-8"))


def wait_for_health(url: str, timeout_s: float = 10.0) -> None:
    deadline = time.monotonic() + timeout_s
    last_err: Optional[Exception] = None
    while time.monotonic() < deadline:
        try:
            data = fetch_json(url, timeout_s=1.0)
            if data.get("ok") is True:
                return
        except Exception as exc:
            last_err = exc
            time.sleep(0.1)
    raise RuntimeError(f"Daemon health check did not become ready at {url}: {last_err}")


def read_rss_kib(pid: int) -> Optional[int]:
    status_path = f"/proc/{pid}/status"
    try:
        with open(status_path, "r", encoding="utf-8") as fh:
            for line in fh:
                if line.startswith("VmRSS:"):
                    parts = line.split()
                    if len(parts) >= 2:
                        return int(parts[1])
    except OSError:
        return None
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description="LLGSS /metrics latency benchmark and soak test")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--binary", help="Path to llgss daemon binary (launches --synthetic)")
    group.add_argument("--url", help="Attach to existing daemon HTTP base URL (e.g. http://127.0.0.1:8080)")

    parser.add_argument("--web-dir", default="web", help="Path to static web/ dir (default: web)")
    parser.add_argument("--encoder", default="auto", help="Encoder backend for --binary (default: auto)")
    parser.add_argument("--width", type=int, default=1920)
    parser.add_argument("--height", type=int, default=1080)
    parser.add_argument("--fps", type=int, default=60)
    parser.add_argument("--bitrate-kbps", type=int, default=18000)
    parser.add_argument("--duration-sec", type=float, default=15.0, help="Benchmark duration in seconds")
    parser.add_argument("--soak", action="store_true", help="Override duration to 1800s (30 minutes)")
    parser.add_argument("--interval-sec", type=float, default=1.0, help="Polling interval in seconds")
    parser.add_argument("--warmup-sec", type=float, default=2.0, help="Warmup before RSS baseline")
    parser.add_argument(
        "--progress-sec",
        type=float,
        default=None,
        help="Print live progress to stderr every N seconds (default: 5s if duration >= 20s, else off; 0 disables)",
    )
    parser.add_argument("--pid", type=int, default=None, help="Optional PID to track VmRSS in --url mode")
    parser.add_argument("--max-rss-growth-pct", type=float, default=5.0)
    parser.add_argument("--max-drop-pct", type=float, default=1.0)
    parser.add_argument("--max-capture-p95-ms", type=float, default=2.0)
    parser.add_argument("--max-encode-p95-ms", type=float, default=6.0)
    parser.add_argument("--max-packetize-p95-ms", type=float, default=3.0)
    parser.add_argument("--no-browser", action="store_true", help="Do not launch Playwright client")
    parser.add_argument("--require-browser", action="store_true", help="Exit 77 if Playwright missing")
    parser.add_argument("--report-json", default=None, help="Optional path to write JSON report")
    args = parser.parse_args()

    duration_sec = 1800.0 if args.soak else args.duration_sec
    warmup_sec = min(args.warmup_sec, max(0.0, duration_sec * 0.25))
    progress_sec = (
        args.progress_sec
        if args.progress_sec is not None
        else (5.0 if duration_sec >= 20.0 else 0.0)
    )

    proc: Optional[subprocess.Popen] = None
    playwright_cm = None
    browser = None
    browser_connected = False
    target_pid: Optional[int] = args.pid
    base_url = args.url.rstrip("/") if args.url else ""

    if args.binary:
        if not os.path.isfile(args.binary):
            print(f"[benchmark] SKIP: binary not found: {args.binary}", flush=True)
            return 77
        use_browser = not args.no_browser
        sync_playwright_fn = None
        if use_browser:
            try:
                from playwright.sync_api import sync_playwright  # type: ignore

                sync_playwright_fn = sync_playwright
            except ImportError:
                if args.require_browser:
                    print(
                        "[benchmark] SKIP: Python 'playwright' is not installed.\n"
                        "            Install with: pip install playwright && playwright install chromium",
                        flush=True,
                    )
                    return 77
                print(
                    "[benchmark] note: playwright not installed; running /metrics + RSS smoke pass (no peer connected)",
                    flush=True,
                )
                use_browser = False

        http_port = find_free_tcp_port()
        cmd = [
            args.binary,
            "--synthetic",
            "--bind",
            "127.0.0.1",
            "--http-port",
            str(http_port),
            "--no-tls",
            "--lan-only",
            "--web-dir",
            args.web_dir,
            "--encoder",
            args.encoder,
            "--width",
            str(args.width),
            "--height",
            str(args.height),
            "--fps",
            str(args.fps),
            "--bitrate-kbps",
            str(args.bitrate_kbps),
        ]
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        target_pid = proc.pid
        base_url = f"http://127.0.0.1:{http_port}"
    else:
        sync_playwright_fn = None
        use_browser = False

    rss_samples_kib: List[int] = []
    metric_samples: List[Dict[str, Any]] = []
    failures: List[str] = []

    try:
        wait_for_health(f"{base_url}/health", timeout_s=10.0)

        if use_browser and sync_playwright_fn is not None:
            playwright_cm = sync_playwright_fn().start()
            browser = playwright_cm.chromium.launch(
                headless=True,
                args=[
                    "--autoplay-policy=no-user-gesture-required",
                    "--use-fake-ui-for-media-stream",
                    "--disable-features=WebRtcHideLocalIpsWithMdns",
                    "--no-sandbox",
                ],
            )
            page = browser.new_page()
            page.goto(base_url, wait_until="domcontentloaded", timeout=10000)
            page.wait_for_function(
                """() => {
                    const el = document.getElementById('statIce');
                    return el && (el.textContent === 'connected' || el.textContent === 'completed');
                }""",
                timeout=10000,
            )
            browser_connected = True

        start_tp = time.monotonic()
        end_tp = start_tp + duration_sec
        next_progress_tp = start_tp + progress_sec if progress_sec > 0.0 else float("inf")
        last_metrics: Optional[Dict[str, Any]] = None
        warmup_captured: Optional[int] = None
        warmup_dropped: Optional[int] = None

        while time.monotonic() < end_tp:
            now_tp = time.monotonic()
            elapsed = now_tp - start_tp
            metrics = fetch_json(f"{base_url}/metrics", timeout_s=2.0)
            last_metrics = metrics
            metric_samples.append(metrics)

            missing = [k for k in REQUIRED_METRIC_KEYS if k not in metrics]
            if missing and not failures:
                failures.append(f"Missing /metrics keys: {missing}")

            rss_now: Optional[int] = None
            if elapsed >= warmup_sec:
                if warmup_captured is None:
                    warmup_captured = int(metrics.get("video_frames_captured", 0))
                    warmup_dropped = int(metrics.get("video_frames_dropped", 0)) + int(
                        metrics.get("video_packets_dropped", 0)
                    )
                if target_pid is not None:
                    rss_now = read_rss_kib(target_pid)
                    if rss_now is not None:
                        rss_samples_kib.append(rss_now)

            if progress_sec > 0.0 and now_tp >= next_progress_tp:
                cap_now = int(metrics.get("video_frames_captured", 0))
                drop_now = int(metrics.get("video_frames_dropped", 0)) + int(
                    metrics.get("video_packets_dropped", 0)
                )
                rss_str = (
                    f"{rss_now / 1024.0:.1f}MiB"
                    if rss_now is not None
                    else (f"{rss_samples_kib[-1] / 1024.0:.1f}MiB" if rss_samples_kib else "n/a")
                )
                print(
                    f"[soak {elapsed:6.1f}/{duration_sec:.0f}s] "
                    f"cap={cap_now} drop={drop_now} "
                    f"enc_p95={float(metrics.get('encode_ms_p95', 0.0)):.2f}ms "
                    f"cap_p95={float(metrics.get('capture_ms_p95', 0.0)):.2f}ms "
                    f"pkt_p95={float(metrics.get('packetize_ms_p95', 0.0)):.2f}ms "
                    f"br={metrics.get('current_bitrate_kbps', 0)}kbps "
                    f"rtt={float(metrics.get('rtcp_rtt_ms', 0.0)):.1f}ms "
                    f"loss={float(metrics.get('rtcp_packet_loss_pct', 0.0)):.2f}% "
                    f"rss={rss_str} "
                    f"pli={metrics.get('pli_count', 0)} idr={metrics.get('idr_count', 0)}",
                    file=sys.stderr,
                    flush=True,
                )
                while next_progress_tp <= now_tp:
                    next_progress_tp += progress_sec

            remaining = end_tp - time.monotonic()
            if remaining <= 0:
                break
            time.sleep(min(args.interval_sec, remaining))

        # Final sample right at end.
        if last_metrics is None:
            last_metrics = fetch_json(f"{base_url}/metrics", timeout_s=2.0)
            metric_samples.append(last_metrics)
        if target_pid is not None and not rss_samples_kib:
            rss = read_rss_kib(target_pid)
            if rss is not None:
                rss_samples_kib.append(rss)

        rss_start_kib = rss_samples_kib[0] if rss_samples_kib else 0
        rss_end_kib = rss_samples_kib[-1] if rss_samples_kib else 0
        rss_peak_kib = max(rss_samples_kib) if rss_samples_kib else 0
        rss_growth_pct = (
            ((rss_peak_kib - rss_start_kib) / float(rss_start_kib)) * 100.0
            if rss_start_kib > 0
            else 0.0
        )

        captured = int(last_metrics.get("video_frames_captured", 0))
        dropped = int(last_metrics.get("video_frames_dropped", 0)) + int(
            last_metrics.get("video_packets_dropped", 0)
        )
        base_cap = warmup_captured if warmup_captured is not None else 0
        base_drop = warmup_dropped if warmup_dropped is not None else 0
        steady_captured = max(0, captured - base_cap)
        steady_dropped = max(0, dropped - base_drop)
        drop_pct = (
            (steady_dropped / float(steady_captured)) * 100.0
            if steady_captured > 0
            else ((dropped / float(captured)) * 100.0 if captured > 0 else 0.0)
        )

        cap_p95 = float(last_metrics.get("capture_ms_p95", 0.0))
        enc_p95 = float(last_metrics.get("encode_ms_p95", 0.0))
        pkt_p95 = float(last_metrics.get("packetize_ms_p95", 0.0))

        if rss_samples_kib and rss_growth_pct > args.max_rss_growth_pct:
            failures.append(
                f"RSS growth {rss_growth_pct:.2f}% exceeds limit {args.max_rss_growth_pct:.2f}%"
            )

        if captured > 0:
            if drop_pct > args.max_drop_pct:
                failures.append(f"Dropped frames {drop_pct:.2f}% exceeds limit {args.max_drop_pct:.2f}%")
            if cap_p95 > args.max_capture_p95_ms:
                failures.append(
                    f"capture_ms_p95 {cap_p95:.3f} ms exceeds HLD budget {args.max_capture_p95_ms:.3f} ms"
                )
            if enc_p95 > args.max_encode_p95_ms:
                failures.append(
                    f"encode_ms_p95 {enc_p95:.3f} ms exceeds HLD budget {args.max_encode_p95_ms:.3f} ms"
                )
            if pkt_p95 > args.max_packetize_p95_ms:
                failures.append(
                    f"packetize_ms_p95 {pkt_p95:.3f} ms exceeds HLD budget {args.max_packetize_p95_ms:.3f} ms"
                )

        summary = {
            "passed": len(failures) == 0,
            "duration_sec": duration_sec,
            "samples": len(metric_samples),
            "browser_connected": browser_connected,
            "rss_start_kib": rss_start_kib,
            "rss_end_kib": rss_end_kib,
            "rss_peak_kib": rss_peak_kib,
            "rss_growth_pct": round(rss_growth_pct, 3),
            "video_frames_captured": captured,
            "video_frames_dropped_total": dropped,
            "steady_frames_captured": steady_captured,
            "steady_frames_dropped": steady_dropped,
            "drop_pct": round(drop_pct, 3),
            "capture_ms_p95": cap_p95,
            "encode_ms_p95": enc_p95,
            "packetize_ms_p95": pkt_p95,
            "active_encoder": last_metrics.get("active_encoder", ""),
            "current_bitrate_kbps": last_metrics.get("current_bitrate_kbps", 0),
            "pli_count": last_metrics.get("pli_count", 0),
            "idr_count": last_metrics.get("idr_count", 0),
            "failures": failures,
            "last_metrics": last_metrics,
        }

        if args.report_json:
            with open(args.report_json, "w", encoding="utf-8") as fh:
                json.dump(summary, fh, indent=2)

        print(json.dumps(summary, indent=2), flush=True)
        return 0 if not failures else 1

    finally:
        if browser is not None:
            try:
                browser.close()
            except Exception:
                pass
        if playwright_cm is not None:
            try:
                playwright_cm.stop()
            except Exception:
                pass
        if proc is not None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5.0)


if __name__ == "__main__":
    sys.exit(main())
