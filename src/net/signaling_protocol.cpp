#include "net/signaling_protocol.hpp"

#include <cctype>
#include <cstdio>
#include <unordered_map>
#include <vector>

#include "net/sdp_profile.hpp"

namespace llgss::net {
namespace {

// Strict minimal RFC 8259 JSON parser (top-level object with bounded nesting).
struct JsonValue {
    enum class Kind : uint8_t { kNull, kBool, kNumber, kString, kObject, kArray };
    Kind kind = Kind::kNull;
    bool bool_val = false;
    std::string str_val;
    std::unordered_map<std::string, JsonValue> obj_val;
    std::vector<JsonValue> arr_val;
};

class JsonParser {
public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    bool ParseRootObject(JsonValue& out) {
        SkipWs();
        if (!Consume('{')) {
            return false;
        }
        out.kind = JsonValue::Kind::kObject;
        out.obj_val.clear();
        SkipWs();
        if (Consume('}')) {
            SkipWs();
            return pos_ == input_.size();
        }
        while (true) {
            SkipWs();
            std::string key;
            if (!ParseString(key)) {
                return false;
            }
            SkipWs();
            if (!Consume(':')) {
                return false;
            }
            JsonValue val;
            if (!ParseValue(val, 1)) {
                return false;
            }
            out.obj_val.insert_or_assign(std::move(key), std::move(val));
            SkipWs();
            if (Consume('}')) {
                SkipWs();
                return pos_ == input_.size();
            }
            if (!Consume(',')) {
                return false;
            }
        }
    }

private:
    static constexpr int kMaxDepth = 16;

    void SkipWs() noexcept {
        while (pos_ < input_.size()) {
            const char ch = input_[pos_];
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool Consume(char expected) noexcept {
        if (pos_ < input_.size() && input_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool MatchLiteral(std::string_view lit) noexcept {
        if (input_.substr(pos_, lit.size()) == lit) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    static bool ParseHex4(std::string_view s, uint32_t& out) noexcept {
        if (s.size() < 4) {
            return false;
        }
        uint32_t val = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            const char ch = s[i];
            val <<= 4U;
            if (ch >= '0' && ch <= '9') {
                val |= static_cast<uint32_t>(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                val |= static_cast<uint32_t>(ch - 'a' + 10);
            } else if (ch >= 'A' && ch <= 'F') {
                val |= static_cast<uint32_t>(ch - 'A' + 10);
            } else {
                return false;
            }
        }
        out = val;
        return true;
    }

    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7FU) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFU) {
            out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else if (cp <= 0xFFFFU) {
            out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        }
    }

    bool ParseString(std::string& out) {
        if (!Consume('"')) {
            return false;
        }
        out.clear();
        while (pos_ < input_.size()) {
            const unsigned char ch = static_cast<unsigned char>(input_[pos_++]);
            if (ch == '"') {
                return true;
            }
            if (ch < 0x20U) {
                return false; // Unescaped control char disallowed by RFC 8259.
            }
            if (ch == '\\') {
                if (pos_ >= input_.size()) {
                    return false;
                }
                const char esc = input_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!ParseHex4(input_.substr(pos_), cp)) {
                            return false;
                        }
                        pos_ += 4;
                        if (cp >= 0xD800U && cp <= 0xDBFFU) {
                            if (input_.substr(pos_, 2) != "\\u") {
                                return false;
                            }
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!ParseHex4(input_.substr(pos_), low) || low < 0xDC00U || low > 0xDFFFU) {
                                return false;
                            }
                            pos_ += 4;
                            cp = 0x10000U + (((cp - 0xD800U) << 10U) | (low - 0xDC00U));
                        } else if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                            return false;
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(ch));
            }
        }
        return false;
    }

    bool ParseNumber() noexcept {
        Consume('-');
        if (pos_ >= input_.size()) {
            return false;
        }
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return false;
        }
        if (Consume('.')) {
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return false;
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return false;
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        }
        return true;
    }

    bool ParseValue(JsonValue& out, int depth) {
        if (depth > kMaxDepth) {
            return false;
        }
        SkipWs();
        if (pos_ >= input_.size()) {
            return false;
        }
        const char ch = input_[pos_];
        if (ch == '"') {
            out.kind = JsonValue::Kind::kString;
            return ParseString(out.str_val);
        }
        if (ch == '{') {
            ++pos_;
            out.kind = JsonValue::Kind::kObject;
            SkipWs();
            if (Consume('}')) {
                return true;
            }
            while (true) {
                SkipWs();
                std::string key;
                if (!ParseString(key)) {
                    return false;
                }
                SkipWs();
                if (!Consume(':')) {
                    return false;
                }
                JsonValue child;
                if (!ParseValue(child, depth + 1)) {
                    return false;
                }
                out.obj_val.insert_or_assign(std::move(key), std::move(child));
                SkipWs();
                if (Consume('}')) {
                    return true;
                }
                if (!Consume(',')) {
                    return false;
                }
            }
        }
        if (ch == '[') {
            ++pos_;
            out.kind = JsonValue::Kind::kArray;
            SkipWs();
            if (Consume(']')) {
                return true;
            }
            while (true) {
                JsonValue child;
                if (!ParseValue(child, depth + 1)) {
                    return false;
                }
                out.arr_val.push_back(std::move(child));
                SkipWs();
                if (Consume(']')) {
                    return true;
                }
                if (!Consume(',')) {
                    return false;
                }
            }
        }
        if (MatchLiteral("true")) {
            out.kind = JsonValue::Kind::kBool;
            out.bool_val = true;
            return true;
        }
        if (MatchLiteral("false")) {
            out.kind = JsonValue::Kind::kBool;
            out.bool_val = false;
            return true;
        }
        if (MatchLiteral("null")) {
            out.kind = JsonValue::Kind::kNull;
            return true;
        }
        if (ch == '-' || (ch >= '0' && ch <= '9')) {
            out.kind = JsonValue::Kind::kNumber;
            return ParseNumber();
        }
        return false;
    }

    std::string_view input_;
    std::size_t pos_ = 0;
};

bool IsPlausibleSdp(std::string_view sdp) noexcept {
    if (sdp.empty()) {
        return false;
    }
    return sdp.rfind("v=0", 0) == 0 && (sdp.find('\n') != std::string_view::npos || sdp.size() >= 3);
}

SignalingParseResult MakeError(SignalingError err, std::string detail) {
    return SignalingParseResult{
        .error = err,
        .error_detail = std::move(detail),
        .message = {},
    };
}

} // namespace

std::string JsonEscape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 16);
    for (unsigned char ch : input) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20U) {
                    char buf[7]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return out;
}

SignalingParseResult ParseSignalingMessage(std::string_view raw_json) {
    if (raw_json.empty()) {
        return MakeError(SignalingError::kEmptyPayload, "signaling payload is empty");
    }
    if (raw_json.size() > kMaxSignalingMessageBytes) {
        return MakeError(SignalingError::kPayloadTooLarge, "signaling payload exceeds 64 KiB limit");
    }

    JsonValue root;
    JsonParser parser(raw_json);
    if (!parser.ParseRootObject(root)) {
        return MakeError(SignalingError::kMalformedJson, "invalid JSON object");
    }

    const auto type_it = root.obj_val.find("type");
    if (type_it == root.obj_val.end()) {
        return MakeError(SignalingError::kMissingType, "missing required 'type' field");
    }
    if (type_it->second.kind != JsonValue::Kind::kString || type_it->second.str_val.empty()) {
        return MakeError(SignalingError::kInvalidFieldType, "'type' field must be a non-empty string");
    }

    SignalingMessage msg;
    const std::string& type_str = type_it->second.str_val;

    if (type_str == "hello") {
        msg.type = SignalingMessageType::kHello;
        if (const auto prof_it = root.obj_val.find("profile"); prof_it != root.obj_val.end()) {
            if (prof_it->second.kind != JsonValue::Kind::kString) {
                return MakeError(SignalingError::kInvalidFieldType, "'profile' must be a string");
            }
            const auto norm = NormalizeProfileOption(prof_it->second.str_val);
            if (!norm) {
                return MakeError(SignalingError::kInvalidProfile, "unsupported H.264 profile option");
            }
            msg.profile = *norm;
        } else {
            msg.profile = "auto";
        }
    } else if (type_str == "offer" || type_str == "answer") {
        msg.type = (type_str == "offer") ? SignalingMessageType::kOffer : SignalingMessageType::kAnswer;
        const auto sdp_it = root.obj_val.find("sdp");
        if (sdp_it == root.obj_val.end()) {
            return MakeError(SignalingError::kMissingRequiredField, "missing required 'sdp' field");
        }
        if (sdp_it->second.kind != JsonValue::Kind::kString) {
            return MakeError(SignalingError::kInvalidFieldType, "'sdp' field must be a string");
        }
        if (!IsPlausibleSdp(sdp_it->second.str_val)) {
            return MakeError(SignalingError::kInvalidSdp, "'sdp' must be a non-empty valid SDP payload starting with v=0");
        }
        msg.sdp = sdp_it->second.str_val;
    } else if (type_str == "candidate") {
        msg.type = SignalingMessageType::kCandidate;
        const auto cand_it = root.obj_val.find("candidate");
        if (cand_it == root.obj_val.end()) {
            return MakeError(SignalingError::kMissingRequiredField, "missing required 'candidate' field");
        }
        if (cand_it->second.kind != JsonValue::Kind::kString) {
            return MakeError(SignalingError::kInvalidFieldType, "'candidate' field must be a string");
        }
        if (cand_it->second.str_val.empty()) {
            return MakeError(SignalingError::kMissingRequiredField, "'candidate' field must be non-empty");
        }
        msg.candidate = cand_it->second.str_val;

        if (const auto mid_it = root.obj_val.find("mid"); mid_it != root.obj_val.end()) {
            if (mid_it->second.kind != JsonValue::Kind::kString) {
                return MakeError(SignalingError::kInvalidFieldType, "'mid' field must be a string");
            }
            msg.mid = mid_it->second.str_val;
        } else {
            msg.mid = "0";
        }
    } else if (type_str == "request_keyframe") {
        msg.type = SignalingMessageType::kKeyframeRequest;
    } else if (type_str == "error") {
        msg.type = SignalingMessageType::kError;
        if (const auto msg_it = root.obj_val.find("message"); msg_it != root.obj_val.end()) {
            if (msg_it->second.kind != JsonValue::Kind::kString) {
                return MakeError(SignalingError::kInvalidFieldType, "'message' field must be a string");
            }
            msg.message = msg_it->second.str_val;
        }
    } else {
        return MakeError(SignalingError::kUnknownType, "unknown signaling message type");
    }

    return SignalingParseResult{
        .error = SignalingError::kNone,
        .error_detail = {},
        .message = std::move(msg),
    };
}

std::string SerializeHello(std::string_view profile) {
    return std::string(R"({"type":"hello","profile":")") + JsonEscape(profile) + R"("})";
}

std::string SerializeOffer(std::string_view sdp) {
    return std::string(R"({"type":"offer","sdp":")") + JsonEscape(sdp) + R"("})";
}

std::string SerializeAnswer(std::string_view sdp) {
    return std::string(R"({"type":"answer","sdp":")") + JsonEscape(sdp) + R"("})";
}

std::string SerializeCandidate(std::string_view candidate, std::string_view mid) {
    return std::string(R"({"type":"candidate","candidate":")") + JsonEscape(candidate) +
           R"(","mid":")" + JsonEscape(mid) + R"("})";
}

std::string SerializeKeyframeRequest() {
    return R"({"type":"request_keyframe"})";
}

std::string SerializeError(std::string_view message) {
    return std::string(R"({"type":"error","message":")") + JsonEscape(message) + R"("})";
}

std::string_view SignalingErrorToString(SignalingError err) noexcept {
    switch (err) {
        case SignalingError::kNone: return "none";
        case SignalingError::kEmptyPayload: return "empty_payload";
        case SignalingError::kPayloadTooLarge: return "payload_too_large";
        case SignalingError::kMalformedJson: return "malformed_json";
        case SignalingError::kMissingType: return "missing_type";
        case SignalingError::kUnknownType: return "unknown_type";
        case SignalingError::kInvalidFieldType: return "invalid_field_type";
        case SignalingError::kMissingRequiredField: return "missing_required_field";
        case SignalingError::kInvalidSdp: return "invalid_sdp";
        case SignalingError::kInvalidProfile: return "invalid_profile";
        case SignalingError::kUnexpectedState: return "unexpected_state";
    }
    return "unknown";
}

std::string_view SignalingStateToString(SignalingState state) noexcept {
    switch (state) {
        case SignalingState::kIdle: return "idle";
        case SignalingState::kWaitingForOffer: return "waiting_for_offer";
        case SignalingState::kOfferSent: return "offer_sent";
        case SignalingState::kOfferReceived: return "offer_received";
        case SignalingState::kAnswerReceived: return "answer_received";
        case SignalingState::kConnected: return "connected";
        case SignalingState::kClosed: return "closed";
    }
    return "unknown";
}

SignalingStateMachine::SignalingStateMachine(std::string default_profile)
    : default_profile_(NormalizeProfileOption(default_profile).value_or("auto")),
      requested_profile_(default_profile_) {}

SignalingParseResult SignalingStateMachine::ProcessIncoming(std::string_view raw_json) {
    auto parsed = ParseSignalingMessage(raw_json);
    if (!parsed.ok()) {
        return parsed;
    }

    const auto& msg = parsed.message;
    switch (msg.type) {
        case SignalingMessageType::kHello:
            // A fresh hello cleanly resets the session (supports page reload / reconnect).
            Reset();
            requested_profile_ = msg.profile.empty() ? default_profile_ : msg.profile;
            state_ = SignalingState::kWaitingForOffer;
            return parsed;

        case SignalingMessageType::kOffer:
            if (state_ != SignalingState::kIdle && state_ != SignalingState::kClosed) {
                return MakeError(SignalingError::kUnexpectedState,
                                 "received offer in unexpected signaling state");
            }
            last_remote_sdp_ = msg.sdp;
            if (auto codec = ExtractNegotiatedH264Codec(msg.sdp)) {
                negotiated_profile_ = codec->profile_level_id;
                negotiated_payload_type_ = codec->payload_type;
            }
            state_ = SignalingState::kOfferReceived;
            return parsed;

        case SignalingMessageType::kAnswer:
            if (state_ != SignalingState::kOfferSent) {
                return MakeError(SignalingError::kUnexpectedState,
                                 "received answer without pending local offer");
            }
            last_remote_sdp_ = msg.sdp;
            if (auto codec = ExtractNegotiatedH264Codec(msg.sdp)) {
                negotiated_profile_ = codec->profile_level_id;
                negotiated_payload_type_ = codec->payload_type;
            }
            state_ = SignalingState::kAnswerReceived;
            return parsed;

        case SignalingMessageType::kCandidate:
            if (state_ != SignalingState::kOfferSent &&
                state_ != SignalingState::kOfferReceived &&
                state_ != SignalingState::kAnswerReceived &&
                state_ != SignalingState::kConnected) {
                return MakeError(SignalingError::kUnexpectedState,
                                 "received ICE candidate before SDP negotiation started");
            }
            return parsed;

        case SignalingMessageType::kKeyframeRequest:
            if (state_ != SignalingState::kAnswerReceived &&
                state_ != SignalingState::kConnected) {
                return MakeError(SignalingError::kUnexpectedState,
                                 "received keyframe request before session negotiated");
            }
            ++keyframe_requests_;
            return parsed;

        case SignalingMessageType::kError:
            last_error_message_ = msg.message;
            state_ = SignalingState::kClosed;
            return parsed;

        case SignalingMessageType::kUnknown:
            break;
    }

    return MakeError(SignalingError::kUnknownType, "unknown signaling message type");
}

std::optional<std::string> SignalingStateMachine::RecordLocalOffer(std::string_view sdp) {
    if (!IsPlausibleSdp(sdp)) {
        return std::nullopt;
    }
    if (state_ != SignalingState::kIdle &&
        state_ != SignalingState::kWaitingForOffer &&
        state_ != SignalingState::kClosed) {
        return std::nullopt;
    }
    state_ = SignalingState::kOfferSent;
    return SerializeOffer(sdp);
}

std::optional<std::string> SignalingStateMachine::RecordLocalAnswer(std::string_view sdp) {
    if (!IsPlausibleSdp(sdp)) {
        return std::nullopt;
    }
    if (state_ != SignalingState::kOfferReceived) {
        return std::nullopt;
    }
    state_ = SignalingState::kAnswerReceived;
    return SerializeAnswer(sdp);
}

void SignalingStateMachine::MarkConnected() noexcept {
    if (state_ == SignalingState::kAnswerReceived || state_ == SignalingState::kOfferReceived) {
        state_ = SignalingState::kConnected;
    }
}

void SignalingStateMachine::MarkDisconnected() noexcept {
    state_ = SignalingState::kClosed;
}

void SignalingStateMachine::Reset() noexcept {
    requested_profile_ = default_profile_;
    negotiated_profile_.clear();
    negotiated_payload_type_ = -1;
    last_remote_sdp_.clear();
    last_error_message_.clear();
    state_ = SignalingState::kIdle;
    keyframe_requests_ = 0;
}

} // namespace llgss::net
