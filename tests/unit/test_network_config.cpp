#include <gtest/gtest.h>

#include "core/network_config.hpp"

namespace {

using llgss::core::IsAllowedPeerIpv4;
using llgss::core::IsLoopbackIpv4;
using llgss::core::IsRfc1918Cidr;
using llgss::core::IsRfc1918Ipv4;
using llgss::core::NetworkConfig;
using llgss::core::NetworkConfigError;
using llgss::core::ParseIpv4;
using llgss::core::ValidateNetworkConfig;

TEST(NetworkConfigTest, DefaultsMatchSecuritySpec) {
    constexpr NetworkConfig cfg{};
    static_assert(cfg.IsValid());
    static_assert(ValidateNetworkConfig(cfg) == NetworkConfigError::kNone);
    static_assert(cfg.RtcPortCount() == 32u);

    EXPECT_EQ(cfg.http_port, 8080u);
    EXPECT_EQ(cfg.https_port, 8443u);
    EXPECT_EQ(cfg.rtc_port_range_begin, 50000u);
    EXPECT_EQ(cfg.rtc_port_range_end, 50031u);
    EXPECT_TRUE(cfg.lan_only);
}

TEST(NetworkConfigTest, ValidatesPortRangesAndRejectsInvalidConfigs) {
    NetworkConfig single_udp{};
    single_udp.rtc_port_range_begin = 50000;
    single_udp.rtc_port_range_end = 50000;
    EXPECT_TRUE(single_udp.IsValid());
    EXPECT_EQ(single_udp.RtcPortCount(), 1u);
    EXPECT_EQ(ValidateNetworkConfig(single_udp), NetworkConfigError::kNone);

    NetworkConfig zero_http{};
    zero_http.http_port = 0;
    EXPECT_FALSE(zero_http.IsValid());
    EXPECT_EQ(ValidateNetworkConfig(zero_http), NetworkConfigError::kZeroHttpPort);

    NetworkConfig zero_https{};
    zero_https.https_port = 0;
    EXPECT_FALSE(zero_https.IsValid());
    EXPECT_EQ(ValidateNetworkConfig(zero_https), NetworkConfigError::kZeroHttpsPort);

    NetworkConfig dup_ports{};
    dup_ports.http_port = 8080;
    dup_ports.https_port = 8080;
    EXPECT_FALSE(dup_ports.IsValid());
    EXPECT_EQ(ValidateNetworkConfig(dup_ports), NetworkConfigError::kDuplicateSignalingPorts);

    NetworkConfig zero_rtc_begin{};
    zero_rtc_begin.rtc_port_range_begin = 0;
    EXPECT_FALSE(zero_rtc_begin.IsValid());
    EXPECT_EQ(ValidateNetworkConfig(zero_rtc_begin), NetworkConfigError::kZeroRtcPort);
    EXPECT_EQ(zero_rtc_begin.RtcPortCount(), 0u);

    NetworkConfig zero_rtc_end{};
    zero_rtc_end.rtc_port_range_end = 0;
    EXPECT_FALSE(zero_rtc_end.IsValid());
    EXPECT_EQ(ValidateNetworkConfig(zero_rtc_end), NetworkConfigError::kZeroRtcPort);

    NetworkConfig inverted{};
    inverted.rtc_port_range_begin = 50031;
    inverted.rtc_port_range_end = 50000;
    EXPECT_FALSE(inverted.IsValid());
    EXPECT_EQ(ValidateNetworkConfig(inverted), NetworkConfigError::kInvertedRtcPortRange);
    EXPECT_EQ(inverted.RtcPortCount(), 0u);
}

TEST(NetworkConfigTest, ParsesStrictIpv4Addresses) {
    uint32_t ip = 0;
    EXPECT_TRUE(ParseIpv4("192.168.1.42", ip));
    EXPECT_EQ(ip, 0xC0A8012Au);

    EXPECT_TRUE(ParseIpv4("0.0.0.0", ip));
    EXPECT_EQ(ip, 0x00000000u);

    EXPECT_FALSE(ParseIpv4("", ip));
    EXPECT_FALSE(ParseIpv4("192.168.1", ip));
    EXPECT_FALSE(ParseIpv4("192.168.1.1.1", ip));
    EXPECT_FALSE(ParseIpv4("192.168.1.256", ip));
    EXPECT_FALSE(ParseIpv4("192.168.01.1", ip));
    EXPECT_FALSE(ParseIpv4(" 192.168.1.1", ip));
    EXPECT_FALSE(ParseIpv4("192.168.1.1 ", ip));
    EXPECT_FALSE(ParseIpv4("192.168.1.a", ip));
}

TEST(NetworkConfigTest, ChecksRfc1918LanAndLoopbackPeers) {
    // RFC1918 ranges
    EXPECT_TRUE(IsRfc1918Ipv4("10.0.0.1"));
    EXPECT_TRUE(IsRfc1918Ipv4("10.255.255.254"));
    EXPECT_TRUE(IsRfc1918Ipv4("172.16.0.1"));
    EXPECT_TRUE(IsRfc1918Ipv4("172.31.255.254"));
    EXPECT_TRUE(IsRfc1918Ipv4("192.168.0.1"));
    EXPECT_TRUE(IsRfc1918Ipv4("192.168.255.254"));

    // Outside RFC1918
    EXPECT_FALSE(IsRfc1918Ipv4("0.0.0.0"));
    EXPECT_FALSE(IsRfc1918Ipv4("11.0.0.1"));
    EXPECT_FALSE(IsRfc1918Ipv4("172.15.255.255"));
    EXPECT_FALSE(IsRfc1918Ipv4("172.32.0.0"));
    EXPECT_FALSE(IsRfc1918Ipv4("192.167.1.1"));
    EXPECT_FALSE(IsRfc1918Ipv4("192.169.1.1"));
    EXPECT_FALSE(IsRfc1918Ipv4("8.8.8.8"));
    EXPECT_FALSE(IsRfc1918Ipv4("127.0.0.1"));

    // Loopback distinct from RFC1918
    EXPECT_TRUE(IsLoopbackIpv4("127.0.0.1"));
    EXPECT_FALSE(IsLoopbackIpv4("192.168.1.1"));

    // Peer allow policy
    EXPECT_TRUE(IsAllowedPeerIpv4("192.168.1.50", true));
    EXPECT_TRUE(IsAllowedPeerIpv4("127.0.0.1", true));
    EXPECT_FALSE(IsAllowedPeerIpv4("8.8.8.8", true));
    EXPECT_FALSE(IsAllowedPeerIpv4("0.0.0.0", true));
    EXPECT_TRUE(IsAllowedPeerIpv4("8.8.8.8", false));
    EXPECT_FALSE(IsAllowedPeerIpv4("not-an-ip", false));
}

TEST(NetworkConfigTest, ValidatesStrictCanonicalRfc1918Cidrs) {
    // Valid RFC1918 CIDRs
    EXPECT_TRUE(IsRfc1918Cidr("10.0.0.0/8"));
    EXPECT_TRUE(IsRfc1918Cidr("10.42.0.0/16"));
    EXPECT_TRUE(IsRfc1918Cidr("172.16.0.0/12"));
    EXPECT_TRUE(IsRfc1918Cidr("172.20.10.0/24"));
    EXPECT_TRUE(IsRfc1918Cidr("192.168.0.0/16"));
    EXPECT_TRUE(IsRfc1918Cidr("192.168.1.0/24"));
    EXPECT_TRUE(IsRfc1918Cidr("192.168.1.25/32"));

    // Refused: wildcard, public, overly broad, non-canonical, or malformed
    EXPECT_FALSE(IsRfc1918Cidr("0.0.0.0/0"));
    EXPECT_FALSE(IsRfc1918Cidr("0.0.0.0/8"));
    EXPECT_FALSE(IsRfc1918Cidr("10.0.0.0/7"));
    EXPECT_FALSE(IsRfc1918Cidr("172.16.0.0/11"));
    EXPECT_FALSE(IsRfc1918Cidr("192.168.0.0/15"));
    EXPECT_FALSE(IsRfc1918Cidr("8.8.8.0/24"));
    EXPECT_FALSE(IsRfc1918Cidr("127.0.0.0/8"));
    EXPECT_FALSE(IsRfc1918Cidr("192.168.1.5/24")); // Non-canonical host bits
    EXPECT_FALSE(IsRfc1918Cidr("192.168.1.0/33"));
    EXPECT_FALSE(IsRfc1918Cidr("192.168.1.0/024"));
    EXPECT_FALSE(IsRfc1918Cidr("192.168.1.0"));
    EXPECT_FALSE(IsRfc1918Cidr("192.168.1.0/"));
    EXPECT_FALSE(IsRfc1918Cidr("/24"));
    EXPECT_FALSE(IsRfc1918Cidr("any"));
}

} // namespace
