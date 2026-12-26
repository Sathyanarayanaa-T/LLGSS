#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include <rtc/rtc.hpp>

#include "codec/encoder_config.hpp"
#include "codec/ffmpeg_video_encoder.hpp"
#include "codec/opus_audio_encoder.hpp"
#include "core/bitrate_controller.hpp"
#include "core/clock.hpp"
#include "core/network_config.hpp"
#include "core/pipeline_coordinator.hpp"
#include "core/telemetry.hpp"
#include "net/sdp_profile.hpp"
#include "net/signaling_server.hpp"

#if LLGSS_ENABLE_SYNTHETIC_MODE
#include "fakes/synthetic_audio_capture.hpp"
#include "fakes/synthetic_video_capture.hpp"
#endif

#if defined(__linux__) && LLGSS_HAS_LINUX_CAPTURE
#include "platform/linux/dmabuf_fallback.hpp"
#include "platform/linux/pipewire_audio_capture.hpp"
#include "platform/linux/pipewire_video_capture.hpp"
#include "platform/linux/xdg_portal_session.hpp"
#endif

namespace {

std::atomic<bool> g_stop_requested{false};

void OnSignal(int) {
    g_stop_requested.store(true, std::memory_order_release);
}

std::filesystem::path ResolveDefaultWebDir(const char* argv0) {
    std::error_code ec;
    const std::filesystem::path cwd_web = std::filesystem::path("web");
    if (std::filesystem::is_directory(cwd_web, ec)) {
        return cwd_web;
    }
    if (argv0 != nullptr && argv0[0] != '\0') {
        const auto exe_path = std::filesystem::weakly_canonical(std::filesystem::path(argv0), ec);
        if (!ec && exe_path.has_parent_path()) {
            const auto exe_dir = exe_path.parent_path();
            const std::filesystem::path candidates[] = {
                exe_dir / "web",
                exe_dir / ".." / "share" / "llgss" / "web",
                exe_dir / ".." / ".." / "web",
            };
            for (const auto& candidate : candidates) {
                ec.clear();
                if (std::filesystem::is_directory(candidate, ec)) {
                    return std::filesystem::weakly_canonical(candidate, ec);
                }
            }
        }
    }
    return std::filesystem::path(LLGSS_DEFAULT_WEB_DIR);
}

struct DaemonOptions {
    bool synthetic = false;
    bool enable_http = true;
    bool enable_tls = true;
    bool lan_only = true;
    bool force_shm = false;
    bool no_audio = false;
    std::string bind_address = "0.0.0.0";
    std::filesystem::path web_dir;
    std::filesystem::path portal_token_path;
    std::string audio_target;
    llgss::core::NetworkConfig network{};
    std::string profile = "auto";
    std::string encoder = "auto";
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t fps = 60;
    uint32_t bitrate_kbps = 18000;
    uint32_t duration_sec = 0;
};

bool ParseUint32(std::string_view text, uint32_t& out) {
    if (text.empty()) {
        return false;
    }
    uint64_t val = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        val = val * 10ULL + static_cast<uint64_t>(ch - '0');
        if (val > 0xFFFFFFFFULL) {
            return false;
        }
    }
    out = static_cast<uint32_t>(val);
    return true;
}

bool ParsePort(std::string_view text, uint16_t& out) {
    uint32_t val = 0;
    if (!ParseUint32(text, val) || val > 65535U) {
        return false;
    }
    out = static_cast<uint16_t>(val);
    return true;
}

llgss::codec::VideoEncoderBackend ParseEncoderBackend(std::string_view name) {
    if (name == "nvenc" || name == "h264_nvenc") return llgss::codec::VideoEncoderBackend::kNvenc;
    if (name == "vaapi" || name == "h264_vaapi") return llgss::codec::VideoEncoderBackend::kVaapi;
    if (name == "amf" || name == "h264_amf") return llgss::codec::VideoEncoderBackend::kAmf;
    if (name == "qsv" || name == "h264_qsv") return llgss::codec::VideoEncoderBackend::kQsv;
    if (name == "x264" || name == "libx264") return llgss::codec::VideoEncoderBackend::kLibx264;
    return llgss::codec::VideoEncoderBackend::kAuto;
}

void PrintUsage(const char* argv0) {
    std::cout
        << "Usage: " << argv0 << " [options]\n"
        << "  --synthetic                 Stream synthetic 1080p60 NV12 + 440 Hz stereo audio\n"
        << "  --force-shm                 Force MemFd/SHM capture path (skip DMA-BUF negotiation)\n"
        << "  --portal-token-path <path>  Override XDG ScreenCast restore_token path\n"
        << "  --audio-target <node>       Override PipeWire audio target/monitor node\n"
        << "  --no-audio                  Disable desktop audio capture (video-only)\n"
        << "  --web-dir <path>            Static web client directory (default: " LLGSS_DEFAULT_WEB_DIR ")\n"
        << "  --bind <ip>                 Bind address (default: 0.0.0.0)\n"
        << "  --http-port <port>          HTTP/WS port (default: 8080, 0 = ephemeral)\n"
        << "  --https-port <port>         HTTPS/WSS port (default: 8443, 0 = ephemeral)\n"
        << "  --rtc-port-begin <port>     WebRTC UDP port range start (default: 50000)\n"
        << "  --rtc-port-end <port>       WebRTC UDP port range end (default: 50031)\n"
        << "  --profile <id>              auto | 64002a | 4d002a | 42e02a | 42e028 (default: auto)\n"
        << "  --encoder <name>            auto | nvenc | vaapi | libx264 (default: auto)\n"
        << "  --width <px>                Video width (default: 1920)\n"
        << "  --height <px>               Video height (default: 1080)\n"
        << "  --fps <fps>                 Target frame rate (default: 60)\n"
        << "  --bitrate-kbps <kbps>       Target CBR video bitrate (default: 18000)\n"
        << "  --no-tls                    Disable HTTPS/WSS listener\n"
        << "  --no-http                   Disable plain HTTP/WS listener\n"
        << "  --lan-only                  Restrict peers to RFC1918 + loopback (default: on)\n"
        << "  --allow-non-lan             Disable LAN-only peer IP filter\n"
        << "  --duration-sec <sec>        Optional auto-exit duration (0 = run until signal)\n"
        << "  --help                      Show this help message\n";
}

bool ParseArgs(int argc, char* argv[], DaemonOptions& opts) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto next_value = [&]() -> std::string_view {
            if (i + 1 >= argc) {
                return {};
            }
            return argv[++i];
        };

        if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            std::exit(0);
        } else if (arg == "--synthetic") {
            opts.synthetic = true;
        } else if (arg == "--force-shm") {
            opts.force_shm = true;
        } else if (arg == "--no-audio") {
            opts.no_audio = true;
        } else if (arg == "--no-tls") {
            opts.enable_tls = false;
        } else if (arg == "--no-http") {
            opts.enable_http = false;
        } else if (arg == "--lan-only") {
            opts.lan_only = true;
        } else if (arg == "--allow-non-lan") {
            opts.lan_only = false;
        } else if (arg == "--portal-token-path") {
            const auto v = next_value();
            if (v.empty()) return false;
            opts.portal_token_path = std::filesystem::path(v);
        } else if (arg == "--audio-target") {
            const auto v = next_value();
            if (v.empty()) return false;
            opts.audio_target = std::string(v);
        } else if (arg == "--web-dir") {
            const auto v = next_value();
            if (v.empty()) return false;
            opts.web_dir = std::filesystem::path(v);
        } else if (arg == "--bind") {
            const auto v = next_value();
            if (v.empty()) return false;
            opts.bind_address = std::string(v);
        } else if (arg == "--http-port") {
            if (!ParsePort(next_value(), opts.network.http_port)) return false;
        } else if (arg == "--https-port") {
            if (!ParsePort(next_value(), opts.network.https_port)) return false;
        } else if (arg == "--rtc-port-begin") {
            if (!ParsePort(next_value(), opts.network.rtc_port_range_begin)) return false;
        } else if (arg == "--rtc-port-end") {
            if (!ParsePort(next_value(), opts.network.rtc_port_range_end)) return false;
        } else if (arg == "--profile") {
            const auto norm = llgss::net::NormalizeProfileOption(next_value());
            if (!norm) {
                std::cerr << "[llgss] invalid --profile value\n";
                return false;
            }
            opts.profile = *norm;
        } else if (arg == "--encoder") {
            const auto v = next_value();
            if (v.empty()) return false;
            opts.encoder = std::string(v);
        } else if (arg == "--width") {
            if (!ParseUint32(next_value(), opts.width) || opts.width == 0) return false;
        } else if (arg == "--height") {
            if (!ParseUint32(next_value(), opts.height) || opts.height == 0) return false;
        } else if (arg == "--fps") {
            if (!ParseUint32(next_value(), opts.fps) || opts.fps == 0) return false;
        } else if (arg == "--bitrate-kbps") {
            if (!ParseUint32(next_value(), opts.bitrate_kbps) || opts.bitrate_kbps == 0) return false;
        } else if (arg == "--duration-sec") {
            if (!ParseUint32(next_value(), opts.duration_sec)) return false;
        } else {
            std::cerr << "[llgss] unknown option: " << arg << '\n';
            return false;
        }
    }
    opts.network.lan_only = opts.lan_only;
    return true;
}

class ConfiguredVideoEncoder final : public llgss::core::IVideoEncoder {
public:
    using DmaBufRejectedCallback = std::function<void(uint64_t modifier, std::string_view reason)>;

    ConfiguredVideoEncoder(llgss::codec::H264Profile profile,
                           llgss::codec::VideoEncoderBackend preferred_backend,
                           DmaBufRejectedCallback on_dmabuf_rejected = {})
        : profile_(profile),
          preferred_backend_(preferred_backend),
          on_dmabuf_rejected_(std::move(on_dmabuf_rejected)) {}

    void SetProfile(llgss::codec::H264Profile profile) noexcept { profile_ = profile; }

    bool Initialize(uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps) override {
        llgss::codec::VideoEncoderConfig cfg;
        cfg.width = width;
        cfg.height = height;
        cfg.fps = fps;
        cfg.bitrate_kbps = bitrate_kbps;
        cfg.profile = profile_;
        cfg.level_idc = 42;
        cfg.preferred_backend = preferred_backend_;
        cfg.strict_profile_check = true;
        const bool ok = inner_.Initialize(cfg);
        if (ok) {
            std::cout << "[llgss] video encoder active: " << inner_.active_codec_name()
                      << " profile-level-id=" << inner_.expected_profile_level_id() << '\n';
        } else {
            std::cerr << "[llgss] video encoder init failed: " << inner_.last_error() << '\n';
        }
        return ok;
    }

    bool Encode(const llgss::core::GpuFrame& frame, llgss::core::EncodedPacket& out_pkt) override {
        const bool ok = inner_.Encode(frame, out_pkt);
        if (!ok && inner_.last_dmabuf_rejected() && on_dmabuf_rejected_) {
            uint64_t mod = 0x00ffffffffffffffULL;
            if (frame.format == llgss::core::PixelFormat::kDmaBuf && frame.native_handle != nullptr) {
                mod = static_cast<const llgss::codec::DmaBufFrameInfo*>(frame.native_handle)->modifier;
            }
            on_dmabuf_rejected_(mod, inner_.last_error());
            inner_.ClearDmaBufRejected();
        }
        return ok;
    }

    void RequestKeyframe() override { inner_.RequestKeyframe(); }
    bool SetBitrate(uint32_t bitrate_kbps) override { return inner_.SetBitrate(bitrate_kbps); }
    [[nodiscard]] bool IsRecoverableError() const noexcept override {
        return inner_.IsRecoverableError();
    }
    [[nodiscard]] std::string_view active_codec_name() const noexcept {
        return inner_.active_codec_name();
    }
    [[nodiscard]] std::string_view expected_profile_level_id() const noexcept {
        return inner_.expected_profile_level_id();
    }

private:
    llgss::codec::H264Profile profile_;
    llgss::codec::VideoEncoderBackend preferred_backend_;
    DmaBufRejectedCallback on_dmabuf_rejected_;
    llgss::codec::FFmpegVideoEncoder inner_;
};

int RunServerLoop(const DaemonOptions& opts,
                  const char* mode_label,
                  llgss::core::IVideoCapture& video_capture,
                  llgss::core::IAudioCapture* audio_capture,
                  ConfiguredVideoEncoder& video_encoder,
                  llgss::codec::OpusAudioEncoder& audio_encoder,
                  uint32_t stream_width,
                  uint32_t stream_height,
                  llgss::core::TelemetryRegistry& telemetry,
                  std::function<void()> on_before_start = {},
                  std::function<void()> on_after_stop = {}) {
    const uint32_t min_bitrate_kbps = (opts.bitrate_kbps >= 4000U)
                                          ? 4000U
                                          : std::max<uint32_t>(500U, opts.bitrate_kbps / 2U);
    llgss::core::BitrateControllerConfig br_cfg;
    br_cfg.initial_bitrate_kbps = opts.bitrate_kbps;
    br_cfg.min_bitrate_kbps = min_bitrate_kbps;
    br_cfg.max_bitrate_kbps = opts.bitrate_kbps;
    std::mutex bitrate_mutex;
    llgss::core::BitrateController bitrate_ctrl(br_cfg);

    telemetry.SetCaptureMode(mode_label);
    telemetry.SetBitrateBounds(opts.bitrate_kbps, min_bitrate_kbps, opts.bitrate_kbps);
    telemetry.SetCurrentBitrateKbps(opts.bitrate_kbps);
    telemetry.SetZeroCopyActive(std::string_view(mode_label) == "linux-pipewire-dmabuf");

    llgss::net::SignalingServer* server_ptr = nullptr;
    std::mutex pipeline_mutex;
    std::unique_ptr<llgss::core::PipelineCoordinator> pipeline;

    auto stop_pipeline = [&]() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        if (pipeline) {
            const auto pstats = pipeline->Stats();
            pipeline->Stop();
            pipeline.reset();
            {
                std::lock_guard<std::mutex> block(bitrate_mutex);
                bitrate_ctrl.Reset();
            }
            telemetry.ResetRtcpStats();
            telemetry.SetCurrentBitrateKbps(opts.bitrate_kbps);
            std::cout << "[llgss] pipeline stats: video_cap=" << pstats.video_frames_captured
                      << " video_enc=" << pstats.video_packets_encoded
                      << " video_drop=" << (pstats.video_frames_dropped + pstats.video_packets_dropped)
                      << " audio_cap=" << pstats.audio_frames_captured
                      << " audio_enc=" << pstats.audio_packets_encoded
                      << " audio_drop=" << pstats.audio_packets_dropped
                      << " enc_reinit=" << pstats.encoder_reinit_count << '\n';
            if (on_after_stop) {
                on_after_stop();
            }
            std::cout << "[llgss] streaming pipeline stopped\n";
        }
    };

    auto start_pipeline_for_profile = [&](const std::string& profile_level_id, int payload_type) {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        if (pipeline) {
            pipeline->Stop();
            pipeline.reset();
        }
        {
            std::lock_guard<std::mutex> block(bitrate_mutex);
            bitrate_ctrl.Reset();
        }
        telemetry.ResetRtcpStats();
        telemetry.SetCurrentBitrateKbps(opts.bitrate_kbps);
        telemetry.SetCaptureMode(mode_label);
        telemetry.SetZeroCopyActive(std::string_view(mode_label) == "linux-pipewire-dmabuf");

        if (on_before_start) {
            on_before_start();
        }
        const auto h264_profile = llgss::net::H264ProfileFromLevelId(profile_level_id)
                                      .value_or(llgss::codec::H264Profile::kConstrainedBaseline);
        video_encoder.SetProfile(h264_profile);

        llgss::core::PipelineConfig pcfg;
        pcfg.display.id = mode_label;
        pcfg.display.width = stream_width;
        pcfg.display.height = stream_height;
        pcfg.display.fps = opts.fps;
        pcfg.audio.sample_rate = 48000;
        pcfg.audio.channels = 2;
        pcfg.audio.frame_samples = 480;
        pcfg.video_bitrate_kbps = opts.bitrate_kbps;
        pcfg.audio_bitrate_kbps = 128;

        llgss::core::PipelineDependencies deps;
        deps.video_capture = &video_capture;
        deps.video_encoder = &video_encoder;
        deps.telemetry = &telemetry;
        if (audio_capture != nullptr) {
            deps.audio_capture = audio_capture;
            deps.audio_encoder = &audio_encoder;
        }
        deps.on_video_packet = [server_ptr](llgss::core::EncodedPacket&& pkt) {
            if (server_ptr != nullptr) {
                (void)server_ptr->SendVideoPacket(pkt);
            }
        };
        deps.on_audio_packet = [server_ptr](llgss::core::EncodedAudioPacket&& pkt) {
            if (server_ptr != nullptr) {
                (void)server_ptr->SendAudioPacket(pkt);
            }
        };

        pipeline = std::make_unique<llgss::core::PipelineCoordinator>(pcfg, std::move(deps));
        if (!pipeline->Start()) {
            std::cerr << "[llgss] failed to start PipelineCoordinator\n";
            pipeline.reset();
            return;
        }
        telemetry.SetActiveEncoder(video_encoder.active_codec_name());
        telemetry.SetProfileLevelId(video_encoder.expected_profile_level_id());
        pipeline->RequestKeyframe();
        std::cout << "[llgss] peer connected (H.264 PT=" << payload_type
                  << " profile-level-id=" << profile_level_id << "), streaming "
                  << stream_width << 'x' << stream_height << '@' << opts.fps
                  << " audio=" << (audio_capture != nullptr ? "on" : "off") << '\n';
    };

    llgss::net::SignalingServerConfig srv_cfg;
    srv_cfg.network = opts.network;
    srv_cfg.web_dir = opts.web_dir;
    srv_cfg.bind_address = opts.bind_address;
    srv_cfg.default_profile = opts.profile;
    srv_cfg.video_bitrate_kbps = opts.bitrate_kbps;
    srv_cfg.enable_http = opts.enable_http;
    srv_cfg.enable_tls = opts.enable_tls;
    srv_cfg.telemetry = &telemetry;

    llgss::net::SignalingServerCallbacks srv_cbs;
    srv_cbs.on_session_connected = start_pipeline_for_profile;
    srv_cbs.on_session_disconnected = stop_pipeline;
    srv_cbs.on_keyframe_requested = [&]() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        if (pipeline) {
            pipeline->RequestKeyframe();
        }
    };
    srv_cbs.on_rtcp_stats = [&](double rtt_ms, double loss_pct) {
        std::optional<uint32_t> next_kbps;
        {
            std::lock_guard<std::mutex> lock(bitrate_mutex);
            next_kbps = bitrate_ctrl.Update(rtt_ms, loss_pct, llgss::core::NowUs());
        }
        if (next_kbps.has_value()) {
            std::lock_guard<std::mutex> lock(pipeline_mutex);
            if (pipeline) {
                pipeline->SetTargetBitrate(*next_kbps);
            }
        }
    };

    llgss::net::SignalingServer server(srv_cfg, std::move(srv_cbs));
    server_ptr = &server;
    if (!server.Start()) {
        std::cerr << "[llgss] failed to start signaling server: " << server.last_error() << '\n';
        return 1;
    }

    std::cout << "[llgss] daemon listening (" << mode_label << ")\n";
    if (opts.enable_http) {
        std::cout << "  HTTP: http://" << opts.bind_address << ':' << server.bound_http_port() << "/\n";
    }
    if (opts.enable_tls) {
        std::cout << "  HTTPS: https://" << opts.bind_address << ':' << server.bound_https_port() << "/\n";
    }
    std::cout << "  RTC UDP range: " << opts.network.rtc_port_range_begin << '-'
              << opts.network.rtc_port_range_end << " (lan_only="
              << (opts.network.lan_only ? "true" : "false") << ")\n"
              << "  Profile mode: " << opts.profile << '\n'
              << "  Web dir: " << opts.web_dir.string() << '\n';
    std::cout.flush();

    const auto start_tp = std::chrono::steady_clock::now();
    while (!g_stop_requested.load(std::memory_order_acquire)) {
        if (opts.duration_sec > 0) {
            const auto elapsed = std::chrono::steady_clock::now() - start_tp;
            if (elapsed >= std::chrono::seconds(opts.duration_sec)) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    std::cout << "[llgss] shutting down...\n";
    server.Stop();
    stop_pipeline();
    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    DaemonOptions opts;
    opts.web_dir = ResolveDefaultWebDir(argc > 0 ? argv[0] : nullptr);
    if (!ParseArgs(argc, argv, opts)) {
        PrintUsage(argv[0]);
        return 1;
    }

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif

    rtc::InitLogger(rtc::LogLevel::Warning);

    if (opts.synthetic) {
#if !LLGSS_ENABLE_SYNTHETIC_MODE
        std::cerr << "[llgss] binary built with LLGSS_ENABLE_SYNTHETIC_MODE=OFF\n";
        return 1;
#else
        llgss::core::TelemetryRegistry telemetry;
        llgss::fakes::SyntheticVideoCapture video_capture(/*realtime_pacing=*/true);
        llgss::fakes::SyntheticAudioCapture audio_capture(/*realtime_pacing=*/true);
        ConfiguredVideoEncoder video_encoder(llgss::codec::H264Profile::kHigh,
                                             ParseEncoderBackend(opts.encoder));
        llgss::codec::OpusAudioEncoder audio_encoder;
        return RunServerLoop(opts,
                             "synthetic",
                             video_capture,
                             opts.no_audio ? nullptr : &audio_capture,
                             video_encoder,
                             audio_encoder,
                             opts.width,
                             opts.height,
                             telemetry);
#endif
    }

#if defined(__linux__) && LLGSS_HAS_LINUX_CAPTURE
    using namespace llgss::platform::linux_cap;

    PortalSessionOptions portal_opts;
    portal_opts.target.width = opts.width;
    portal_opts.target.height = opts.height;
    portal_opts.target.fps = opts.fps;
    portal_opts.include_cursor = true;
    portal_opts.token_path = opts.portal_token_path;

    XdgPortalSession portal;
    PortalStreamInfo stream_info;
    std::cout << "[llgss] requesting XDG ScreenCast portal session...\n";
    if (!portal.Open(portal_opts, stream_info)) {
        std::cerr << "[llgss] portal session failed: " << portal.last_error() << '\n';
        return 1;
    }

    const uint32_t stream_w = (stream_info.width >= 16U && (stream_info.width % 2U == 0U))
                                  ? stream_info.width
                                  : opts.width;
    const uint32_t stream_h = (stream_info.height >= 16U && (stream_info.height % 2U == 0U))
                                  ? stream_info.height
                                  : opts.height;

    std::cout << "[llgss] portal ready: node_id=" << stream_info.node_id
              << " size=" << stream_w << 'x' << stream_h
              << " restored=" << (stream_info.restored_from_token ? "yes" : "no")
              << " mode=" << (opts.force_shm ? "SHM fallback (forced)" : "DMA-BUF zero-copy (preferred)")
              << '\n';

    PipeWireVideoCaptureOptions pw_video_opts;
    pw_video_opts.node_id = stream_info.node_id;
    pw_video_opts.force_shm = opts.force_shm;
    PipeWireVideoCapture video_capture(pw_video_opts);

    PipeWireAudioCaptureOptions pw_audio_opts;
    pw_audio_opts.target_node = opts.audio_target;
    PipeWireAudioCapture audio_capture(pw_audio_opts);

    llgss::core::TelemetryRegistry telemetry;
    ConfiguredVideoEncoder video_encoder(
        llgss::codec::H264Profile::kHigh,
        ParseEncoderBackend(opts.encoder),
        [&video_capture, &telemetry](uint64_t mod, std::string_view reason) {
            std::cerr << "[llgss] encoder rejected DMA-BUF (mod=0x" << std::hex << mod << std::dec
                      << "): " << reason << " -> falling back to SHM/NV12\n";
            telemetry.SetZeroCopyActive(false);
            telemetry.SetCaptureMode("linux-pipewire-shm");
            (void)video_capture.NotifyDmaBufEncoderFailure(mod, reason);
        });
    llgss::codec::OpusAudioEncoder audio_encoder;

    const int rc = RunServerLoop(
        opts,
        opts.force_shm ? "linux-pipewire-shm" : "linux-pipewire-dmabuf",
        video_capture,
        opts.no_audio ? nullptr : &audio_capture,
        video_encoder,
        audio_encoder,
        stream_w,
        stream_h,
        telemetry,
        [&]() {
            if (stream_info.pipewire_fd.valid()) {
                video_capture.SetRemoteFd(stream_info.pipewire_fd.Dup());
            }
            video_capture.SetTargetNodeId(stream_info.node_id);
        },
        [&]() {
            const auto vstats = video_capture.Stats();
            std::cout << "[llgss] capture stats: mode="
                      << CaptureMemoryModeName(vstats.active_mode)
                      << " reason=" << FallbackReasonName(vstats.fallback_reason)
                      << " zero_copy_frames=" << vstats.zero_copy_frames
                      << " shm_fallback_frames=" << vstats.shm_fallback_frames
                      << " dropped=" << vstats.dropped_frames << '\n';
        });

    portal.Stop();
    return rc;
#else
    std::cerr << "[llgss] live capture is not enabled on this platform build; "
                 "run with --synthetic for end-to-end WebRTC streaming.\n";
    return 1;
#endif
}
