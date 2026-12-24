#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// Fast outer XXTEA stage for GameAssembly PE resource 130.
// Usage: xxtea_decrypt <input> <output> <32-hex-chars-16-byte-key>
int main(int argc, char** argv) {
    if (argc != 4) { std::fprintf(stderr, "usage: xxtea_decrypt in out key_hex\n"); return 2; }
    std::vector<uint8_t> keyb(16, 0);
    const char* kh = argv[3];
    if (std::strlen(kh) != 32) return 2;
    for (int i = 0; i < 16; ++i) {
        unsigned v = 0;
        if (std::sscanf(kh + 2 * i, "%2x", &v) != 1) return 2;
        keyb[i] = static_cast<uint8_t>(v);
    }
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) return 3;
    std::fseek(f, 0, SEEK_END);
    long fsz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (fsz < 8) { std::fclose(f); return 4; }
    size_t sz = static_cast<size_t>(fsz);
    std::vector<uint8_t> bytes(sz);
    if (std::fread(bytes.data(), 1, sz, f) != sz) { std::fclose(f); return 4; }
    std::fclose(f);

    size_t n = (sz + 3) / 4;
    std::vector<uint32_t> v(n, 0);
    for (size_t i = 0; i < sz; ++i) v[i >> 2] |= (uint32_t(bytes[i]) << ((i & 3) * 8));
    uint32_t key[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) {
        key[i] = uint32_t(keyb[4 * i]) | (uint32_t(keyb[4 * i + 1]) << 8)
               | (uint32_t(keyb[4 * i + 2]) << 16) | (uint32_t(keyb[4 * i + 3]) << 24);
    }

    uint32_t edi = v[0];
    uint32_t ebp = static_cast<uint32_t>(n) - 1u;
    uint32_t eax = 0x34u;
    uint32_t ebx = 0xb54cda56u - (eax / static_cast<uint32_t>(n)) * 0x61c88647u;
    uint32_t guard = 0;
    if (ebp >= 1) {
        while (ebx != 0) {
            if (++guard > 64) return 5;
            uint32_t r15d = (ebx >> 2) & 3u;
            uint32_t esi = ebp;
            uint32_t ecx = 0, r9d = 0, edx = 0;
            while (esi != 0) {
                uint32_t r10d = esi - 1;
                uint32_t r8d = v[r10d];
                ecx = edi >> 3;
                r9d = (r8d << 4) ^ ecx;
                ecx = edi * 4u;
                edx = (r8d >> 5) ^ ecx;
                r9d += edx;
                ecx = (esi & 3u) ^ r15d;
                edx = key[ecx];
                ecx = ebx ^ edi;
                edx ^= r8d;
                edx += ecx;
                r9d ^= edx;
                v[esi] -= r9d;
                edi = v[esi];
                esi = r10d;
            }
            uint32_t r8d = v[ebp];
            ecx = edi >> 3;
            r9d = (r8d << 4) ^ ecx;
            edx = (r8d >> 5) ^ (edi * 4u);
            r9d += edx;
            ecx = r15d;
            edx = key[ecx];
            ecx = ebx ^ edi;
            edx ^= r8d;
            edx += ecx;
            r9d ^= edx;
            v[0] -= r9d;
            edi = v[0];
            ebx += 0x61c88647u;
        }
    }
    uint32_t outLen = v[n - 1];
    if (outLen < 4u * static_cast<uint32_t>(n) - 7u || outLen > 4u * static_cast<uint32_t>(n) - 4u) {
        std::fprintf(stderr, "bad outLen %u\n", outLen);
        return 6;
    }
    std::vector<uint8_t> out(outLen);
    for (size_t i = 0; i < outLen; ++i) out[i] = static_cast<uint8_t>(v[i >> 2] >> ((i & 3) * 8));
    FILE* fo = std::fopen(argv[2], "wb");
    if (!fo) return 7;
    bool ok = std::fwrite(out.data(), 1, outLen, fo) == outLen;
    std::fclose(fo);
    return ok ? 0 : 8;
}
