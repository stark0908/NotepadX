#include <gtest/gtest.h>
#include "platform/Encoding.h"

using namespace notepadx;

TEST(EncodingTest, DetectValidUtf8) {
    const std::string text = "Hello, World! 🚀 Привет, мир!";
    auto det = Encoding::detect(text);
    EXPECT_EQ(det.type, EncodingType::Utf8);
    EXPECT_EQ(det.name, "UTF-8");
    EXPECT_EQ(det.bomLength, 0);
    EXPECT_TRUE(Encoding::isValidUtf8(text));
}

TEST(EncodingTest, DetectUtf8Bom) {
    const std::string text = "\xEF\xBB\xBFHello with BOM";
    auto det = Encoding::detect(text);
    EXPECT_EQ(det.type, EncodingType::Utf8Bom);
    EXPECT_EQ(det.name, "UTF-8 BOM");
    EXPECT_EQ(det.bomLength, 3);

    const auto stripped = Encoding::toUtf8(text, det.type);
    ASSERT_TRUE(stripped.has_value());
    EXPECT_EQ(*stripped, "Hello with BOM");

    EXPECT_EQ(Encoding::fromUtf8(*stripped, det.type), text);
}

TEST(EncodingTest, DetectUtf16Le) {
    // "Hi" in UTF-16LE with BOM: FF FE 48 00 69 00
    const std::string raw = std::string("\xFF\xFE\x48\x00\x69\x00", 6);
    auto det = Encoding::detect(raw);
    EXPECT_EQ(det.type, EncodingType::Utf16Le);
    EXPECT_EQ(det.name, "UTF-16 LE");

    EXPECT_EQ(Encoding::toUtf8(raw, det.type), "Hi");
}

TEST(EncodingTest, DetectUtf16Be) {
    // "Hi" in UTF-16BE with BOM: FE FF 00 48 00 69
    const std::string raw = std::string("\xFE\xFF\x00\x48\x00\x69", 6);
    auto det = Encoding::detect(raw);
    EXPECT_EQ(det.type, EncodingType::Utf16Be);
    EXPECT_EQ(det.name, "UTF-16 BE");

    EXPECT_EQ(Encoding::toUtf8(raw, det.type), "Hi");
}

TEST(EncodingTest, DetectLatin1FallbackAndConvert) {
    // Byte 0xE9 is 'é' in ISO-8859-1, but invalid lone continuation byte in UTF-8
    const std::string latin1 = "Caf\xE9";
    auto det = Encoding::detect(latin1);
    EXPECT_EQ(det.type, EncodingType::Latin1);
    EXPECT_EQ(det.name, "ISO-8859-1");

    const auto utf8 = Encoding::toUtf8(latin1, det.type);
    ASSERT_TRUE(utf8.has_value());
    EXPECT_EQ(*utf8, "Café");

    EXPECT_EQ(Encoding::fromUtf8(*utf8, det.type), latin1);
}

TEST(EncodingTest, Utf16RoundTripsBomUnicodeNulAndMixedLineEndings) {
    const std::string text = std::string("A\0", 2) + "é🚀\r\n\n\r";
    const std::string littleEndian("\xFF\xFE\x41\x00\x00\x00\xE9\x00\x3D\xD8\x80\xDE"
                                   "\x0D\x00\x0A\x00\x0A\x00\x0D\x00", 20);
    const std::string bigEndian("\xFE\xFF\x00\x41\x00\x00\x00\xE9\xD8\x3D\xDE\x80"
                                "\x00\x0D\x00\x0A\x00\x0A\x00\x0D", 20);

    EXPECT_EQ(Encoding::toUtf8(littleEndian, EncodingType::Utf16Le), text);
    EXPECT_EQ(Encoding::toUtf8(bigEndian, EncodingType::Utf16Be), text);
    EXPECT_EQ(Encoding::fromUtf8(text, EncodingType::Utf16Le), littleEndian);
    EXPECT_EQ(Encoding::fromUtf8(text, EncodingType::Utf16Be), bigEndian);
}

TEST(EncodingTest, RejectsMalformedBomMarkedText) {
    EXPECT_FALSE(Encoding::toUtf8("\xEF\xBB\xBF\xF0\x9F", EncodingType::Utf8Bom));
    EXPECT_FALSE(Encoding::toUtf8("\xEF\xBB\xBF\xED\xA0\x80", EncodingType::Utf8Bom));

    for (const auto type : {EncodingType::Utf16Le, EncodingType::Utf16Be}) {
        const bool le = type == EncodingType::Utf16Le;
        const std::string bom = le ? "\xFF\xFE" : "\xFE\xFF";
        const std::string high(le ? "\x00\xD8" : "\xD8\x00", 2);
        const std::string low(le ? "\x00\xDC" : "\xDC\x00", 2);
        const std::string ascii(le ? "\x41\x00" : "\x00\x41", 2);
        EXPECT_FALSE(Encoding::toUtf8(bom + high, type));
        EXPECT_FALSE(Encoding::toUtf8(bom + low, type));
        EXPECT_FALSE(Encoding::toUtf8(bom + high + ascii, type));
        EXPECT_FALSE(Encoding::toUtf8(bom + ascii + "\x41", type));
    }
}

TEST(EncodingTest, Latin1RoundTripsAllBytesAndRejectsUnrepresentableText) {
    std::string bytes;
    for (unsigned int byte = 0; byte < 256; ++byte) {
        bytes.push_back(static_cast<char>(byte));
    }
    const auto decoded = Encoding::toUtf8(bytes, EncodingType::Latin1);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_TRUE(Encoding::isValidUtf8(*decoded));
    EXPECT_EQ(Encoding::fromUtf8(*decoded, EncodingType::Latin1), bytes);
    EXPECT_FALSE(Encoding::fromUtf8("€", EncodingType::Latin1));
    EXPECT_FALSE(Encoding::fromUtf8("🚀", EncodingType::Latin1));
    EXPECT_FALSE(Encoding::fromUtf8("\xC3", EncodingType::Latin1));
    EXPECT_EQ(Encoding::detect("Café\xF0\x9F").type, EncodingType::Latin1);
}
