// Typed access, pointer chains and IL2CPP object helpers on top of a Driver.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <type_traits>
#include <vector>

#include "drv/drv_api.h"

namespace jcc::mem {

// IL2CPP object layouts on x64. Il2CppDumper output is still the source of
// truth for game types; these are the engine-level headers every type shares.
inline constexpr uint64_t kIl2CppStringLength   = 0x10; // int32, UTF-16 code units
inline constexpr uint64_t kIl2CppStringChars    = 0x14; // UTF-16, no terminator
inline constexpr uint64_t kIl2CppArrayMaxLength = 0x18; // intptr_t; low 32 bits suffice
inline constexpr uint64_t kIl2CppArrayVector    = 0x20; // first element
inline constexpr uint64_t kIl2CppListItems      = 0x10; // Il2CppArray*
inline constexpr uint64_t kIl2CppListSize       = 0x18; // int32

class Mem {
public:
    explicit Mem(drv::Driver& driver) : driver_(driver) {}

    drv::Driver& driver() { return driver_; }

    bool readRaw(uint64_t va, void* dst, size_t size) { return driver_.read(va, dst, size); }
    bool writeRaw(uint64_t va, const void* src, size_t size) { return driver_.write(va, src, size); }

    template <typename T>
    bool read(uint64_t va, T& out) {
        static_assert(std::is_trivially_copyable_v<T>);
        return driver_.read(va, &out, sizeof(T));
    }

    template <typename T>
    T readOr(uint64_t va, T fallback = T{}) {
        T value{};
        return read(va, value) ? value : fallback;
    }

    template <typename T>
    bool write(uint64_t va, const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        return driver_.write(va, &value, sizeof(T));
    }

    // Follows a pointer chain: result = *(...*(*(base + offsets[0]) + offsets[1])...).
    // Every offset is dereferenced, so a trailing field offset belongs on the
    // read that follows, not in this list. Returns 0 when any hop fails.
    uint64_t chain(uint64_t base, std::initializer_list<uint64_t> offsets);

    // Il2CppString -> UTF-8. Empty on failure or null.
    std::string readIl2CppString(uint64_t stringObj);

    int32_t arrayLength(uint64_t arrayObj);
    uint64_t arrayData(uint64_t arrayObj); // address of element 0
    uint64_t listItems(uint64_t listObj);  // backing Il2CppArray*
    int32_t listSize(uint64_t listObj);

    // AOB scan across a module. Pattern bytes are hex, "??" is a wildcard,
    // e.g. "48 8B 05 ?? ?? ?? ??". Unreadable pages are skipped.
    std::vector<uint64_t> scan(const drv::ModuleInfo& module, const std::string& pattern,
                               size_t maxHits = 16);

    // Must not exceed the driver's largest single transfer.
    void setScanChunkSize(size_t bytes) { scanChunk_ = bytes; }

    static std::vector<int16_t> parsePattern(const std::string& pattern); // -1 = wildcard

private:
    drv::Driver& driver_;
    size_t scanChunk_ = 0x10000;
};

} // namespace jcc::mem
