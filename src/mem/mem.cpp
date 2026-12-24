#include "mem/mem.h"

#include <vector>

namespace jcc::mem {
namespace {

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool decodeUtf16LeStrict(const uint8_t* bytes, size_t unitCount, std::string& out) {
    for (size_t i = 0; i < unitCount; ++i) {
        const uint32_t u = static_cast<uint32_t>(bytes[i * 2]) |
                           (static_cast<uint32_t>(bytes[i * 2 + 1]) << 8);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 >= unitCount) return false;
            const uint32_t lo = static_cast<uint32_t>(bytes[(i + 1) * 2]) |
                                (static_cast<uint32_t>(bytes[(i + 1) * 2 + 1]) << 8);
            if (lo < 0xDC00u || lo > 0xDFFFu) return false;
            const uint32_t cp = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
            appendUtf8(out, cp);
            ++i;
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return false;
        } else {
            appendUtf8(out, u);
        }
    }
    return true;
}

} // namespace

bool Mem::chain(uint64_t base, std::initializer_list<uint64_t> offsets, uint64_t& out) {
    out = 0;
    uint64_t cur = base;
    for (uint64_t off : offsets) {
        uint64_t next = 0;
        if (!backend_.read(cur + off, &next, sizeof(next))) {
            out = 0;
            return false;
        }
        cur = next;
    }
    out = cur;
    return true;
}

std::optional<uint64_t> Mem::chain(uint64_t base, std::initializer_list<uint64_t> offsets) {
    uint64_t out = 0;
    if (!chain(base, offsets, out)) return std::nullopt;
    return out;
}

bool Mem::readIl2CppString(uint64_t stringObj, std::string& outUtf8, uint32_t maxChars) {
    outUtf8.clear();
    if (stringObj == 0) return false;
    int32_t length = 0;
    if (!backend_.read(stringObj + kIl2CppStringLength, &length, sizeof(length))) return false;
    if (length < 0 || static_cast<uint32_t>(length) > maxChars) return false;
    if (length == 0) return true;

    const size_t units = static_cast<size_t>(length);
    std::vector<uint8_t> raw(units * 2);
    if (!backend_.read(stringObj + kIl2CppStringChars, raw.data(), raw.size())) return false;

    std::string decoded;
    decoded.reserve(units * 2);
    if (!decodeUtf16LeStrict(raw.data(), units, decoded)) return false;
    outUtf8 = std::move(decoded);
    return true;
}

std::string Mem::readIl2CppString(uint64_t stringObj) {
    // Convenience overload: returns "" both on decode/read failure and for a valid empty string.
    std::string out;
    if (!readIl2CppString(stringObj, out)) return {};
    return out;
}

bool Mem::arrayLength(uint64_t arrayObj, uint64_t& outLength) {
    outLength = 0;
    if (arrayObj == 0) return false;
    return backend_.read(arrayObj + kIl2CppArrayMaxLength, &outLength, sizeof(outLength));
}

bool Mem::listItems(uint64_t listObj, uint64_t& outItems) {
    outItems = 0;
    if (listObj == 0) return false;
    return backend_.read(listObj + kIl2CppListItems, &outItems, sizeof(outItems));
}

bool Mem::listSize(uint64_t listObj, int32_t& outSize) {
    outSize = 0;
    if (listObj == 0) return false;
    return backend_.read(listObj + kIl2CppListSize, &outSize, sizeof(outSize));
}

} // namespace jcc::mem
