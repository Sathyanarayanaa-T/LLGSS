#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "core/network_config.hpp"
#include "net/sdp_profile.hpp"
#include "net/signaling_server.hpp"
#include "net/tls_cert.hpp"
#include "net/webrtc_transport.hpp"

namespace llgss::net {
namespace {

TEST(WebRtcConfigTest, WiresPortRangeAndLanOnlyPolicy) {
    core::NetworkConfig net_cfg;
    net_cfg.rtc_port_range_begin = 50000;
    net_cfg.rtc_port_range_end = 50031;
    net_cfg.lan_only = true;

    const auto rtc_cfg = BuildRtcConfiguration(net_cfg);
    EXPECT_EQ(rtc_cfg.portRangeBegin, 50000);
    EXPECT_EQ(rtc_cfg.portRangeEnd, 50031);
    EXPECT_TRUE(rtc_cfg.iceServers.empty());
    EXPECT_FALSE(rtc_cfg.enableIceTcp);
    EXPECT_TRUE(rtc_cfg.disableAutoNegotiation);

    core::NetworkConfig custom;
    custom.rtc_port_range_begin = 51000;
    custom.rtc_port_range_end = 51015;
    const auto custom_rtc = BuildRtcConfiguration(custom);
    EXPECT_EQ(custom_rtc.portRangeBegin, 51000);
    EXPECT_EQ(custom_rtc.portRangeEnd, 51015);
}

TEST(WebRtcConfigTest, CandidateLanOnlyFilterAcceptsPrivateAndRejectsPublic) {
    const std::string loopback = "candidate:1 1 UDP 2122252543 127.0.0.1 50000 typ host";
    const std::string rfc1918_10 = "candidate:2 1 UDP 2122252543 10.0.0.5 50001 typ host";
    const std::string rfc1918_172 = "a=candidate:3 1 UDP 2122252543 172.16.4.2 50002 typ host";
    const std::string rfc1918_192 = "candidate:4 1 UDP 2122252543 192.168.1.50 50003 typ host";
    const std::string pub_google = "candidate:5 1 UDP 1686052607 8.8.8.8 50004 typ srflx";
    const std::string pub_test = "candidate:6 1 UDP 1686052607 198.51.100.10 50005 typ srflx";

    EXPECT_EQ(ExtractCandidateAddress(rfc1918_172), "172.16.4.2");

    EXPECT_TRUE(IsAllowedIceCandidate(loopback, true));
    EXPECT_TRUE(IsAllowedIceCandidate(rfc1918_10, true));
    EXPECT_TRUE(IsAllowedIceCandidate(rfc1918_172, true));
    EXPECT_TRUE(IsAllowedIceCandidate(rfc1918_192, true));

    EXPECT_FALSE(IsAllowedIceCandidate(pub_google, true));
    EXPECT_FALSE(IsAllowedIceCandidate(pub_test, true));
    EXPECT_FALSE(IsAllowedIceCandidate("candidate:bad", true));
    EXPECT_FALSE(IsAllowedIceCandidate("", true));

    // When lan_only == false, public IPv4 candidates are allowed.
    EXPECT_TRUE(IsAllowedIceCandidate(pub_google, false));
}

TEST(SdpProfileTest, AutoAdvertisesHighMainBaselineFallbackOrder) {
    const auto profiles = AdvertisedH264Profiles("auto");
    ASSERT_EQ(profiles.size(), 3U);
    EXPECT_EQ(profiles[0], "64002a");
    EXPECT_EQ(profiles[1], "4d002a");
    EXPECT_EQ(profiles[2], "42e02a");

    const auto single = AdvertisedH264Profiles("4d002a");
    ASSERT_EQ(single.size(), 1U);
    EXPECT_EQ(single[0], "4d002a");

    EXPECT_EQ(H264ProfileFromLevelId("64002a"), codec::H264Profile::kHigh);
    EXPECT_EQ(H264ProfileFromLevelId("4d002a"), codec::H264Profile::kMain);
    EXPECT_EQ(H264ProfileFromLevelId("42e02a"), codec::H264Profile::kConstrainedBaseline);
    EXPECT_FALSE(NormalizeProfileOption("bogus").has_value());
}

TEST(SdpProfileTest, ExtractsNegotiatedH264CodecFromSdp) {
    constexpr const char* kSdp =
        "v=0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 95 98 100\r\n"
        "a=rtpmap:95 VP8/90000\r\n"
        "a=rtpmap:98 H264/90000\r\n"
        "a=fmtp:98 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4D002A\r\n"
        "a=rtpmap:100 H264/90000\r\n"
        "a=fmtp:100 profile-level-id=42e02a\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=rtpmap:111 opus/48000/2\r\n";

    const auto negotiated = ExtractNegotiatedH264Codec(kSdp);
    ASSERT_TRUE(negotiated.has_value());
    EXPECT_EQ(negotiated->payload_type, 98);
    EXPECT_EQ(negotiated->profile_level_id, "4d002a");
}

TEST(TlsCertTest, GeneratesInMemorySelfSignedContext) {
    std::string err;
    auto ctx = CreateInMemorySelfSignedTlsContext({"192.168.1.10"}, err);
    ASSERT_NE(ctx, nullptr) << err;
}

TEST(SignalingServerTest, StartsAndStopsWithEphemeralHttpAndHttpsPorts) {
    SignalingServerConfig cfg;
    cfg.network.http_port = 0;
    cfg.network.https_port = 0;
    cfg.network.lan_only = true;
    cfg.bind_address = "127.0.0.1";
    cfg.enable_http = true;
    cfg.enable_tls = true;
    cfg.web_dir = ".";

    SignalingServer server(cfg);
    ASSERT_TRUE(server.Start()) << server.last_error();
    EXPECT_GT(server.bound_http_port(), 0U);
    EXPECT_GT(server.bound_https_port(), 0U);
    EXPECT_TRUE(server.is_running());
    server.Stop();
    EXPECT_FALSE(server.is_running());
}

} // namespace
} // namespace llgss::net
