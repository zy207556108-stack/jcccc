// Exercises the memory layer against the mock driver. No game or kernel driver
// is involved; the IL2CPP layouts under test are the ones Mem assumes.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "drv/drv_api.h"
#include "mem/mem.h"

using namespace jcc;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

// Same headers the helpers in mem.h assume.
struct FakeString { uint64_t klass, monitor; int32_t length; wchar_t chars[64]; };
struct FakeArray  { uint64_t klass, monitor, bounds; int64_t maxLength; uint32_t data[16]; };
struct FakeList   { uint64_t klass, monitor; FakeArray* items; int32_t size, version; };
struct FakeNode   { uint64_t klass, monitor; FakeNode* next; int32_t value; };

template <typename T>
uint64_t at(const T& object) { return reinterpret_cast<uint64_t>(&object); }

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0); // a crash must not swallow the progress so far

    auto driver = drv::createMockDriver();
    check(driver->open(), "driver open");
    check(driver->attach(driver->findProcess(L"jcc_selftest.exe")), "attach");

    drv::ModuleInfo self{};
    check(driver->moduleBase(nullptr, self) && self.base != 0 && self.size != 0, "module base");

    mem::Mem m(*driver);

    uint32_t scalar = 0xDEADBEEF;
    uint32_t readBack = 0;
    check(m.read(at(scalar), readBack) && readBack == 0xDEADBEEF, "read scalar");
    const uint32_t replacement = 0x1234;
    check(m.write(at(scalar), replacement) && scalar == 0x1234, "write scalar");

    FakeNode tail{1, 2, nullptr, 42};
    FakeNode head{1, 2, &tail, 7};
    check(m.chain(at(head), {0x10, 0x18}) == 42, "pointer chain");
    check(m.chain(at(head), {0x10, 0x10, 0x18}) == 0, "pointer chain stops at null");

    FakeString text{};
    text.length = 2;
    wcscpy_s(text.chars, L"\x4E9A\x7D22");
    check(m.readIl2CppString(at(text)) == "\xE4\xBA\x9A\xE7\xB4\xA2", "il2cpp string");

    FakeArray array{};
    array.maxLength = 5;
    for (int i = 0; i < 5; ++i) array.data[i] = static_cast<uint32_t>(i * 10);
    check(m.arrayLength(at(array)) == 5, "array length");
    check(m.readOr<uint32_t>(m.arrayData(at(array))) == 0, "array first element");
    check(m.readOr<uint32_t>(m.arrayData(at(array)) + 3 * sizeof(uint32_t)) == 30, "array element 3");

    FakeList list{};
    list.items = &array;
    list.size = 5;
    check(m.listSize(at(list)) == 5, "list size");
    check(m.listItems(at(list)) == at(array), "list items");

    static uint8_t haystack[4096];
    std::memset(haystack, 0x90, sizeof(haystack));
    const uint8_t signature[] = {0x48, 0x8B, 0x05, 0x11, 0x22, 0x33, 0x44};
    std::memcpy(haystack + 256, signature, sizeof(signature));
    const drv::ModuleInfo region{at(haystack), sizeof(haystack)};

    auto hits = m.scan(region, "48 8B 05 ?? ?? ?? ??");
    check(hits.size() == 1 && hits[0] == at(haystack) + 256, "aob scan");
    check(m.scan(region, "DE AD BE EF").empty(), "aob scan miss");

    // A signature starting exactly on a chunk boundary must not be lost between chunks.
    m.setScanChunkSize(256);
    hits = m.scan(region, "48 8B 05 ?? ?? ?? ??");
    check(hits.size() == 1 && hits[0] == at(haystack) + 256, "aob scan across chunk boundary");

    std::printf("%s (%d failed)\n", failures == 0 ? "ALL PASS" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
