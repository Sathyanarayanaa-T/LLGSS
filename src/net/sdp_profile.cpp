#include "net/sdp_profile.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_map>

namespace llgss::net {
namespace {

std::string ToLowerAscii(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

std::string_view TrimAscii(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    return text;
}

bool IsHexString6(std::string_view text) {
    if (text.size() != 6) {
        return false;
    }
    for (char ch : text) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    return true;
}

std::optional<int> ParseNonNegativeInt(std::string_view text) {
    text = TrimAscii(text);
    if (text.empty()) {
        return std::nullopt;
    }
    int value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + (ch - '0');
        if (value > 127) {
            return std::nullopt;
        }
    }
    return value;
}

std::optional<std::string> ExtractFmtpProfileLevelId(std::string_view params) {
    const std::string lower = ToLowerAscii(params);
    constexpr std::string_view kKey = "profile-level-id=";
    std::size_t pos = 0;
    while ((pos = lower.find(kKey, pos)) != std::string::npos) {
        // Ensure match is at the beginning or preceded by ';' / whitespace.
        if (pos > 0 && lower[pos - 1] != ';' && !std::isspace(static_cast<unsigned char>(lower[pos - 1]))) {
            pos += kKey.size();
            continue;
        }
        const std::size_t val_start = pos + kKey.size();
        const std::size_t val_end = lower.find_first_of("; \t\r\n", val_start);
        const std::string_view candidate =
            std::string_view(lower).substr(val_start, val_end == std::string::npos ? std::string::npos : val_end - val_start);
        if (IsHexString6(candidate)) {
            return std::string(candidate);
        }
        pos = val_start;
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> NormalizeProfileOption(std::string_view raw) {
    const std::string lower = ToLowerAscii(TrimAscii(raw));
    if (lower == "auto" || lower == "64002a" || lower == "4d002a" || lower == "42e02a" ||
        lower == "42e028") {
        return lower;
    }
    return std::nullopt;
}

std::optional<codec::H264Profile> H264ProfileFromLevelId(std::string_view profile_level_id) {
    const std::string lower = ToLowerAscii(TrimAscii(profile_level_id));
    if (!IsHexString6(lower)) {
        return std::nullopt;
    }
    const std::string_view prefix = std::string_view(lower).substr(0, 2);
    if (prefix == "64") {
        return codec::H264Profile::kHigh;
    }
    if (prefix == "4d") {
        return codec::H264Profile::kMain;
    }
    if (prefix == "42") {
        return codec::H264Profile::kConstrainedBaseline;
    }
    return std::nullopt;
}

std::string BuildH264Fmtp(std::string_view profile_level_id) {
    std::string id = ToLowerAscii(TrimAscii(profile_level_id));
    if (!IsHexString6(id)) {
        id = "42e02a";
    }
    return "profile-level-id=" + id + ";packetization-mode=1;level-asymmetry-allowed=1";
}

std::vector<std::string> AdvertisedH264Profiles(std::string_view requested_profile) {
    const auto normalized = NormalizeProfileOption(requested_profile);
    if (!normalized || *normalized == "auto") {
        return {
            std::string(kFallbackH264Profiles[0]),
            std::string(kFallbackH264Profiles[1]),
            std::string(kFallbackH264Profiles[2]),
        };
    }
    return {*normalized};
}

std::optional<NegotiatedH264Codec> ExtractNegotiatedH264Codec(std::string_view sdp) {
    bool in_video_section = false;
    std::vector<int> video_payload_types;
    std::unordered_map<int, bool> is_h264_pt;
    std::unordered_map<int, std::string> pt_profile_level_id;

    std::size_t line_start = 0;
    while (line_start < sdp.size()) {
        std::size_t line_end = sdp.find('\n', line_start);
        std::string_view line =
            sdp.substr(line_start, line_end == std::string::npos ? std::string::npos : line_end - line_start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        line_start = (line_end == std::string::npos) ? sdp.size() : line_end + 1;

        if (line.rfind("m=", 0) == 0) {
            if (in_video_section) {
                break; // Only inspect the first video m-line.
            }
            if (line.rfind("m=video ", 0) == 0) {
                in_video_section = true;
                std::istringstream iss{std::string(line)};
                std::string media_tok, port_tok, proto_tok, pt_tok;
                if (iss >> media_tok >> port_tok >> proto_tok) {
                    while (iss >> pt_tok) {
                        if (auto pt = ParseNonNegativeInt(pt_tok)) {
                            video_payload_types.push_back(*pt);
                        }
                    }
                }
            }
            continue;
        }

        if (!in_video_section) {
            continue;
        }

        if (line.rfind("a=rtpmap:", 0) == 0) {
            const std::string_view rest = line.substr(9);
            const std::size_t sp = rest.find(' ');
            if (sp == std::string::npos) {
                continue;
            }
            auto pt = ParseNonNegativeInt(rest.substr(0, sp));
            if (!pt) {
                continue;
            }
            const std::string encoding = ToLowerAscii(TrimAscii(rest.substr(sp + 1)));
            if (encoding == "h264/90000" || encoding.rfind("h264/90000/", 0) == 0) {
                is_h264_pt[*pt] = true;
            }
        } else if (line.rfind("a=fmtp:", 0) == 0) {
            const std::string_view rest = line.substr(7);
            const std::size_t sp = rest.find(' ');
            if (sp == std::string::npos) {
                continue;
            }
            auto pt = ParseNonNegativeInt(rest.substr(0, sp));
            if (!pt) {
                continue;
            }
            if (auto prof = ExtractFmtpProfileLevelId(rest.substr(sp + 1))) {
                pt_profile_level_id[*pt] = std::move(*prof);
            }
        }
    }

    for (int pt : video_payload_types) {
        auto h264_it = is_h264_pt.find(pt);
        if (h264_it == is_h264_pt.end() || !h264_it->second) {
            continue;
        }
        auto prof_it = pt_profile_level_id.find(pt);
        if (prof_it != pt_profile_level_id.end()) {
            return NegotiatedH264Codec{
                .payload_type = pt,
                .profile_level_id = prof_it->second,
            };
        }
        return NegotiatedH264Codec{
            .payload_type = pt,
            .profile_level_id = "42e02a",
        };
    }

    return std::nullopt;
}

} // namespace llgss::net
