#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "codec/h264_annexb.hpp"

namespace {

using llgss::codec::AccessUnitSummary;
using llgss::codec::H264NalType;
using llgss::codec::H264SliceType;
using llgss::codec::InspectAccessUnit;
using llgss::codec::ParseAnnexBNalUnits;
using llgss::codec::ParseSliceType;
using llgss::codec::ParseSpsProfileLevel;
using llgss::codec::RemoveEmulationPreventionBytes;
using llgss::codec::SpsProfileLevel;

void AppendStartCode4(std::vector<uint8_t>& buf) {
    buf.insert(buf.end(), {0x00, 0x00, 0x00, 0x01});
}

void AppendStartCode3(std::vector<uint8_t>& buf) {
    buf.insert(buf.end(), {0x00, 0x00, 0x01});
}

// Encodes `first_mb_in_slice` and `slice_type` as Exp-Golomb ue(v) bits into a slice RBSP byte.
uint8_t EncodeSliceHeaderByte(uint32_t first_mb, uint32_t slice_type) {
    uint32_t bits = 0;
    uint32_t nbits = 0;
    auto push_bit = [&](uint32_t b) {
        bits = (bits << 1U) | (b & 1U);
        ++nbits;
    };
    auto push_ue = [&](uint32_t v) {
        const uint32_t code_num = v + 1U;
        uint32_t len = 0;
        for (uint32_t tmp = code_num; tmp > 0; tmp >>= 1U) {
            ++len;
        }
        for (uint32_t i = 0; i + 1 < len; ++i) {
            push_bit(0U);
        }
        for (int i = static_cast<int>(len) - 1; i >= 0; --i) {
            push_bit((code_num >> static_cast<uint32_t>(i)) & 1U);
        }
    };
    push_ue(first_mb);
    push_ue(slice_type);
    EXPECT_LE(nbits, 8U);
    return static_cast<uint8_t>(bits << (8U - nbits));
}

TEST(H264AnnexBTest, ParsesMixed3And4ByteStartCodes) {
    std::vector<uint8_t> stream;
    AppendStartCode4(stream);
    stream.insert(stream.end(), {0x67, 0x64, 0x00, 0x2a, 0xac}); // SPS
    AppendStartCode3(stream);
    stream.insert(stream.end(), {0x68, 0xee, 0x3c}); // PPS
    AppendStartCode4(stream);
    stream.insert(stream.end(), {0x65, EncodeSliceHeaderByte(0, 7), 0xaa}); // IDR I-slice

    const auto nals = ParseAnnexBNalUnits(stream);
    ASSERT_EQ(nals.size(), 3U);

    EXPECT_EQ(nals[0].type, H264NalType::kSps);
    EXPECT_EQ(nals[0].start_code_length, 4U);
    EXPECT_EQ(nals[0].nal.size(), 5U);

    EXPECT_EQ(nals[1].type, H264NalType::kPps);
    EXPECT_EQ(nals[1].start_code_length, 3U);
    EXPECT_EQ(nals[1].nal.size(), 3U);

    EXPECT_EQ(nals[2].type, H264NalType::kIdrSlice);
    EXPECT_EQ(nals[2].start_code_length, 4U);
    EXPECT_EQ(nals[2].nal.size(), 3U);
}

TEST(H264AnnexBTest, EmptyOrNoStartCodeReturnsEmpty) {
    EXPECT_TRUE(ParseAnnexBNalUnits({}).empty());
    const std::vector<uint8_t> garbage{0x12, 0x34, 0x00, 0x00, 0x02};
    EXPECT_TRUE(ParseAnnexBNalUnits(garbage).empty());
}

TEST(H264AnnexBTest, RemovesEmulationPreventionBytes) {
    const std::vector<uint8_t> ebsp{0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x01, 0x00, 0x00, 0x03, 0x03, 0x42};
    const std::vector<uint8_t> rbsp = RemoveEmulationPreventionBytes(ebsp);
    const std::vector<uint8_t> expected{0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x03, 0x42};
    EXPECT_EQ(rbsp, expected);
}

TEST(H264AnnexBTest, ParsesSpsProfileLevelAndMatchesGuardrail) {
    const std::vector<uint8_t> sps_cb_x264{0x67, 0x42, 0xc0, 0x2a, 0xda};
    const SpsProfileLevel cb = ParseSpsProfileLevel(sps_cb_x264);
    ASSERT_TRUE(cb.valid);
    EXPECT_EQ(cb.ToHexString(), "42c02a");
    EXPECT_TRUE(cb.MatchesExactHex("42C02A"));
    EXPECT_TRUE(cb.MatchesProfileLevelId("42e02a"));
    EXPECT_FALSE(cb.MatchesProfileLevelId("4d002a"));
    EXPECT_FALSE(cb.MatchesProfileLevelId("64002a"));
    EXPECT_FALSE(cb.MatchesProfileLevelId("42e028"));

    // Unconstrained Baseline (42002a) must not match Constrained Baseline (42e02a).
    const std::vector<uint8_t> sps_unconstrained_b{0x67, 0x42, 0x00, 0x2a};
    EXPECT_FALSE(ParseSpsProfileLevel(sps_unconstrained_b).MatchesProfileLevelId("42e02a"));

    const std::vector<uint8_t> sps_main_x264{0x67, 0x4d, 0x40, 0x2a};
    const SpsProfileLevel main_pl = ParseSpsProfileLevel(sps_main_x264);
    ASSERT_TRUE(main_pl.valid);
    EXPECT_EQ(main_pl.ToHexString(), "4d402a");
    EXPECT_TRUE(main_pl.MatchesProfileLevelId("4d002a"));
    EXPECT_FALSE(main_pl.MatchesProfileLevelId("64002a"));

    const std::vector<uint8_t> sps_high{0x67, 0x64, 0x00, 0x2a};
    const SpsProfileLevel high_pl = ParseSpsProfileLevel(sps_high);
    ASSERT_TRUE(high_pl.valid);
    EXPECT_EQ(high_pl.ToHexString(), "64002a");
    EXPECT_TRUE(high_pl.MatchesExactHex("64002a"));
    EXPECT_TRUE(high_pl.MatchesProfileLevelId("64002a"));
    EXPECT_FALSE(high_pl.MatchesProfileLevelId("4d002a"));

    // Non-SPS or too-short NAL units must return invalid.
    const std::vector<uint8_t> not_sps{0x68, 0x64, 0x00, 0x2a};
    const std::vector<uint8_t> short_sps{0x67, 0x64, 0x00};
    EXPECT_FALSE(ParseSpsProfileLevel(not_sps).valid);
    EXPECT_FALSE(ParseSpsProfileLevel(short_sps).valid);
}

TEST(H264AnnexBTest, ParsesSliceTypesViaExpGolomb) {
    auto slice_type_of = [](std::initializer_list<uint8_t> bytes) {
        const std::vector<uint8_t> buf(bytes);
        return ParseSliceType(buf);
    };

    // Non-IDR P-slice (0 and 5)
    EXPECT_EQ(slice_type_of({0x41, EncodeSliceHeaderByte(0, 0)}), H264SliceType::kP);
    EXPECT_EQ(slice_type_of({0x41, EncodeSliceHeaderByte(0, 5)}), H264SliceType::kP);

    // Non-IDR B-slice (1 and 6), including non-zero first_mb_in_slice
    EXPECT_EQ(slice_type_of({0x01, EncodeSliceHeaderByte(0, 1)}), H264SliceType::kB);
    EXPECT_EQ(slice_type_of({0x01, EncodeSliceHeaderByte(2, 6)}), H264SliceType::kB);

    // IDR I-slice (2 and 7)
    EXPECT_EQ(slice_type_of({0x65, EncodeSliceHeaderByte(0, 2)}), H264SliceType::kI);
    EXPECT_EQ(slice_type_of({0x65, EncodeSliceHeaderByte(0, 7)}), H264SliceType::kI);

    // SP (3/8) and SI (4/9)
    EXPECT_EQ(slice_type_of({0x41, EncodeSliceHeaderByte(0, 3)}), H264SliceType::kSP);
    EXPECT_EQ(slice_type_of({0x41, EncodeSliceHeaderByte(0, 4)}), H264SliceType::kSI);

    // Emulation prevention inside slice header bytes is stripped cleanly.
    EXPECT_EQ(slice_type_of({0x41, 0x00, 0x00, 0x03, 0x01}), H264SliceType::kUnknown);
}

TEST(H264AnnexBTest, InspectAccessUnitChecksSpsPpsOrderAndBSlices) {
    // Good IDR access unit: SPS -> PPS -> IDR (I-slice)
    std::vector<uint8_t> good_idr;
    AppendStartCode4(good_idr);
    good_idr.insert(good_idr.end(), {0x67, 0x64, 0x00, 0x2a});
    AppendStartCode4(good_idr);
    good_idr.insert(good_idr.end(), {0x68, 0xee, 0x3c});
    AppendStartCode4(good_idr);
    good_idr.insert(good_idr.end(), {0x65, EncodeSliceHeaderByte(0, 7)});

    const AccessUnitSummary good = InspectAccessUnit(good_idr);
    EXPECT_TRUE(good.valid_annexb);
    EXPECT_TRUE(good.has_sps);
    EXPECT_TRUE(good.has_pps);
    EXPECT_TRUE(good.has_idr);
    EXPECT_TRUE(good.sps_before_idr);
    EXPECT_TRUE(good.pps_before_idr);
    EXPECT_FALSE(good.has_b_slice);
    EXPECT_EQ(good.i_slice_count, 1U);
    EXPECT_EQ(good.b_slice_count, 0U);
    EXPECT_EQ(good.sps_profile_level.ToHexString(), "64002a");

    // Bad IDR access unit: IDR precedes SPS/PPS and also contains a B-slice
    std::vector<uint8_t> bad_au;
    AppendStartCode4(bad_au);
    bad_au.insert(bad_au.end(), {0x65, EncodeSliceHeaderByte(0, 7)});
    AppendStartCode3(bad_au);
    bad_au.insert(bad_au.end(), {0x67, 0x42, 0xc0, 0x2a});
    AppendStartCode3(bad_au);
    bad_au.insert(bad_au.end(), {0x68, 0xce});
    AppendStartCode3(bad_au);
    bad_au.insert(bad_au.end(), {0x01, EncodeSliceHeaderByte(0, 1)});

    const AccessUnitSummary bad = InspectAccessUnit(bad_au);
    EXPECT_TRUE(bad.has_idr);
    EXPECT_FALSE(bad.sps_before_idr);
    EXPECT_FALSE(bad.pps_before_idr);
    EXPECT_TRUE(bad.has_b_slice);
    EXPECT_EQ(bad.b_slice_count, 1U);
}

} // namespace
