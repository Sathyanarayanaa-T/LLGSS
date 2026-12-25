#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace llgss::core {

/// Platform-agnostic network & LAN-access defaults shared between signaling,
/// WebRTC transport (`libdatachannel` `portRangeBegin` / `portRangeEnd`), and
/// external host firewall helpers.
struct NetworkConfig {
    static constexpr uint16_t kDefaultHttpPort = 8080;
    static constexpr uint16_t kDefaultHttpsPort = 8443;
    static constexpr uint16_t kDefaultRtcPortRangeBegin = 50000;
    static constexpr uint16_t kDefaultRtcPortRangeEnd = 50031;

    uint16_t http_port = kDefaultHttpPort;
    uint16_t https_port = kDefaultHttpsPort;
    uint16_t rtc_port_range_begin = kDefaultRtcPortRangeBegin;
    uint16_t rtc_port_range_end = kDefaultRtcPortRangeEnd;
    bool lan_only = true; // Restrict signaling & WebRTC peers to RFC1918 LAN subnets

    [[nodiscard]] constexpr bool IsValid() const noexcept {
        return http_port != 0 &&
               https_port != 0 &&
               http_port != https_port &&
               rtc_port_range_begin != 0 &&
               rtc_port_range_end != 0 &&
               rtc_port_range_begin <= rtc_port_range_end;
    }

    [[nodiscard]] constexpr uint32_t RtcPortCount() const noexcept {
        if (rtc_port_range_begin == 0 || rtc_port_range_begin > rtc_port_range_end) {
            return 0;
        }
        return static_cast<uint32_t>(rtc_port_range_end - rtc_port_range_begin) + 1u;
    }
};

enum class NetworkConfigError : uint8_t {
    kNone = 0,
    kZeroHttpPort,
    kZeroHttpsPort,
    kDuplicateSignalingPorts,
    kZeroRtcPort,
    kInvertedRtcPortRange,
};

[[nodiscard]] constexpr NetworkConfigError ValidateNetworkConfig(
    const NetworkConfig& cfg) noexcept {
    if (cfg.http_port == 0) {
        return NetworkConfigError::kZeroHttpPort;
    }
    if (cfg.https_port == 0) {
        return NetworkConfigError::kZeroHttpsPort;
    }
    if (cfg.http_port == cfg.https_port) {
        return NetworkConfigError::kDuplicateSignalingPorts;
    }
    if (cfg.rtc_port_range_begin == 0 || cfg.rtc_port_range_end == 0) {
        return NetworkConfigError::kZeroRtcPort;
    }
    if (cfg.rtc_port_range_begin > cfg.rtc_port_range_end) {
        return NetworkConfigError::kInvertedRtcPortRange;
    }
    return NetworkConfigError::kNone;
}

/// Strictly parses a dotted-quad IPv4 address (no whitespace, no leading zeros)
/// into host-byte-order `out_ip`.
[[nodiscard]] constexpr bool ParseIpv4(std::string_view text, uint32_t& out_ip) noexcept {
    if (text.empty()) {
        return false;
    }

    std::array<uint32_t, 4> octets{};
    std::size_t pos = 0;

    for (std::size_t i = 0; i < 4; ++i) {
        if (pos >= text.size()) {
            return false;
        }

        const char first = text[pos];
        if (first < '0' || first > '9') {
            return false;
        }

        uint32_t value = 0;
        std::size_t digits = 0;
        while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
            if (digits == 1 && first == '0') {
                return false; // Reject leading zeros (e.g. "010")
            }
            value = value * 10u + static_cast<uint32_t>(text[pos] - '0');
            if (value > 255u) {
                return false;
            }
            ++pos;
            ++digits;
        }

        octets[i] = value;

        if (i < 3) {
            if (pos >= text.size() || text[pos] != '.') {
                return false;
            }
            ++pos;
        }
    }

    if (pos != text.size()) {
        return false;
    }

    out_ip = (octets[0] << 24u) | (octets[1] << 16u) | (octets[2] << 8u) | octets[3];
    return true;
}

[[nodiscard]] constexpr bool IsIn10Dot(uint32_t ip) noexcept {
    return (ip & 0xFF000000u) == 0x0A000000u; // 10.0.0.0/8
}

[[nodiscard]] constexpr bool IsIn172Dot16(uint32_t ip) noexcept {
    return (ip & 0xFFF00000u) == 0xAC100000u; // 172.16.0.0/12
}

[[nodiscard]] constexpr bool IsIn192Dot168(uint32_t ip) noexcept {
    return (ip & 0xFFFF0000u) == 0xC0A80000u; // 192.168.0.0/16
}

/// Returns true iff `ip` (host byte order) lies inside RFC1918 private LAN space.
[[nodiscard]] constexpr bool IsRfc1918Ipv4(uint32_t ip) noexcept {
    return IsIn10Dot(ip) || IsIn172Dot16(ip) || IsIn192Dot168(ip);
}

[[nodiscard]] constexpr bool IsRfc1918Ipv4(std::string_view text) noexcept {
    uint32_t ip = 0;
    return ParseIpv4(text, ip) && IsRfc1918Ipv4(ip);
}

/// Returns true iff `ip` (host byte order) lies inside 127.0.0.0/8 loopback.
[[nodiscard]] constexpr bool IsLoopbackIpv4(uint32_t ip) noexcept {
    return (ip & 0xFF000000u) == 0x7F000000u;
}

[[nodiscard]] constexpr bool IsLoopbackIpv4(std::string_view text) noexcept {
    uint32_t ip = 0;
    return ParseIpv4(text, ip) && IsLoopbackIpv4(ip);
}

/// Returns true if a peer IPv4 address is permitted under `lan_only`.
/// When `lan_only == true`, only RFC1918 private LAN and loopback addresses pass.
[[nodiscard]] constexpr bool IsAllowedPeerIpv4(std::string_view text,
                                               bool lan_only = true) noexcept {
    uint32_t ip = 0;
    if (!ParseIpv4(text, ip)) {
        return false;
    }
    if (!lan_only) {
        return true;
    }
    return IsRfc1918Ipv4(ip) || IsLoopbackIpv4(ip);
}

/// Strictly validates a canonical IPv4 CIDR block (e.g. `192.168.1.0/24`) whose
/// entire address range falls strictly inside a single RFC1918 private range.
/// Rejects `0.0.0.0/0`, non-canonical host bits, public ranges, and overly broad prefixes.
[[nodiscard]] constexpr bool IsRfc1918Cidr(std::string_view cidr) noexcept {
    const std::size_t slash = cidr.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= cidr.size()) {
        return false;
    }

    const std::string_view ip_part = cidr.substr(0, slash);
    const std::string_view prefix_part = cidr.substr(slash + 1);

    uint32_t ip = 0;
    if (!ParseIpv4(ip_part, ip)) {
        return false;
    }

    uint32_t prefix = 0;
    for (std::size_t i = 0; i < prefix_part.size(); ++i) {
        const char ch = prefix_part[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        if (i == 1 && prefix_part[0] == '0') {
            return false;
        }
        prefix = prefix * 10u + static_cast<uint32_t>(ch - '0');
        if (prefix > 32u) {
            return false;
        }
    }

    // Reject 0.0.0.0/0 and prefixes broader than the largest RFC1918 block (/8).
    if (prefix < 8u) {
        return false;
    }

    const uint32_t mask = (prefix == 32u) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32u - prefix));
    if ((ip & mask) != ip) {
        return false; // Reject non-canonical host bits (e.g. 192.168.1.5/24)
    }

    const uint32_t last_ip = ip | ~mask;
    return (IsIn10Dot(ip) && IsIn10Dot(last_ip)) ||
           (IsIn172Dot16(ip) && IsIn172Dot16(last_ip)) ||
           (IsIn192Dot168(ip) && IsIn192Dot168(last_ip));
}

} // namespace llgss::core
