#include "codec/hardware_prober.hpp"

#include <array>
#include <utility>

#include "codec/ffmpeg_raii.hpp"

namespace llgss::codec {
namespace {

struct NvencFallbackTier {
    NvencCapabilityFlags caps;
    bool is_fallback;
    const char* label;
};

constexpr std::array<NvencFallbackTier, 3> kNvencFallbackTiers{{
    {NvencCapabilityFlags{true, true, true, true, true}, false, "full low-latency flags"},
    {NvencCapabilityFlags{true, true, false, false, true}, true, "without spatial-aq/rc-lookahead"},
    {NvencCapabilityFlags{false, false, false, false, false}, true, "legacy preset without tune/aq/lookahead"},
}};

} // namespace

ProbeCallbacks HardwareProber::MakeDefaultCallbacks() {
    ProbeCallbacks cb{};
    cb.is_codec_available = [](std::string_view codec_name) {
        const std::string name(codec_name);
        return avcodec_find_encoder_by_name(name.c_str()) != nullptr;
    };
    cb.try_open_encoder = [](const VideoEncoderConfig& config,
                             const BuiltEncoderParams& params,
                             std::string& error_out) {
        detail::OpenedEncoderSession session{};
        return detail::OpenEncoderSession(config, params, session, error_out);
    };
    return cb;
}

HardwareProber::HardwareProber(EncoderPlatform platform)
    : platform_(platform), callbacks_(MakeDefaultCallbacks()) {}

HardwareProber::HardwareProber(ProbeCallbacks callbacks, EncoderPlatform platform)
    : platform_(platform), callbacks_(std::move(callbacks)) {}

ProbeResult HardwareProber::Probe(const VideoEncoderConfig& config) const {
    ProbeResult result{};
    if (!config.IsValid()) {
        result.attempts.push_back(ProbeAttempt{
            .backend = config.preferred_backend,
            .codec_name = std::string(BackendCodecName(config.preferred_backend)),
            .available = false,
            .opened = false,
            .used_nvenc_fallback_flags = false,
            .detail = "Invalid VideoEncoderConfig",
        });
        return result;
    }

    if (!callbacks_.is_codec_available || !callbacks_.try_open_encoder) {
        return result;
    }

    std::vector<VideoEncoderBackend> order;
    if (config.preferred_backend == VideoEncoderBackend::kAuto) {
        order = ProbeOrderForPlatform(platform_);
    } else {
        order.push_back(config.preferred_backend);
    }

    for (const VideoEncoderBackend backend : order) {
        const std::string codec_name(BackendCodecName(backend));
        if (!callbacks_.is_codec_available(codec_name)) {
            result.attempts.push_back(ProbeAttempt{
                .backend = backend,
                .codec_name = codec_name,
                .available = false,
                .opened = false,
                .used_nvenc_fallback_flags = false,
                .detail = "Encoder not available",
            });
            continue;
        }

        if (backend == VideoEncoderBackend::kNvenc) {
            for (const NvencFallbackTier& tier : kNvencFallbackTiers) {
                BuiltEncoderParams params = BuildEncoderParams(config, backend, tier.caps);
                std::string error;
                const bool opened = callbacks_.try_open_encoder(config, params, error);
                result.attempts.push_back(ProbeAttempt{
                    .backend = backend,
                    .codec_name = codec_name,
                    .available = true,
                    .opened = opened,
                    .used_nvenc_fallback_flags = tier.is_fallback,
                    .detail = opened ? std::string("Opened (") + tier.label + ")"
                                     : std::string("Failed (") + tier.label + "): " + error,
                });
                if (opened) {
                    result.found = true;
                    result.backend = backend;
                    result.params = std::move(params);
                    result.nvenc_caps = tier.caps;
                    result.used_nvenc_fallback_flags = tier.is_fallback;
                    return result;
                }
            }
            continue;
        }

        BuiltEncoderParams params = BuildEncoderParams(config, backend);
        std::string error;
        const bool opened = callbacks_.try_open_encoder(config, params, error);
        result.attempts.push_back(ProbeAttempt{
            .backend = backend,
            .codec_name = codec_name,
            .available = true,
            .opened = opened,
            .used_nvenc_fallback_flags = false,
            .detail = opened ? "Opened" : error,
        });
        if (opened) {
            result.found = true;
            result.backend = backend;
            result.params = std::move(params);
            return result;
        }
    }

    return result;
}

} // namespace llgss::codec
