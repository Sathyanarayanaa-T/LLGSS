#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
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
#include "core/network_config.hpp"
#include "core/pipeline_coordinator.hpp"
#include "net/sdp_profile.hpp"
#include "net/signaling_server.hpp"

#if LLGSS_ENABLE_SYNTHETIC_MODE
#include "fakes/synthetic_audio_capture.hpp"
#include "fakes/synthetic_video_capture.hpp"
#endif

namespace {

std::atomic<bool> g_stop_requested{false};

void OnSignal(int) {
    g_stop_requested.store(true, std::memory_order_release);
}

struct DaemonOptions {
    bool synthetic = false;
    bool enable_http = true;
    bool enable_tls = true;
    bool lan_only = true;
    std::string bind_address = "0.0.0.0";
    std::filesystem::path web_dir = LLGSS_DEFAULT_WEB_DIR;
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
        << "  --synthetic              Stream synthetic 1080p60 NV12 + 440 Hz stereo audio\n"
        << "  --web-dir <path>         Static web client directory (default: " LLGSS_DEFAULT_WEB_DIR ")\n"
        << "  --bind <ip>              Bind address (default: 0.0.0.0)\n"
        << "  --http-port <port>       HTTP/WS port (default: 8080, 0 = ephemeral)\n"
        << "  --https-port <port>      HTTPS/WSS port (default: 8443, 0 = ephemeral)\n"
        << "  --rtc-port-begin <port>  WebRTC UDP port range start (default: 50000)\n"
        << "  --rtc-port-end <port>    WebRTC UDP port range end (default: 50031)\n"
        << "  --profile <id>           auto | 64002a | 4d002a | 42e02a | 42e028 (default: auto)\n"
        << "  --encoder <name>         auto | nvenc | vaapi | libx264 (default: auto)\n"
        << "  --width <px>             Video width (default: 1920)\n"
        << "  --height <px>            Video height (default: 1080)\n"
        << "  --fps <fps>              Target frame rate (default: 60)\n"
        << "  --bitrate-kbps <kbps>    Target CBR video bitrate (default: 18000)\n"
        << "  --no-tls                 Disable HTTPS/WSS listener\n"
        << "  --no-http                Disable plain HTTP/WS listener\n"
        << "  --lan-only               Restrict peers to RFC1918 + loopback (default: on)\n"
        << "  --allow-non-lan          Disable LAN-only peer IP filter\n"
        << "  --duration-sec <sec>     Optional auto-exit duration (0 = run until signal)\n"
        << "  --help                   Show this help message\n";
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
        } else if (arg == "--no-tls") {
            opts.enable_tls = false;
        } else if (arg == "--no-http") {
            opts.enable_http = false;
        } else if (arg == "--lan-only") {
            opts.lan_only = true;
        } else if (arg == "--allow-non-lan") {
            opts.lan_only = false;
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
    ConfiguredVideoEncoder(llgss::codec::H264Profile profile,
                           llgss::codec::VideoEncoderBackend preferred_backend)
        : profile_(profile), preferred_backend_(preferred_backend) {}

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
        return inner_.Encode(frame, out_pkt);
    }

    void RequestKeyframe() override { inner_.RequestKeyframe(); }

private:
    llgss::codec::H264Profile profile_;
    llgss::codec::VideoEncoderBackend preferred_backend_;
    llgss::codec::FFmpegVideoEncoder inner_;
};

} // namespace

int main(int argc, char* argv[]) {
    DaemonOptions opts;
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

    if (!opts.synthetic) {
        std::cerr << "[llgss] Phase 4 live capture adapters are not implemented yet; "
                     "run with --synthetic for end-to-end WebRTC streaming.\n";
        return 1;
    }

#if !LLGSS_ENABLE_SYNTHETIC_MODE
    std::cerr << "[llgss] binary built with LLGSS_ENABLE_SYNTHETIC_MODE=OFF\n";
    return 1;
#else
    llgss::fakes::SyntheticVideoCapture video_capture(/*realtime_pacing=*/true);
    llgss::fakes::SyntheticAudioCapture audio_capture(/*realtime_pacing=*/true);
    ConfiguredVideoEncoder video_encoder(llgss::codec::H264Profile::kHigh,
                                         ParseEncoderBackend(opts.encoder));
    llgss::codec::OpusAudioEncoder audio_encoder;

    llgss::net::SignalingServer* server_ptr = nullptr;
    std::mutex pipeline_mutex;
    std::unique_ptr<llgss::core::PipelineCoordinator> pipeline;

    auto stop_pipeline = [&]() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        if (pipeline) {
            pipeline->Stop();
            pipeline.reset();
            std::cout << "[llgss] streaming pipeline stopped\n";
        }
    };

    auto start_pipeline_for_profile = [&](const std::string& profile_level_id, int payload_type) {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        if (pipeline) {
            pipeline->Stop();
            pipeline.reset();
        }
        const auto h264_profile = llgss::net::H264ProfileFromLevelId(profile_level_id)
                                      .value_or(llgss::codec::H264Profile::kConstrainedBaseline);
        video_encoder.SetProfile(h264_profile);

        llgss::core::PipelineConfig pcfg;
        pcfg.display.id = "synthetic";
        pcfg.display.width = opts.width;
        pcfg.display.height = opts.height;
        pcfg.display.fps = opts.fps;
        pcfg.audio.sample_rate = 48000;
        pcfg.audio.channels = 2;
        pcfg.audio.frame_samples = 480;
        pcfg.video_bitrate_kbps = opts.bitrate_kbps;
        pcfg.audio_bitrate_kbps = 128;

        llgss::core::PipelineDependencies deps;
        deps.video_capture = &video_capture;
        deps.video_encoder = &video_encoder;
        deps.audio_capture = &audio_capture;
        deps.audio_encoder = &audio_encoder;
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
        pipeline->RequestKeyframe();
        std::cout << "[llgss] peer connected (H.264 PT=" << payload_type
                  << " profile-level-id=" << profile_level_id << "), streaming "
                  << opts.width << 'x' << opts.height << '@' << opts.fps << '\n';
    };

    llgss::net::SignalingServerConfig srv_cfg;
    srv_cfg.network = opts.network;
    srv_cfg.web_dir = opts.web_dir;
    srv_cfg.bind_address = opts.bind_address;
    srv_cfg.default_profile = opts.profile;
    srv_cfg.video_bitrate_kbps = opts.bitrate_kbps;
    srv_cfg.enable_http = opts.enable_http;
    srv_cfg.enable_tls = opts.enable_tls;

    llgss::net::SignalingServerCallbacks srv_cbs;
    srv_cbs.on_session_connected = start_pipeline_for_profile;
    srv_cbs.on_session_disconnected = stop_pipeline;
    srv_cbs.on_keyframe_requested = [&]() {
        std::lock_guard<std::mutex> lock(pipeline_mutex);
        if (pipeline) {
            pipeline->RequestKeyframe();
        }
    };

    llgss::net::SignalingServer server(srv_cfg, std::move(srv_cbs));
    server_ptr = &server;
    if (!server.Start()) {
        std::cerr << "[llgss] failed to start signaling server: " << server.last_error() << '\n';
        return 1;
    }

    std::cout << "[llgss] Phase 3 synthetic daemon listening\n";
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
#endif
}
