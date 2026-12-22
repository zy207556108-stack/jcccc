#include "mem/mem.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <utility>

namespace jcc::mem {

uint64_t Mem::chain(uint64_t base, std::initializer_list<uint64_t> offsets) {
    uint64_t current = base;
    for (uint64_t offset : offsets) {
        uint64_t next = 0;
        if (!read(current + offset, next)) return 0;
        current = next;
    }
    return current;
}

std::string Mem::readIl2CppString(uint64_t stringObj) {
    if (!stringObj) return {};
    int32_t length = 0;
    if (!read(stringObj + kIl2CppStringLength, length)) return {};
    if (length <= 0 || length > 4096) return {};

    std::wstring wide(static_cast<size_t>(length), L'\0');
    if (!readRaw(stringObj + kIl2CppStringChars, wide.data(),
                 static_cast<size_t>(length) * sizeof(wchar_t))) {
        return {};
    }

    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), length, out.data(), needed, nullptr, nullptr);
    return out;
}

int32_t Mem::arrayLength(uint64_t arrayObj) {
    return arrayObj ? readOr<int32_t>(arrayObj + kIl2CppArrayMaxLength) : 0;
}

uint64_t Mem::arrayData(uint64_t arrayObj) {
    return arrayObj ? arrayObj + kIl2CppArrayVector : 0;
}

uint64_t Mem::listItems(uint64_t listObj) {
    return listObj ? readOr<uint64_t>(listObj + kIl2CppListItems) : 0;
}

int32_t Mem::listSize(uint64_t listObj) {
    return listObj ? readOr<int32_t>(listObj + kIl2CppListSize) : 0;
}

std::vector<int16_t> Mem::parsePattern(const std::string& pattern) {
    std::vector<int16_t> bytes;
    size_t i = 0;
    while (i < pattern.size()) {
        while (i < pattern.size() && std::isspace(static_cast<unsigned char>(pattern[i]))) ++i;
        size_t end = i;
        while (end < pattern.size() && !std::isspace(static_cast<unsigned char>(pattern[end]))) ++end;
        if (end > i) {
            const std::string token = pattern.substr(i, end - i);
            if (token == "?" || token == "??") {
                bytes.push_back(-1);
            } else {
                try {
                    bytes.push_back(static_cast<int16_t>(std::stoi(token, nullptr, 16)));
                } catch (const std::exception&) {
                    return {};
                }
            }
        }
        i = end;
    }
    return bytes;
}

std::vector<uint64_t> Mem::scan(const drv::ModuleInfo& module, const std::string& pattern,
                                size_t maxHits) {
    std::vector<uint64_t> hits;
    const std::vector<int16_t> wanted = parsePattern(pattern);
    if (wanted.empty() || !module.base || !module.size || scanChunk_ == 0) return hits;

    const size_t patternLength = wanted.size();
    const size_t overlap = patternLength - 1;
    const uint64_t end = module.base + module.size;
    std::vector<uint8_t> buffer(scanChunk_ + overlap);

    for (uint64_t start = module.base; start < end && hits.size() < maxHits; start += scanChunk_) {
        size_t length = static_cast<size_t>(std::min<uint64_t>(scanChunk_ + overlap, end - start));
        if (!readRaw(start, buffer.data(), length)) continue; // unreadable page

        for (size_t i = 0; i + patternLength <= length; ++i) {
            bool match = true;
            for (size_t k = 0; k < patternLength; ++k) {
                if (wanted[k] >= 0 && buffer[i + k] != static_cast<uint8_t>(wanted[k])) {
                    match = false;
                    break;
                }
            }
            if (!match) continue;
            hits.push_back(start + i);
            if (hits.size() >= maxHits) break;
        }
    }
    return hits;
}

} // namespace jcc::mem
