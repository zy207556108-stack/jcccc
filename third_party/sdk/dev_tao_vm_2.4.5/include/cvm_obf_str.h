#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace cvm_obf
{
    template <typename CharT, std::size_t N, std::uint32_t Seed>
    struct ObfString
    {
        CharT Data[N];

        static constexpr std::uint32_t KeyAt(std::size_t i) noexcept
        {
            std::uint32_t x = Seed ^ static_cast<std::uint32_t>(i * 0x9E3779B9u + 0x7F4A7C15u);
            x ^= x >> 16;
            x *= 0x85EBCA6Bu;
            x ^= x >> 13;
            x *= 0xC2B2AE35u;
            x ^= x >> 16;
            return x;
        }

        constexpr ObfString(const CharT(&str)[N]) noexcept : Data{}
        {
            constexpr std::uint32_t kMask = (sizeof(CharT) == 1) ? 0xFFu : 0xFFFFu;
            for (std::size_t i = 0; i < N; ++i)
            {
                Data[i] = static_cast<CharT>(static_cast<std::uint32_t>(str[i]) ^ (KeyAt(i) & kMask));
            }
        }

        __declspec(noinline) std::basic_string<CharT> Decode() const
        {
            constexpr std::uint32_t kMask = (sizeof(CharT) == 1) ? 0xFFu : 0xFFFFu;
            constexpr std::size_t kLen = (N > 1) ? (N - 1) : 0;
            std::basic_string<CharT> out;
            out.resize(kLen);
            for (std::size_t i = 0; i < kLen; ++i)
            {
                volatile std::uint32_t k = KeyAt(i);
                out[i] = static_cast<CharT>(static_cast<std::uint32_t>(Data[i]) ^ (k & kMask));
            }
            return out;
        }
    };
} // namespace cvm_obf

#define CVM_OBF_A(s) ([]() -> std::string { \
    static constexpr ::cvm_obf::ObfString<char, sizeof(s), (static_cast<std::uint32_t>(__COUNTER__ + 1) * 2654435761u) ^ (static_cast<std::uint32_t>(sizeof(s)) * 0x85EBCA6Bu) ^ 0xA511E9B3u> kObf(s); \
    return kObf.Decode(); \
}())

#define CVM_OBF_W(s) ([]() -> std::wstring { \
    static constexpr ::cvm_obf::ObfString<wchar_t, sizeof(s) / sizeof(wchar_t), (static_cast<std::uint32_t>(__COUNTER__ + 1) * 2654435761u) ^ (static_cast<std::uint32_t>(sizeof(s)) * 0xC2B2AE35u) ^ 0x517CC1B7u> kObf(s); \
    return kObf.Decode(); \
}())
