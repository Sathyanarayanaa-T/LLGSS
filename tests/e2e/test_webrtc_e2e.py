#!/usr/bin/env python3
"""Playwright headless Chromium E2E test for Phase 3 LLGSS WebRTC streaming."""

import argparse
import signal
import socket
import subprocess
import sys
import time
import urllib.request


def find_free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_health(url: str, timeout_s: float = 10.0) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=1.0) as resp:
                if resp.status == 200:
                    return
        except Exception:
            time.sleep(0.1)
    raise RuntimeError(f"Daemon health check did not become ready at {url}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, help="Path to llgss binary")
    parser.add_argument("--web-dir", required=True, help="Path to web/ static dir")
    args = parser.parse_args()

    try:
        from playwright.sync_api import sync_playwright
    except ImportError:
        print(
            "[e2e] SKIP: Python 'playwright' package is not installed in this environment.\n"
            "      Install with: pip install playwright && playwright install chromium",
            flush=True,
        )
        return 77  # CTest SKIP_RETURN_CODE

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
        "libx264",
        "--width",
        "1920",
        "--height",
        "1080",
        "--fps",
        "60",
        "--bitrate-kbps",
        "15000",
    ]

    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    console_errors = []
    page_errors = []

    try:
        base_url = f"http://127.0.0.1:{http_port}"
        wait_for_health(f"{base_url}/health", timeout_s=10.0)

        with sync_playwright() as p:
            browser = p.chromium.launch(
                headless=True,
                args=[
                    "--autoplay-policy=no-user-gesture-required",
                    "--use-fake-ui-for-media-stream",
                    "--disable-features=WebRtcHideLocalIpsWithMdns",
                    "--no-sandbox",
                ],
            )
            try:
                page = browser.new_page()
                page.on(
                    "console",
                    lambda msg: console_errors.append(msg.text) if msg.type == "error" else None,
                )
                page.on("pageerror", lambda err: page_errors.append(str(err)))

                page.goto(base_url, wait_until="domcontentloaded", timeout=10000)

                # Wait for ICE connected state.
                page.wait_for_function(
                    """() => {
                        const el = document.getElementById('statIce');
                        return el && (el.textContent === 'connected' || el.textContent === 'completed');
                    }""",
                    timeout=10000,
                )

                # Measure framesDecoded over 2 seconds after connection.
                start_frames = int(
                    page.locator("#statFrames").text_content() or "0"
                )
                deadline = time.monotonic() + 2.5
                frames_now = start_frames
                audio_state = ""
                while time.monotonic() < deadline:
                    time.sleep(0.25)
                    frames_now = int(page.locator("#statFrames").text_content() or "0")
                    audio_state = (page.locator("#statAudio").text_content() or "").strip()
                    if frames_now - start_frames >= 60 and audio_state.startswith("live"):
                        break

                decoded_delta = frames_now - start_frames
                print(
                    f"[e2e] framesDecoded delta={decoded_delta} audio='{audio_state}' "
                    f"console_errors={len(console_errors)} page_errors={len(page_errors)}",
                    flush=True,
                )

                if decoded_delta < 60:
                    raise AssertionError(
                        f"Expected >= 60 decoded frames within 2s, got {decoded_delta}"
                    )
                if not audio_state.startswith("live"):
                    raise AssertionError(f"Expected live audio track, got '{audio_state}'")
                if console_errors:
                    raise AssertionError(f"Browser console errors: {console_errors}")
                if page_errors:
                    raise AssertionError(f"Browser page errors: {page_errors}")
            finally:
                browser.close()
    finally:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5.0)

    return 0


if __name__ == "__main__":
    sys.exit(main())
