#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>

#include "platform/linux/pipewire_video_capture.hpp"
#include "platform/linux/xdg_portal_session.hpp"

namespace {

constexpr int kCTestSkipCode = 77;

bool HasLiveDesktopSession() {
    const char* wayland = std::getenv("WAYLAND_DISPLAY");
    const char* dbus = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    if (wayland == nullptr || wayland[0] == '\0' || dbus == nullptr || dbus[0] == '\0' ||
        runtime_dir == nullptr || runtime_dir[0] == '\0') {
        return false;
    }
    const std::filesystem::path pw_sock = std::filesystem::path(runtime_dir) / "pipewire-0";
    struct stat st{};
    return ::stat(pw_sock.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
}

int CountOpenFds() {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr) {
        return -1;
    }
    int count = 0;
    while (::readdir(dir) != nullptr) {
        ++count;
    }
    ::closedir(dir);
    return count;
}

} // namespace

int main() {
    if (!HasLiveDesktopSession()) {
        std::cout << "[SKIP] No live Wayland/D-Bus/PipeWire desktop session available for HIL test.\n";
        return kCTestSkipCode;
    }

    using namespace llgss::platform::linux_cap;

    PortalSessionOptions portal_opts;
    portal_opts.target.width = 1920;
    portal_opts.target.height = 1080;
    portal_opts.target.fps = 60;
    portal_opts.include_cursor = true;

    XdgPortalSession portal;
    PortalStreamInfo stream_info;
    if (!portal.Open(portal_opts, stream_info)) {
        std::cout << "[SKIP] XDG ScreenCast portal unavailable or cancelled: "
                  << portal.last_error() << '\n';
        return kCTestSkipCode;
    }

    const int baseline_fds = CountOpenFds();
    llgss::core::DisplayTarget target;
    target.width = stream_info.width > 0 ? stream_info.width : 1920;
    target.height = stream_info.height > 0 ? stream_info.height : 1080;
    target.fps = 60;

    // 1. DMA-BUF zero-copy check.
    {
        PipeWireVideoCaptureOptions opts;
        opts.node_id = stream_info.node_id;
        opts.force_shm = false;
        PipeWireVideoCapture capture(opts);
        capture.SetRemoteFd(stream_info.pipewire_fd.Dup());
        if (!capture.Initialize(target)) {
            std::cerr << "[FAIL] DMA-BUF capture Initialize failed: " << capture.last_error() << '\n';
            portal.Stop();
            return 1;
        }
        int frames = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (frames < 5 && std::chrono::steady_clock::now() < deadline) {
            llgss::core::GpuFrame frame;
            if (capture.AcquireFrame(frame, 500)) {
                ++frames;
            }
        }
        const auto stats = capture.Stats();
        capture.Stop();
        std::cout << "[INFO] DMA-BUF pass: frames=" << frames
                  << " zero_copy_frames=" << stats.zero_copy_frames
                  << " shm_fallback_frames=" << stats.shm_fallback_frames
                  << " mode=" << CaptureMemoryModeName(stats.active_mode) << '\n';
        if (stats.zero_copy_frames == 0) {
            std::cerr << "[FAIL] Expected zero_copy_frames > 0 on live desktop session.\n";
            portal.Stop();
            return 1;
        }
    }

    // 2. Forced SHM fallback check.
    {
        PipeWireVideoCaptureOptions opts;
        opts.node_id = stream_info.node_id;
        opts.force_shm = true;
        PipeWireVideoCapture capture(opts);
        capture.SetRemoteFd(stream_info.pipewire_fd.Dup());
        if (!capture.Initialize(target)) {
            std::cerr << "[FAIL] --force-shm capture Initialize failed: " << capture.last_error()
                      << '\n';
            portal.Stop();
            return 1;
        }
        int frames = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (frames < 5 && std::chrono::steady_clock::now() < deadline) {
            llgss::core::GpuFrame frame;
            if (capture.AcquireFrame(frame, 500)) {
                ++frames;
            }
        }
        const auto stats = capture.Stats();
        capture.Stop();
        std::cout << "[INFO] --force-shm pass: frames=" << frames
                  << " zero_copy_frames=" << stats.zero_copy_frames
                  << " shm_fallback_frames=" << stats.shm_fallback_frames << '\n';
        if (stats.shm_fallback_frames == 0 || stats.zero_copy_frames != 0) {
            std::cerr << "[FAIL] --force-shm did not stay strictly on SHM path.\n";
            portal.Stop();
            return 1;
        }
    }

    // 3. Flat FD count across 5 start/stop cycles.
    const int cycle_baseline_fds = CountOpenFds();
    for (int cycle = 1; cycle <= 5; ++cycle) {
        PipeWireVideoCaptureOptions opts;
        opts.node_id = stream_info.node_id;
        opts.force_shm = false;
        PipeWireVideoCapture capture(opts);
        capture.SetRemoteFd(stream_info.pipewire_fd.Dup());
        if (!capture.Initialize(target)) {
            std::cerr << "[FAIL] cycle " << cycle << " Initialize failed\n";
            portal.Stop();
            return 1;
        }
        llgss::core::GpuFrame frame;
        (void)capture.AcquireFrame(frame, 1000);
        frame.Reset();
        capture.Stop();
        const int cycle_fds = CountOpenFds();
        std::cout << "[INFO] cycle " << cycle << " open FDs=" << cycle_fds
                  << " (baseline=" << cycle_baseline_fds << ", initial=" << baseline_fds << ")\n";
        if (cycle_baseline_fds > 0 && cycle_fds > cycle_baseline_fds) {
            std::cerr << "[FAIL] FD count grew on cycle " << cycle << ": " << cycle_baseline_fds
                      << " -> " << cycle_fds << '\n';
            portal.Stop();
            return 1;
        }
    }

    portal.Stop();
    std::cout << "[PASS] Phase 4 live Linux capture HIL passed.\n";
    return 0;
}
