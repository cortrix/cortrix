#include <gtest/gtest.h>

#include <string>

#include "cortrix/common/base64.h"

namespace cortrix {
namespace {

std::string Encode(const std::string& in) {
    static const char* kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) |
                           (static_cast<uint8_t>(in[i + 1]) << 8) |
                           static_cast<uint8_t>(in[i + 2]);
        for (int s = 18; s >= 0; s -= 6) out += kAlphabet[(v >> s) & 63];
    }
    const size_t rest = in.size() - i;
    if (rest == 1) {
        const uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += "==";
    } else if (rest == 2) {
        const uint32_t v = (static_cast<uint8_t>(in[i]) << 16) |
                           (static_cast<uint8_t>(in[i + 1]) << 8);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

std::string Decoded(const std::string& in) {
    std::string out;
    EXPECT_TRUE(Base64Decode(in, &out)) << "input: " << in;
    return out;
}

bool Rejects(const std::string& in) {
    std::string out;
    return !Base64Decode(in, &out);
}

TEST(Base64DecodeTest, Rfc4648Vectors) {
    EXPECT_EQ(Decoded(""), "");
    EXPECT_EQ(Decoded("Zg=="), "f");
    EXPECT_EQ(Decoded("Zm8="), "fo");
    EXPECT_EQ(Decoded("Zm9v"), "foo");
    EXPECT_EQ(Decoded("Zm9vYg=="), "foob");
    EXPECT_EQ(Decoded("Zm9vYmE="), "fooba");
    EXPECT_EQ(Decoded("Zm9vYmFy"), "foobar");
}

TEST(Base64DecodeTest, RoundTripsEveryByteValueAndLength) {
    std::string all;
    for (int b = 0; b < 256; ++b) all.push_back(static_cast<char>(b));
    for (size_t len = 0; len <= all.size(); ++len) {
        const std::string in = all.substr(all.size() - len);
        EXPECT_EQ(Decoded(Encode(in)), in) << "length " << len;
    }
}

TEST(Base64DecodeTest, PaddingIsOptional) {
    EXPECT_EQ(Decoded("Zg"), "f");
    EXPECT_EQ(Decoded("Zm8"), "fo");
}

TEST(Base64DecodeTest, SkipsLineBreaksAndSpaces) {
    EXPECT_EQ(Decoded("Zm9v\r\nYmFy\n"), "foobar");
    EXPECT_EQ(Decoded(" Zm9v YmE= "), "fooba");
}

TEST(Base64DecodeTest, RejectsMalformedInput) {
    EXPECT_TRUE(Rejects("Zm9v!mFy"));    // character outside the alphabet
    EXPECT_TRUE(Rejects("Zm9v-_Fy"));    // URL-safe alphabet
    EXPECT_TRUE(Rejects("Zg==Zm8="));    // data after padding
    EXPECT_TRUE(Rejects("Z"));           // a lone sextet encodes no byte
    EXPECT_TRUE(Rejects("Zm9vY"));
    EXPECT_TRUE(Rejects("Zg==="));       // too much padding
    EXPECT_TRUE(Rejects("Zm8=="));       // padding that does not close the group
    EXPECT_TRUE(Rejects("=="));
    EXPECT_TRUE(Rejects(std::string("Zm9v\0YmFy", 9)));  // NUL
}

}  // namespace
}  // namespace cortrix
