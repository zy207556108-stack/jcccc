// Read-only typed access and IL2CPP value helpers over drv::IReadBackend.
// Write helpers and full-module AOB scanning are intentionally NOT part of the production read layer.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>

#include "drv/read_backend.h"

namespace jcc::mem {

inline constexpr uint64_t kIl2CppStringLength   = 0x10; // int32, UTF-16 code units
inline constexpr uint64_t kIl2CppStringChars    = 0x14; // UTF-16LE
inline constexpr uint64_t kIl2CppArrayMaxLength = 0x18; // uint64 (uintptr_t) on x64
inline constexpr uint64_t kIl2CppArrayVector    = 0x20;
inline constexpr uint64_t kIl2CppListItems      = 0x10; // default; prefer live FieldInfo for closed generics
inline constexpr uint64_t kIl2CppListSize       = 0x18;

class Mem {
public:
    explicit Mem(drv::IReadBackend& backend) : backend_(backend) {}

    drv::IReadBackend& backend() { return backend_; }

    bool readRaw(uint64_t va, void* dst, size_t size) { return backend_.read(va, dst, size); }

    template <typename T>
    bool read(uint64_t va, T& out) {
        static_assert(std::is_trivially_copyable_v<T>);
        return backend_.read(va, &out, sizeof(T));
    }

    template <typename T>
    std::optional<T> tryRead(uint64_t va) {
        T v{};
        if (!read(va, v)) return std::nullopt;
        return v;
    }

    // Optional decorative fields ONLY. Never use for gold, level, shop slots or list lengths.
    template <typename T>
    T readOr(uint64_t va, T fallback = T{}) {
        T v{};
        return read(va, v) ? v : fallback;
    }

    // Pointer chain: returns true and sets out when every hop dereferences cleanly.
    bool chain(uint64_t base, std::initializer_list<uint64_t> offsets, uint64_t& out);
    std::optional<uint64_t> chain(uint64_t base, std::initializer_list<uint64_t> offsets);

    // Il2CppString -> UTF-8 (strict UTF-16 decode incl. surrogate pairs). Empty string is a valid success.
    bool readIl2CppString(uint64_t stringObj, std::string& outUtf8, uint32_t maxChars = 4096);
    std::string readIl2CppString(uint64_t stringObj); // convenience: empty on failure OR empty string

    bool arrayLength(uint64_t arrayObj, uint64_t& outLength);
    uint64_t arrayData(uint64_t arrayObj) const noexcept { return arrayObj ? arrayObj + kIl2CppArrayVector : 0; }
    bool listItems(uint64_t listObj, uint64_t& outItems);
    bool listSize(uint64_t listObj, int32_t& outSize);

private:
    drv::IReadBackend& backend_;
};

} // namespace jcc::mem
