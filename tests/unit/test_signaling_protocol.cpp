#include <gtest/gtest.h>

#include <string>

#include "net/signaling_protocol.hpp"

namespace llgss::net {
namespace {

constexpr const char* kSampleOfferSdp =
    "v=0\r\n"
    "o=- 1 1 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 96 98 100\r\n"
    "a=rtpmap:96 H264/90000\r\n"
    "a=fmtp:96 profile-level-id=64002a;packetization-mode=1;level-asymmetry-allowed=1\r\n"
    "a=rtpmap:98 H264/90000\r\n"
    "a=fmtp:98 profile-level-id=4d002a;packetization-mode=1;level-asymmetry-allowed=1\r\n"
    "a=rtpmap:100 H264/90000\r\n"
    "a=fmtp:100 profile-level-id=42e02a;packetization-mode=1;level-asymmetry-allowed=1\r\n";

constexpr const char* kSampleAnswerSdp =
    "v=0\r\n"
    "o=- 2 2 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 98\r\n"
    "a=rtpmap:98 H264/90000\r\n"
    "a=fmtp:98 profile-level-id=4D002A;packetization-mode=1;level-asymmetry-allowed=1\r\n";

TEST(SignalingProtocolTest, SerializationRoundTripsWithEscaping) {
    const std::string offer_json = SerializeOffer(kSampleOfferSdp);
    const auto parsed_offer = ParseSignalingMessage(offer_json);
    ASSERT_TRUE(parsed_offer.ok()) << parsed_offer.error_detail;
    EXPECT_EQ(parsed_offer.message.type, SignalingMessageType::kOffer);
    EXPECT_EQ(parsed_offer.message.sdp, kSampleOfferSdp);

    const std::string cand = "candidate:1 1 UDP 2122252543 192.168.1.50 50000 typ host";
    const std::string cand_json = SerializeCandidate(cand, "video");
    const auto parsed_cand = ParseSignalingMessage(cand_json);
    ASSERT_TRUE(parsed_cand.ok());
    EXPECT_EQ(parsed_cand.message.type, SignalingMessageType::kCandidate);
    EXPECT_EQ(parsed_cand.message.candidate, cand);
    EXPECT_EQ(parsed_cand.message.mid, "video");

    const std::string err_json = SerializeError("bad \"quote\" \\ slash\nline");
    const auto parsed_err = ParseSignalingMessage(err_json);
    ASSERT_TRUE(parsed_err.ok());
    EXPECT_EQ(parsed_err.message.type, SignalingMessageType::kError);
    EXPECT_EQ(parsed_err.message.message, "bad \"quote\" \\ slash\nline");
}

TEST(SignalingProtocolTest, RejectsMalformedOversizedAndInvalidMessages) {
    EXPECT_EQ(ParseSignalingMessage("").error, SignalingError::kEmptyPayload);
    EXPECT_EQ(ParseSignalingMessage("{").error, SignalingError::kMalformedJson);
    EXPECT_EQ(ParseSignalingMessage("[]").error, SignalingError::kMalformedJson);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"hello"} trailing)").error,
              SignalingError::kMalformedJson);
    EXPECT_EQ(ParseSignalingMessage(R"({})").error, SignalingError::kMissingType);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":123})").error, SignalingError::kInvalidFieldType);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"bogus"})").error, SignalingError::kUnknownType);

    // Invalid SDP
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"offer"})").error,
              SignalingError::kMissingRequiredField);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"answer","sdp":42})").error,
              SignalingError::kInvalidFieldType);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"answer","sdp":""})").error,
              SignalingError::kInvalidSdp);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"answer","sdp":"not-an-sdp"})").error,
              SignalingError::kInvalidSdp);

    // Invalid candidate
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"candidate"})").error,
              SignalingError::kMissingRequiredField);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"candidate","candidate":""})").error,
              SignalingError::kMissingRequiredField);
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"candidate","candidate":"abc","mid":7})").error,
              SignalingError::kInvalidFieldType);

    // Invalid profile
    EXPECT_EQ(ParseSignalingMessage(R"({"type":"hello","profile":"invalid"})").error,
              SignalingError::kInvalidProfile);

    // Oversized payload (> 64 KiB)
    const std::string huge(kMaxSignalingMessageBytes + 128, 'a');
    EXPECT_EQ(ParseSignalingMessage(huge).error, SignalingError::kPayloadTooLarge);
}

TEST(SignalingStateMachineTest, FullOfferAnswerCandidateKeyframeAndReconnect) {
    SignalingStateMachine fsm("auto");
    EXPECT_EQ(fsm.state(), SignalingState::kIdle);

    // Answer and keyframe rejected before negotiation.
    EXPECT_EQ(fsm.ProcessIncoming(SerializeAnswer(kSampleAnswerSdp)).error,
              SignalingError::kUnexpectedState);
    EXPECT_EQ(fsm.ProcessIncoming(SerializeKeyframeRequest()).error,
              SignalingError::kUnexpectedState);
    EXPECT_EQ(fsm.ProcessIncoming(SerializeCandidate("candidate:1 1 UDP 1 127.0.0.1 50000 typ host", "0")).error,
              SignalingError::kUnexpectedState);

    // Client hello starts session.
    auto hello = fsm.ProcessIncoming(SerializeHello("auto"));
    ASSERT_TRUE(hello.ok());
    EXPECT_EQ(fsm.state(), SignalingState::kWaitingForOffer);
    EXPECT_EQ(fsm.requested_profile(), "auto");

    // Local offer transitions to kOfferSent.
    const auto offer_json = fsm.RecordLocalOffer(kSampleOfferSdp);
    ASSERT_TRUE(offer_json.has_value());
    EXPECT_EQ(fsm.state(), SignalingState::kOfferSent);

    // Remote answer extracts negotiated profile.
    auto ans = fsm.ProcessIncoming(SerializeAnswer(kSampleAnswerSdp));
    ASSERT_TRUE(ans.ok());
    EXPECT_EQ(fsm.state(), SignalingState::kAnswerReceived);
    EXPECT_EQ(fsm.negotiated_profile(), "4d002a");
    EXPECT_EQ(fsm.negotiated_payload_type(), 98);

    // Trickle candidate and keyframe request succeed.
    EXPECT_TRUE(fsm.ProcessIncoming(
        SerializeCandidate("candidate:1 1 UDP 1 127.0.0.1 50001 typ host", "0")).ok());
    fsm.MarkConnected();
    EXPECT_EQ(fsm.state(), SignalingState::kConnected);
    EXPECT_TRUE(fsm.ProcessIncoming(SerializeKeyframeRequest()).ok());
    EXPECT_EQ(fsm.keyframe_requests(), 1U);

    // Page reload / reconnect via fresh hello cleanly resets state.
    auto hello2 = fsm.ProcessIncoming(SerializeHello("42e02a"));
    ASSERT_TRUE(hello2.ok());
    EXPECT_EQ(fsm.state(), SignalingState::kWaitingForOffer);
    EXPECT_EQ(fsm.requested_profile(), "42e02a");
    EXPECT_TRUE(fsm.negotiated_profile().empty());
    EXPECT_EQ(fsm.keyframe_requests(), 0U);

    // Error transitions to kClosed.
    EXPECT_TRUE(fsm.ProcessIncoming(SerializeError("client abort")).ok());
    EXPECT_EQ(fsm.state(), SignalingState::kClosed);
    EXPECT_EQ(fsm.last_error_message(), "client abort");
}

} // namespace
} // namespace llgss::net
