#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "codec/encoder_config.hpp"

namespace llgss::net {

/// Ordered H.264 `profile-level-id` fallback list validated on LG webOS in Phase 0:
/// High (L4.2) -> Main (L4.2) -> Constrained Baseline (L4.2).
inline constexpr std::array<std::string_view, 3> kFallbackH264Profiles{
    "64002a",
    "4d002a",
    "42e02a",
};

/// Result of extracting the selected H.264 codec from a remote SDP answer/offer.
struct NegotiatedH264Codec {
    int payload_type = -1;
    std::string profile_level_id; // Lowercase 6-hex string (e.g. "64002a", "42e02a")
};

/// Normalizes a requested profile option (`auto`, `64002a`, `4d002a`, `42e02a`, `42e028`).
/// Returns `std::nullopt` for unrecognized values.
[[nodiscard]] std::optional<std::string> NormalizeProfileOption(std::string_view raw);

/// Maps a 6-hex-char `profile-level-id` to `llgss::codec::H264Profile` (`level_idc` ignored).
[[nodiscard]] std::optional<codec::H264Profile> H264ProfileFromLevelId(
    std::string_view profile_level_id);

/// Builds the RFC 6184 `fmtp` parameter string advertised for H.264.
[[nodiscard]] std::string BuildH264Fmtp(std::string_view profile_level_id);

/// Returns ordered H.264 `profile-level-id` values to advertise in an SDP offer.
/// `"auto"` returns `{"64002a", "4d002a", "42e02a"}`; explicit valid profiles return a 1-element list.
[[nodiscard]] std::vector<std::string> AdvertisedH264Profiles(std::string_view requested_profile);

/// Extracts the first negotiated H.264 video codec (payload type + `profile-level-id`) from SDP.
[[nodiscard]] std::optional<NegotiatedH264Codec> ExtractNegotiatedH264Codec(std::string_view sdp);

} // namespace llgss::net
