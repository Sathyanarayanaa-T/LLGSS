#include "codec/h264_annexb.hpp"

#include <array>
#include <cctype>
#include <optional>

namespace llgss::codec {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

int HexValue(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    const unsigned char uch = static_cast<unsigned char>(ch);
    const char lower = static_cast<char>(std::tolower(uch));
    if (lower >= 'a' && lower <= 'f') {
        return 10 + (lower - 'a');
    }
    return -1;
}

bool ParseHexByte(std::string_view two_chars, uint8_t& out) noexcept {
    if (two_chars.size() != 2) {
        return false;
    }
    const int hi = HexValue(two_chars[0]);
    const int lo = HexValue(two_chars[1]);
    if (hi < 0 || lo < 0) {
        return false;
    }
    out = static_cast<uint8_t>((hi << 4) | lo);
    return true;
}

bool ParseProfileLevelHex(std::string_view hex, uint8_t& profile_idc, uint8_t& iop, uint8_t& level_idc) noexcept {
    if (hex.size() != 6) {
        return false;
    }
    return ParseHexByte(hex.substr(0, 2), profile_idc) &&
           ParseHexByte(hex.substr(2, 2), iop) &&
           ParseHexByte(hex.substr(4, 2), level_idc);
}

std::size_t FindStartCode(std::span<const uint8_t> data, std::size_t from, std::size_t& out_length) noexcept {
    const std::size_t n = data.size();
    for (std::size_t i = from; i + 3 <= n; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00) {
            if (data[i + 2] == 0x01) {
                if (i > from && data[i - 1] == 0x00) {
                    out_length = 4;
                    return i - 1;
                }
                out_length = 3;
                return i;
            }
            if (i + 4 <= n && data[i + 2] == 0x00 && data[i + 3] == 0x01) {
                out_length = 4;
                return i;
            }
        }
    }
    out_length = 0;
    return std::string_view::npos;
}

class BitReader {
public:
    explicit BitReader(std::span<const uint8_t> bytes) noexcept : bytes_(bytes) {}

    [[nodiscard]] bool ReadBit(uint32_t& bit) noexcept {
        const std::size_t byte_index = bit_pos_ >> 3;
        if (byte_index >= bytes_.size()) {
            return false;
        }
        const uint32_t shift = static_cast<uint32_t>(7U - (bit_pos_ & 7U));
        bit = (bytes_[byte_index] >> shift) & 1U;
        ++bit_pos_;
        return true;
    }

    [[nodiscard]] bool ReadUe(uint32_t& value) noexcept {
        uint32_t leading_zeros = 0;
        while (true) {
            uint32_t bit = 0;
            if (!ReadBit(bit)) {
                return false;
            }
            if (bit == 1U) {
                break;
            }
            ++leading_zeros;
            if (leading_zeros > 31U) {
                return false;
            }
        }

        uint32_t suffix = 0;
        for (uint32_t i = 0; i < leading_zeros; ++i) {
            uint32_t bit = 0;
            if (!ReadBit(bit)) {
                return false;
            }
            suffix = (suffix << 1U) | bit;
        }

        if (leading_zeros == 31U && suffix > 0U) {
            return false;
        }
        value = ((1U << leading_zeros) - 1U) + suffix;
        return true;
    }

private:
    std::span<const uint8_t> bytes_;
    std::size_t bit_pos_ = 0;
};

} // namespace

std::string SpsProfileLevel::ToHexString() const {
    if (!valid) {
        return {};
    }
    std::array<char, 6> out{{
        kHexDigits[(profile_idc >> 4U) & 0x0FU],
        kHexDigits[profile_idc & 0x0FU],
        kHexDigits[(constraint_set_flags >> 4U) & 0x0FU],
        kHexDigits[constraint_set_flags & 0x0FU],
        kHexDigits[(level_idc >> 4U) & 0x0FU],
        kHexDigits[level_idc & 0x0FU],
    }};
    return std::string(out.data(), out.size());
}

bool SpsProfileLevel::MatchesExactHex(std::string_view expected_hex) const {
    if (!valid) {
        return false;
    }
    uint8_t exp_profile = 0;
    uint8_t exp_iop = 0;
    uint8_t exp_level = 0;
    if (!ParseProfileLevelHex(expected_hex, exp_profile, exp_iop, exp_level)) {
        return false;
    }
    return profile_idc == exp_profile && constraint_set_flags == exp_iop && level_idc == exp_level;
}

bool SpsProfileLevel::MatchesProfileLevelId(std::string_view expected_sdp_profile_level_id) const {
    if (!valid) {
        return false;
    }
    uint8_t exp_profile = 0;
    uint8_t exp_iop = 0;
    uint8_t exp_level = 0;
    if (!ParseProfileLevelHex(expected_sdp_profile_level_id, exp_profile, exp_iop, exp_level)) {
        return false;
    }
    if (profile_idc != exp_profile || level_idc != exp_level) {
        return false;
    }

    // Exact byte match always succeeds.
    if (constraint_set_flags == exp_iop) {
        return true;
    }

    constexpr uint8_t kConstraintSet1Flag = 0x40; // Constrained Baseline / Main constraint flag
    constexpr uint8_t kConstraintSet3Flag = 0x10; // Intra profiles (e.g. High Intra)

    if (profile_idc == 0x42) {
        // Baseline: if Constrained Baseline was requested, ensure constraint_set1_flag is set
        // (allows 42c0xx and 42e0xx from libx264/NVENC, rejects unconstrained 4200xx).
        const bool expected_constrained = (exp_iop & kConstraintSet1Flag) != 0;
        if (expected_constrained) {
            return (constraint_set_flags & kConstraintSet1Flag) != 0;
        }
        return true;
    }

    if (profile_idc == 0x4d) {
        // Main: libx264 and NVENC commonly emit 4d40xx (constraint_set1_flag=1), which is a
        // valid Main-profile bitstream conforming to RFC 6184 / LG webOS 4d00xx offers.
        const uint8_t disallowed = static_cast<uint8_t>(~(kConstraintSet1Flag | exp_iop));
        return (constraint_set_flags & disallowed) == 0;
    }

    if (profile_idc == 0x64) {
        // High: reject intra/extended constraint mismatches; standard High requires 0x00.
        if (exp_iop == 0x00) {
            return constraint_set_flags == 0x00 && (constraint_set_flags & kConstraintSet3Flag) == 0;
        }
        return false;
    }

    return false;
}

std::vector<NalUnitView> ParseAnnexBNalUnits(std::span<const uint8_t> data) {
    std::vector<NalUnitView> nals;
    std::size_t sc_len = 0;
    std::size_t sc_pos = FindStartCode(data, 0, sc_len);

    while (sc_pos != std::string_view::npos) {
        const std::size_t nal_start = sc_pos + sc_len;
        std::size_t next_sc_len = 0;
        const std::size_t next_sc_pos = FindStartCode(data, nal_start, next_sc_len);
        std::size_t nal_end = (next_sc_pos == std::string_view::npos) ? data.size() : next_sc_pos;

        // Trim trailing zero padding bytes before the next start code or end of buffer.
        while (nal_end > nal_start && data[nal_end - 1] == 0x00) {
            --nal_end;
        }

        if (nal_end > nal_start) {
            const std::span<const uint8_t> nal = data.subspan(nal_start, nal_end - nal_start);
            const auto type = static_cast<H264NalType>(nal[0] & 0x1FU);
            nals.push_back(NalUnitView{
                .type = type,
                .nal = nal,
                .start_code_offset = sc_pos,
                .start_code_length = sc_len,
            });
        }

        sc_pos = next_sc_pos;
        sc_len = next_sc_len;
    }

    return nals;
}

std::vector<uint8_t> RemoveEmulationPreventionBytes(std::span<const uint8_t> data,
                                                    std::size_t max_output_bytes) {
    std::vector<uint8_t> rbsp;
    rbsp.reserve(max_output_bytes > 0 && max_output_bytes < data.size() ? max_output_bytes : data.size());

    std::size_t zero_count = 0;
    for (const uint8_t byte : data) {
        if (zero_count >= 2 && byte == 0x03) {
            zero_count = 0;
            continue;
        }
        rbsp.push_back(byte);
        if (max_output_bytes > 0 && rbsp.size() >= max_output_bytes) {
            break;
        }
        zero_count = (byte == 0x00) ? (zero_count + 1) : 0;
    }

    return rbsp;
}

SpsProfileLevel ParseSpsProfileLevel(std::span<const uint8_t> sps_nal) {
    SpsProfileLevel out{};
    if (sps_nal.size() < 4) {
        return out;
    }
    if (static_cast<H264NalType>(sps_nal[0] & 0x1FU) != H264NalType::kSps) {
        return out;
    }

    out.profile_idc = sps_nal[1];
    out.constraint_set_flags = sps_nal[2];
    out.level_idc = sps_nal[3];
    out.valid = true;
    return out;
}

H264SliceType ParseSliceType(std::span<const uint8_t> slice_nal) {
    if (slice_nal.size() < 2) {
        return H264SliceType::kUnknown;
    }
    const auto type = static_cast<H264NalType>(slice_nal[0] & 0x1FU);
    if (type != H264NalType::kNonIdrSlice && type != H264NalType::kIdrSlice &&
        type != H264NalType::kSliceDataA) {
        return H264SliceType::kUnknown;
    }

    // Slice header `first_mb_in_slice` + `slice_type` fit comfortably in the first 16 RBSP bytes.
    const std::vector<uint8_t> rbsp = RemoveEmulationPreventionBytes(slice_nal.subspan(1), 16);
    BitReader reader(rbsp);

    uint32_t first_mb_in_slice = 0;
    uint32_t raw_slice_type = 0;
    if (!reader.ReadUe(first_mb_in_slice) || !reader.ReadUe(raw_slice_type)) {
        return H264SliceType::kUnknown;
    }
    if (raw_slice_type > 9U) {
        return H264SliceType::kUnknown;
    }
    return static_cast<H264SliceType>(raw_slice_type % 5U);
}

AccessUnitSummary InspectAccessUnit(std::span<const uint8_t> annexb_data) {
    AccessUnitSummary summary{};
    const std::vector<NalUnitView> nals = ParseAnnexBNalUnits(annexb_data);
    summary.nal_count = nals.size();
    summary.valid_annexb = !nals.empty();

    bool seen_sps = false;
    bool seen_pps = false;
    bool seen_idr = false;

    for (const NalUnitView& unit : nals) {
        switch (unit.type) {
        case H264NalType::kSps: {
            seen_sps = true;
            summary.has_sps = true;
            const SpsProfileLevel parsed = ParseSpsProfileLevel(unit.nal);
            if (parsed.valid) {
                summary.sps_profile_level = parsed;
            }
            break;
        }
        case H264NalType::kPps:
            seen_pps = true;
            summary.has_pps = true;
            break;
        case H264NalType::kIdrSlice:
        case H264NalType::kNonIdrSlice: {
            if (unit.type == H264NalType::kIdrSlice) {
                if (!seen_idr) {
                    summary.sps_before_idr = seen_sps;
                    summary.pps_before_idr = seen_pps;
                    seen_idr = true;
                }
                summary.has_idr = true;
                ++summary.idr_count;
            }

            const H264SliceType slice_type = ParseSliceType(unit.nal);
            switch (slice_type) {
            case H264SliceType::kI:
            case H264SliceType::kSI:
                ++summary.i_slice_count;
                break;
            case H264SliceType::kP:
            case H264SliceType::kSP:
                ++summary.p_slice_count;
                break;
            case H264SliceType::kB:
                ++summary.b_slice_count;
                summary.has_b_slice = true;
                break;
            case H264SliceType::kUnknown:
                break;
            }
            break;
        }
        default:
            break;
        }
    }

    return summary;
}

} // namespace llgss::codec
