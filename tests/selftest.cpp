#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "mem/mem.h"
#include "mock_read_backend.h"

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what) {
    if (ok) {
        ++g_pass;
        std::printf("[PASS] %s\n", what);
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", what);
    }
}

template <typename T>
concept HasWrite = requires(T& m) { m.write(0ULL, 1); };

static_assert(!HasWrite<jcc::mem::Mem>, "Mem must be strictly read-only");

} // namespace

int main() {
    using jcc::mem::Mem;
    using jcc::test::MockReadBackend;

    MockReadBackend be;
    check(be.open(), "MockReadBackend open");
    check(be.attach(be.identity_.pid), "MockReadBackend attach");
    Mem m(be);

    const uint64_t base = 0x10000000ULL;
    be.putU32(base + 0x0, 0x11223344u);
    be.putU64(base + 0x8, 0x0102030405060708ULL);
    be.putI32(base + 0x20, -12345);

    uint32_t u32 = 0;
    check(m.read(base, u32) && u32 == 0x11223344u, "Mem.read u32 scalar");
    uint64_t u64 = 0;
    check(m.readRaw(base + 8, &u64, 8) && u64 == 0x0102030405060708ULL, "Mem.readRaw u64 bytes");
    check(m.tryRead<int32_t>(base + 0x20).value_or(0) == -12345, "Mem.tryRead mapped i32");
    check(!m.read(0x40000000ULL, u32), "Mem.read unmapped page returns false");
    check(!m.tryRead<uint32_t>(0x40000000ULL).has_value(), "Mem.tryRead unmapped returns nullopt");

    check(m.readOr<uint32_t>(base + 0x0, 0xDEADBEEFu) == 0x11223344u, "readOr returns live value when mapped");
    check(m.readOr<uint32_t>(0x40000000ULL, 0xDEADBEEFu) == 0xDEADBEEFu, "readOr returns fallback on unmapped");

    // Pointer chain: chain dereferences each offset; last field offset belongs to subsequent read.
    const uint64_t p1 = 0x11000000ULL;
    const uint64_t p2 = 0x12000000ULL;
    be.putU64(base + 0x10, p1);
    be.putU64(p1 + 0x20, p2);
    be.putU64(p2 + 0x30, 0xABCDEF0123456789ULL);

    uint64_t chained = 0;
    check(m.chain(base, {0x10, 0x20}, chained) && chained == p2, "chain 3-arg resolves two hops");
    check(m.read(chained + 0x30, u64) && u64 == 0xABCDEF0123456789ULL, "read after chain terminal offset");
    check(m.chain(base, {0x10}, chained) && chained == p1, "chain single hop");
    check(m.chain(base, {}, chained) && chained == base, "chain empty offsets yields base");
    auto optChain = m.chain(base, {0x10, 0x20});
    check(optChain.has_value() && *optChain == p2, "chain 2-arg optional success");
    chained = 0xFFFFFFFFFFFFFFFFULL;
    check(!m.chain(base, {0x10, 0x777700}, chained) && chained == 0, "chain failure zeroes out on hop 2");
    check(!m.chain(0x40000000ULL, {0x0}, chained) && chained == 0, "chain failure on unmapped base");
    check(!m.chain(base, {0x10, 0x777700}).has_value(), "chain 2-arg failure nullopt");

    // Il2CppString UTF-16 -> UTF-8
    const uint64_t strCn = 0x13000000ULL;
    be.putIl2CppString(strCn, std::wstring(L"亚索"));
    std::string s;
    check(m.readIl2CppString(strCn, s, 4096) && s == "\xE4\xBA\x9A\xE7\xB4\xA2",
          "readIl2CppString Chinese BMP UTF-8");
    check(m.readIl2CppString(strCn) == "\xE4\xBA\x9A\xE7\xB4\xA2", "readIl2CppString 1-arg convenience");

    const uint64_t strEmoji = 0x13001000ULL;
    std::wstring wEmoji;
    wEmoji.push_back(static_cast<wchar_t>(0x0041)); // 'A'
    wEmoji.push_back(static_cast<wchar_t>(0xD83D));
    wEmoji.push_back(static_cast<wchar_t>(0xDE00));
    wEmoji.push_back(static_cast<wchar_t>(0x4E2D)); // 中
    be.putIl2CppString(strEmoji, wEmoji);
    check(m.readIl2CppString(strEmoji, s, 16) && s == "A\xF0\x9F\x98\x80\xE4\xB8\xAD",
          "readIl2CppString surrogate pair U+1F600 to 4-byte UTF-8");

    const uint64_t strEmpty = 0x13002000ULL;
    be.putI32(strEmpty + 0x10, 0);
    s = "nonempty";
    check(m.readIl2CppString(strEmpty, s, 16) && s.empty(), "readIl2CppString length=0 is true with empty out");
    check(m.readIl2CppString(strEmpty).empty(), "readIl2CppString 1-arg empty string");

    s = "keep";
    check(!m.readIl2CppString(0, s, 16) && s.empty(), "readIl2CppString strObj=0 false and clears out");
    be.putI32(strEmpty + 0x10, -5);
    check(!m.readIl2CppString(strEmpty, s, 16) && s.empty(), "readIl2CppString negative length false");
    be.putI32(strEmpty + 0x10, 17);
    check(!m.readIl2CppString(strEmpty, s, 16) && s.empty(), "readIl2CppString length > maxChars false");

    const uint64_t strLoneHi = 0x13003000ULL;
    be.putI32(strLoneHi + 0x10, 1);
    be.putU16(strLoneHi + 0x14, 0xD83D);
    check(!m.readIl2CppString(strLoneHi, s, 16) && s.empty(), "readIl2CppString lone high surrogate false");
    check(m.readIl2CppString(strLoneHi).empty(), "readIl2CppString 1-arg lone surrogate returns empty");

    const uint64_t strLoneLo = 0x13004000ULL;
    be.putI32(strLoneLo + 0x10, 1);
    be.putU16(strLoneLo + 0x14, 0xDE00);
    check(!m.readIl2CppString(strLoneLo, s, 16) && s.empty(), "readIl2CppString lone low surrogate false");

    const uint64_t strBadPair = 0x13005000ULL;
    be.putI32(strBadPair + 0x10, 2);
    be.putU16(strBadPair + 0x14, 0xD83D);
    be.putU16(strBadPair + 0x16, 0x0041);
    check(!m.readIl2CppString(strBadPair, s, 16) && s.empty(), "readIl2CppString high surrogate + ASCII false");

    const uint64_t strTrunc = 0x13006000ULL;
    be.putI32(strTrunc + 0x10, 4);
    be.putU16(strTrunc + 0x14, 0x0041);
    be.putU16(strTrunc + 0x16, 0xD83D);
    be.putU16(strTrunc + 0x18, 0xDE00);
    be.putU16(strTrunc + 0x1A, 0xDC00); // A + valid pair + trailing lone low surrogate
    check(!m.readIl2CppString(strTrunc, s, 16) && s.empty(),
          "readIl2CppString valid pair followed by lone low surrogate fails atomically");

    // Length read failure must NOT be swallowed by readOr fallback.
    be.putIl2CppString(strCn, std::wstring(L"亚索"));
    be.addFailRange(strCn + 0x10, strCn + 0x14);
    s = "stale";
    check(!m.readIl2CppString(strCn, s, 16) && s.empty(), "readIl2CppString length read IO failure returns false");
    be.clearFailRanges();
    check(m.readIl2CppString(strCn, s, 16) && s == "\xE4\xBA\x9A\xE7\xB4\xA2",
          "readIl2CppString recovers after fail range cleared");

    // arrayLength is uint64 (8 bytes) at +0x18.
    const uint64_t arr = 0x14000000ULL;
    be.putU64(arr + 0x18, 16);
    uint64_t alen = 0;
    check(m.arrayLength(arr, alen) && alen == 16, "arrayLength normal u64 length");
    be.putU64(arr + 0x18, 0x0000000100000022ULL);
    check(m.arrayLength(arr, alen) && alen == 0x0000000100000022ULL, "arrayLength reads full 8-byte maxLength");
    check(m.arrayData(arr) == arr + 0x20 && m.arrayData(0) == 0, "arrayData offset +0x20 and null handling");
    alen = 99;
    check(!m.arrayLength(0, alen) && alen == 0, "arrayLength null obj false");
    check(!m.arrayLength(0x40000000ULL, alen) && alen == 0, "arrayLength unmapped obj false");

    const uint64_t list = 0x15000000ULL;
    be.putU64(list + 0x10, 0x0000007FF1234560ULL);
    be.putI32(list + 0x18, 7);
    uint64_t items = 0;
    int32_t lsize = 0;
    check(m.listItems(list, items) && items == 0x0000007FF1234560ULL, "listItems reads u64 at +0x10");
    check(m.listSize(list, lsize) && lsize == 7, "listSize reads i32 at +0x18");
    items = 123;
    lsize = 123;
    check(!m.listItems(0, items) && items == 0 && !m.listSize(0, lsize) && lsize == 0,
          "listItems/listSize null obj false and zero out");
    check(!m.listItems(0x40000000ULL, items) && items == 0 &&
              !m.listSize(0x40000000ULL, lsize) && lsize == 0,
          "listItems/listSize unmapped obj false and zero out");

    // MockReadBackend pure in-memory semantics (no real OS memory touched).
    check(!be.read(0x40000000ULL, &u32, 4), "Mock backend unmapped read false");
    const uint64_t pageEnd = 0x16000000ULL + 0xFF0ULL;
    be.mapPages(pageEnd, 16); // only maps page containing pageEnd; next page unmapped
    be.mapPages(0x16000000ULL, 0x1000);
    check(!be.isMapped(pageEnd + 16, 16), "Mock fixture next page is unmapped");
    uint8_t crossBuf[32]{};
    check(!be.read(pageEnd, crossBuf, 32), "Mock read crossing into unmapped page fails strictly");
    check(be.isMapped(pageEnd, 16) && !be.isMapped(pageEnd + 0x1000 - 16, 32),
          "Mock isMapped checks every covered page");

    be.addFailRange(base, base + 8);
    check(!be.read(base, &u64, 8) && be.read(base + 8, &u64, 8), "Mock addFailRange overlap semantics");
    std::vector<jcc::drv::ScatterEntry> se = {
        {base, &u64, 8, false},
        {base + 8, &u64, 8, false},
        {0x40000000ULL, &u64, 8, false},
    };
    check(be.readScatter(se) && !se[0].ok && se[1].ok && !se[2].ok,
          "Mock readScatter per-item ok flags without transport failure");
    be.clearFailRanges();

    be.open();
    be.close();
    check(!m.read(base, u32), "Mem.read fails after backend close");
    be.open();
    be.attach(be.identity_.pid);
    check(m.read(base, u32) && u32 == 0x11223344u, "Mem.read works again after reopen+attach");

    std::printf("selftest summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
