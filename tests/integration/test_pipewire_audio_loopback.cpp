#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

#include "platform/linux/pipewire_audio_capture.hpp"

namespace {

constexpr int kCTestSkipCode = 77;

bool PipeWireSocketAvailable() {
    if (const char* remote = std::getenv("PIPEWIRE_REMOTE"); remote != nullptr && remote[0] != '\0') {
        return true;
    }
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    if (runtime_dir == nullptr || runtime_dir[0] == '\0') {
        return false;
    }
    const std::filesystem::path sock = std::filesystem::path(runtime_dir) / "pipewire-0";
    struct stat st{};
    return ::stat(sock.c_str(), &st) == 0 && S_ISSOCK(st.st_mode);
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

std::string RunAndReadFirstLine(const std::string& cmd) {
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        return {};
    }
    char buf[256]{};
    std::string line;
    if (::fgets(buf, sizeof(buf), pipe) != nullptr) {
        line = buf;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.pop_back();
        }
    }
    const int rc = ::pclose(pipe);
    if (rc != 0) {
        return {};
    }
    return line;
}

} // namespace

int main() {
    if (!PipeWireSocketAvailable()) {
        std::cout << "[SKIP] No live PipeWire daemon socket reachable in this environment.\n";
        return kCTestSkipCode;
    }

    const std::string sink_name = "llgss_test_sink_" + std::to_string(::getpid());
    const std::string load_cmd =
        "pactl load-module module-null-sink sink_name=" + sink_name +
        " rate=48000 channels=2 2>/dev/null";
    const std::string module_id = RunAndReadFirstLine(load_cmd);
    if (module_id.empty()) {
        std::cout << "[SKIP] Unable to create temporary PipeWire null sink via pactl.\n";
        return kCTestSkipCode;
    }

    auto cleanup_sink = [&module_id]() {
        const std::string unload_cmd = "pactl unload-module " + module_id + " 2>/dev/null";
        (void)std::system(unload_cmd.c_str());
    };

    const int baseline_fds = CountOpenFds();

    llgss::platform::linux_cap::PipeWireAudioCaptureOptions opts;
    opts.target_node = sink_name + ".monitor";
    opts.capture_sink = false;
    llgss::platform::linux_cap::PipeWireAudioCapture capture(opts);

    llgss::core::AudioFormat fmt;
    fmt.sample_rate = 48000;
    fmt.channels = 2;
    fmt.frame_samples = 480;

    if (!capture.Initialize(fmt)) {
        std::cerr << "[FAIL] PipeWireAudioCapture::Initialize failed: " << capture.last_error()
                  << '\n';
        cleanup_sink();
        return 1;
    }

    int captured = 0;
    uint64_t prev_pts = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (captured < 20 && std::chrono::steady_clock::now() < deadline) {
        llgss::core::AudioFrame frame;
        if (!capture.AcquireFrame(frame, 200)) {
            continue;
        }
        if (frame.sample_rate != 48000U || frame.channels != 2U || frame.num_samples != 480U ||
            frame.pcm_s16.size() != 960U) {
            std::cerr << "[FAIL] Unexpected AudioFrame format/size.\n";
            capture.Stop();
            cleanup_sink();
            return 1;
        }
        if (prev_pts > 0 && frame.pts_us < prev_pts) {
            std::cerr << "[FAIL] Non-monotonic AudioFrame timestamp.\n";
            capture.Stop();
            cleanup_sink();
            return 1;
        }
        prev_pts = frame.pts_us;
        ++captured;
    }

    capture.Stop();
    cleanup_sink();

    if (captured < 10) {
        std::cerr << "[FAIL] Expected >= 10 captured 10 ms frames from null sink, got " << captured
                  << '\n';
        return 1;
    }

    const int after_fds = CountOpenFds();
    if (baseline_fds > 0 && after_fds > baseline_fds + 2) {
        std::cerr << "[FAIL] FD leak detected: before=" << baseline_fds << " after=" << after_fds
                  << '\n';
        return 1;
    }

    std::cout << "[PASS] PipeWire null-sink audio loopback captured " << captured
              << " frames @ 48kHz stereo 10ms (FDs: " << baseline_fds << " -> " << after_fds
              << ")\n";
    return 0;
}
