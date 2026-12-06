#include "platform/Encoding.h"

#include <cstdint>

namespace notepadx {
namespace {

constexpr uint32_t kInvalidScalar = 0x110000;
constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";
constexpr std::string_view kUtf16LeBom = "\xFF\xFE";
constexpr std::string_view kUtf16BeBom = "\xFE\xFF";

uint32_t readUtf8Scalar(std::string_view data, size_t& offset) {
    const auto lead = static_cast<uint8_t>(data[offset++]);
    if (lead < 0x80) {
        return lead;
    }
    if (lead < 0xC2 || lead > 0xF4) {
        return kInvalidScalar;
    }

    const size_t continuationCount = lead < 0xE0 ? 1 : (lead < 0xF0 ? 2 : 3);
    if (data.size() - offset < continuationCount) {
        return kInvalidScalar;
    }
    constexpr uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    uint32_t scalar = lead & (0x7F >> (continuationCount + 1));
    for (size_t i = 0; i < continuationCount; ++i) {
        const auto byte = static_cast<uint8_t>(data[offset++]);
        if ((byte & 0xC0) != 0x80) {
            return kInvalidScalar;
        }
        scalar = (scalar << 6) | (byte & 0x3F);
    }
    if (scalar < minimum[continuationCount] || scalar > 0x10FFFF ||
        (scalar >= 0xD800 && scalar <= 0xDFFF)) {
        return kInvalidScalar;
    }
    return scalar;
}

void appendUtf8(std::string& out, uint32_t scalar) {
    if (scalar < 0x80) {
        out.push_back(static_cast<char>(scalar));
        return;
    }
    if (scalar < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (scalar >> 6)));
    } else if (scalar < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (scalar >> 12)));
        out.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (scalar >> 18)));
        out.push_back(static_cast<char>(0x80 | ((scalar >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((scalar >> 6) & 0x3F)));
    }
    out.push_back(static_cast<char>(0x80 | (scalar & 0x3F)));
}

uint16_t readUtf16Unit(std::string_view data, size_t offset, bool littleEndian) {
    const auto first = static_cast<uint8_t>(data[offset]);
    const auto second = static_cast<uint8_t>(data[offset + 1]);
    return littleEndian ? (second << 8) | first : (first << 8) | second;
}

void appendUtf16Unit(std::string& out, uint16_t unit, bool littleEndian) {
    const auto low = static_cast<char>(unit & 0xFF);
    const auto high = static_cast<char>(unit >> 8);
    out.push_back(littleEndian ? low : high);
    out.push_back(littleEndian ? high : low);
}

std::optional<std::string> decodeUtf16(std::string_view data, bool littleEndian) {
    const auto bom = littleEndian ? kUtf16LeBom : kUtf16BeBom;
    if (data.starts_with(bom)) {
        data.remove_prefix(bom.size());
    }
    if (data.size() % 2 != 0) {
        return std::nullopt;
    }

    std::string out;
    out.reserve(data.size());
    for (size_t offset = 0; offset < data.size(); offset += 2) {
        uint32_t scalar = readUtf16Unit(data, offset, littleEndian);
        if (scalar >= 0xD800 && scalar <= 0xDBFF) {
            if (data.size() - offset < 4) {
                return std::nullopt;
            }
            const auto low = readUtf16Unit(data, offset + 2, littleEndian);
            if (low < 0xDC00 || low > 0xDFFF) {
                return std::nullopt;
            }
            scalar = 0x10000 + (((scalar - 0xD800) << 10) | (low - 0xDC00));
            offset += 2;
        } else if (scalar >= 0xDC00 && scalar <= 0xDFFF) {
            return std::nullopt;
        }
        appendUtf8(out, scalar);
    }
    return out;
}

} // namespace

bool Encoding::isValidUtf8(std::string_view data) {
    size_t offset = 0;
    while (offset < data.size()) {
        if (readUtf8Scalar(data, offset) == kInvalidScalar) {
            return false;
        }
    }
    return true;
}

DetectedEncoding Encoding::detect(std::string_view rawData) {
    if (rawData.starts_with(kUtf8Bom)) {
        return {EncodingType::Utf8Bom, "UTF-8 BOM", kUtf8Bom.size()};
    }
    if (rawData.starts_with(kUtf16LeBom)) {
        return {EncodingType::Utf16Le, "UTF-16 LE", kUtf16LeBom.size()};
    }
    if (rawData.starts_with(kUtf16BeBom)) {
        return {EncodingType::Utf16Be, "UTF-16 BE", kUtf16BeBom.size()};
    }
    if (isValidUtf8(rawData)) {
        return {EncodingType::Utf8, "UTF-8", 0};
    }
    return {EncodingType::Latin1, "ISO-8859-1", 0};
}

std::optional<std::string> Encoding::toUtf8(std::string_view rawData, EncodingType type) {
    switch (type) {
        case EncodingType::Utf8Bom:
            if (!rawData.starts_with(kUtf8Bom)) {
                return std::nullopt;
            }
            rawData.remove_prefix(kUtf8Bom.size());
            [[fallthrough]];
        case EncodingType::Utf8:
            if (!isValidUtf8(rawData)) {
                return std::nullopt;
            }
            return std::string(rawData);
        case EncodingType::Latin1: {
            std::string out;
            out.reserve(rawData.size());
            for (const char byte : rawData) {
                appendUtf8(out, static_cast<uint8_t>(byte));
            }
            return out;
        }
        case EncodingType::Utf16Le:
        case EncodingType::Utf16Be:
            return decodeUtf16(rawData, type == EncodingType::Utf16Le);
    }
    return std::nullopt;
}

std::optional<std::string> Encoding::fromUtf8(std::string_view utf8Data, EncodingType type) {
    if (type == EncodingType::Utf8 || type == EncodingType::Utf8Bom) {
        if (!isValidUtf8(utf8Data)) {
            return std::nullopt;
        }
        std::string out(type == EncodingType::Utf8Bom ? kUtf8Bom : std::string_view{});
        out.append(utf8Data);
        return out;
    }

    const bool littleEndian = type == EncodingType::Utf16Le;
    if (type != EncodingType::Latin1 && !littleEndian && type != EncodingType::Utf16Be) {
        return std::nullopt;
    }
    std::string out;
    if (type != EncodingType::Latin1) {
        out.append(littleEndian ? kUtf16LeBom : kUtf16BeBom);
    }
    for (size_t offset = 0; offset < utf8Data.size();) {
        uint32_t scalar = readUtf8Scalar(utf8Data, offset);
        if (scalar == kInvalidScalar) {
            return std::nullopt;
        }
        if (type == EncodingType::Latin1) {
            if (scalar > 0xFF) {
                return std::nullopt;
            }
            out.push_back(static_cast<char>(scalar));
        } else if (scalar < 0x10000) {
            appendUtf16Unit(out, static_cast<uint16_t>(scalar), littleEndian);
        } else {
            scalar -= 0x10000;
            appendUtf16Unit(out, 0xD800 | (scalar >> 10), littleEndian);
            appendUtf16Unit(out, 0xDC00 | (scalar & 0x3FF), littleEndian);
        }
    }
    return out;
}

} // namespace notepadx
