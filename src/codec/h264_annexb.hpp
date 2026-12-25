#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace llgss::codec {

enum class H264NalType : uint8_t {
    kUnspecified = 0,
    kNonIdrSlice = 1,
    kSliceDataA = 2,
    kSliceDataB = 3,
    kSliceDataC = 4,
    kIdrSlice = 5,
    kSei = 6,
    kSps = 7,
    kPps = 8,
    kAud = 9,
    kEndOfSeq = 10,
    kEndOfStream = 11,
    kFillerData = 12,
};

enum class H264SliceType : uint8_t {
    kP = 0,
    kB = 1,
    kI = 2,
    kSP = 3,
    kSI = 4,
    kUnknown = 255,
};

/// Non-owning view of a single Annex-B NAL unit (header + payload, start code excluded).
struct NalUnitView {
    H264NalType type = H264NalType::kUnspecified;
    std::span<const uint8_t> nal;
    std::size_t start_code_offset = 0;
    std::size_t start_code_length = 0;
};

/// Parsed SPS profile/constraint/level triple (nal[1..3]).
struct SpsProfileLevel {
    uint8_t profile_idc = 0;
    uint8_t constraint_set_flags = 0;
    uint8_t level_idc = 0;
    bool valid = false;

    /// Returns lowercase 6-hex-character `profile-level-id` string (e.g. "42c02a", "64002a").
    [[nodiscard]] std::string ToHexString() const;

    /// Exact case-insensitive comparison against a 6-hex-character string.
    [[nodiscard]] bool MatchesExactHex(std::string_view expected_hex) const;

    /// RFC 6184 / LG webOS guardrail check against a requested SDP `profile-level-id`.
    /// Requires exact `profile_idc` and `level_idc` match, plus valid constraint bits:
    /// - Constrained Baseline (0x42): requires `constraint_set1_flag` (0x40) when expected sets it.
    /// - Main (0x4d): allows `0x00` or `0x40` (`constraint_set1_flag` subset).
    /// - High (0x64): requires exact `constraint_set_flags == 0x00`.
    [[nodiscard]] bool MatchesProfileLevelId(std::string_view expected_sdp_profile_level_id) const;
};

struct AccessUnitSummary {
    bool valid_annexb = false;
    bool has_sps = false;
    bool has_pps = false;
    bool has_idr = false;
    bool sps_before_idr = false;
    bool pps_before_idr = false;
    bool has_b_slice = false;
    std::size_t nal_count = 0;
    std::size_t idr_count = 0;
    std::size_t i_slice_count = 0;
    std::size_t p_slice_count = 0;
    std::size_t b_slice_count = 0;
    SpsProfileLevel sps_profile_level{};
};

/// Parses an Annex-B H.264 bitstream supporting both 3-byte (00 00 01) and 4-byte (00 00 00 01)
/// start codes. Returned spans reference `data` and must not outlive it.
[[nodiscard]] std::vector<NalUnitView> ParseAnnexBNalUnits(std::span<const uint8_t> data);

/// Removes H.264 emulation-prevention bytes (00 00 03 xx -> 00 00 xx).
/// If `max_output_bytes > 0`, stops once that many RBSP bytes have been decoded.
[[nodiscard]] std::vector<uint8_t> RemoveEmulationPreventionBytes(std::span<const uint8_t> data,
                                                                  std::size_t max_output_bytes = 0);

/// Extracts `profile_idc`, `constraint_set_flags`, and `level_idc` (nal[1..3]) from an SPS NAL.
[[nodiscard]] SpsProfileLevel ParseSpsProfileLevel(std::span<const uint8_t> sps_nal);

/// Parses `slice_type` (via Exp-Golomb `ue(v)`) from a slice NAL unit (type 1 or 5).
[[nodiscard]] H264SliceType ParseSliceType(std::span<const uint8_t> slice_nal);

/// Inspects a single encoded Annex-B access unit for SPS/PPS placement, B-slices, and profile.
[[nodiscard]] AccessUnitSummary InspectAccessUnit(std::span<const uint8_t> annexb_data);

} // namespace llgss::codec
