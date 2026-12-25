#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace llgss::net {

inline constexpr std::size_t kMaxSignalingMessageBytes = 64U * 1024U; // 64 KiB

enum class SignalingMessageType : uint8_t {
    kUnknown = 0,
    kHello,
    kOffer,
    kAnswer,
    kCandidate,
    kKeyframeRequest,
    kError,
};

enum class SignalingError : uint8_t {
    kNone = 0,
    kEmptyPayload,
    kPayloadTooLarge,
    kMalformedJson,
    kMissingType,
    kUnknownType,
    kInvalidFieldType,
    kMissingRequiredField,
    kInvalidSdp,
    kInvalidProfile,
    kUnexpectedState,
};

enum class SignalingState : uint8_t {
    kIdle = 0,
    kWaitingForOffer,
    kOfferSent,
    kOfferReceived,
    kAnswerReceived,
    kConnected,
    kClosed,
};

struct SignalingMessage {
    SignalingMessageType type = SignalingMessageType::kUnknown;
    std::string profile;   // For kHello ("auto", "64002a", "4d002a", "42e02a", "42e028")
    std::string sdp;       // For kOffer / kAnswer
    std::string candidate; // For kCandidate
    std::string mid;       // Optional for kCandidate (defaults to "0" if omitted)
    std::string message;   // For kError
};

struct SignalingParseResult {
    SignalingError error = SignalingError::kNone;
    std::string error_detail;
    SignalingMessage message{};

    [[nodiscard]] bool ok() const noexcept { return error == SignalingError::kNone; }
};

/// Escapes a UTF-8 string for safe embedding inside a JSON double-quoted string.
[[nodiscard]] std::string JsonEscape(std::string_view input);

/// Strictly parses and validates an incoming signaling JSON payload without throwing.
[[nodiscard]] SignalingParseResult ParseSignalingMessage(std::string_view raw_json);

/// Serializers for outbound signaling JSON messages.
[[nodiscard]] std::string SerializeHello(std::string_view profile = "auto");
[[nodiscard]] std::string SerializeOffer(std::string_view sdp);
[[nodiscard]] std::string SerializeAnswer(std::string_view sdp);
[[nodiscard]] std::string SerializeCandidate(std::string_view candidate, std::string_view mid);
[[nodiscard]] std::string SerializeKeyframeRequest();
[[nodiscard]] std::string SerializeError(std::string_view message);

[[nodiscard]] std::string_view SignalingErrorToString(SignalingError err) noexcept;
[[nodiscard]] std::string_view SignalingStateToString(SignalingState state) noexcept;

/// Pure, socket-free state machine enforcing legal signaling transitions,
/// profile negotiation selection, and clean reconnect/reset behavior.
class SignalingStateMachine {
public:
    explicit SignalingStateMachine(std::string default_profile = "auto");

    /// Validates and processes an incoming peer JSON message.
    [[nodiscard]] SignalingParseResult ProcessIncoming(std::string_view raw_json);

    /// Records an outbound local SDP offer and transitions to `kOfferSent`.
    /// Returns serialized offer JSON, or `std::nullopt` if SDP is invalid.
    [[nodiscard]] std::optional<std::string> RecordLocalOffer(std::string_view sdp);

    /// Records an outbound local SDP answer in response to a remote offer.
    [[nodiscard]] std::optional<std::string> RecordLocalAnswer(std::string_view sdp);

    /// Transitions to `kConnected` once ICE/DTLS connects.
    void MarkConnected() noexcept;

    /// Transitions to `kClosed` on disconnect/failure.
    void MarkDisconnected() noexcept;

    /// Resets session state back to `kIdle` for clean reconnect / page reload.
    void Reset() noexcept;

    [[nodiscard]] SignalingState state() const noexcept { return state_; }
    [[nodiscard]] const std::string& requested_profile() const noexcept {
        return requested_profile_;
    }
    [[nodiscard]] const std::string& negotiated_profile() const noexcept {
        return negotiated_profile_;
    }
    [[nodiscard]] int negotiated_payload_type() const noexcept {
        return negotiated_payload_type_;
    }
    [[nodiscard]] const std::string& last_remote_sdp() const noexcept { return last_remote_sdp_; }
    [[nodiscard]] const std::string& last_error_message() const noexcept {
        return last_error_message_;
    }
    [[nodiscard]] uint64_t keyframe_requests() const noexcept { return keyframe_requests_; }

private:
    std::string default_profile_;
    std::string requested_profile_;
    std::string negotiated_profile_;
    int negotiated_payload_type_ = -1;
    std::string last_remote_sdp_;
    std::string last_error_message_;
    SignalingState state_ = SignalingState::kIdle;
    uint64_t keyframe_requests_ = 0;
};

} // namespace llgss::net
