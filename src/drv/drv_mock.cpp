#include "drv/drv_api.h"

#include <windows.h>

#include <string>

namespace jcc::drv {
namespace {

std::wstring selfBaseNameW() {
    wchar_t buf[1024] = {0};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= _countof(buf)) return L"";
    std::wstring full(buf, n);
    const size_t pos = full.find_last_of(L"\\/");
    return pos == std::wstring::npos ? full : full.substr(pos + 1);
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

class MockDriver final : public Driver {
public:
    bool open() override { open_ = true; return true; }
    void close() override { open_ = false; pid_ = 0; }
    bool isOpen() const override { return open_; }

    uint32_t findProcess(const wchar_t* imageName) override {
        if (!imageName || !*imageName) return GetCurrentProcessId();
        const std::wstring selfName = selfBaseNameW();
        return (!selfName.empty() && _wcsicmp(selfName.c_str(), imageName) == 0) ? GetCurrentProcessId() : 0;
    }
    bool attach(uint32_t pid) override {
        if (pid != GetCurrentProcessId()) return false;
        pid_ = pid;
        return true;
    }
    uint32_t pid() const override { return pid_; }
    std::vector<ProcessEntry> listProcesses() override {
        ProcessEntry self;
        self.pid = GetCurrentProcessId();
        self.imageName = wideToUtf8(selfBaseNameW());
        if (self.imageName.empty()) self.imageName = "mock_process.exe";
        return {self};
    }

    bool moduleBase(const wchar_t* moduleName, ModuleInfo& out) override {
        HMODULE h = GetModuleHandleW(moduleName);
        if (!h) return false;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
            reinterpret_cast<const uint8_t*>(h) + dos->e_lfanew);
        out.base = reinterpret_cast<uint64_t>(h);
        out.size = nt->OptionalHeader.SizeOfImage;
        return true;
    }

    // The helpers must handle unmapped pages the way a kernel driver does:
    // report failure instead of faulting. A raw memcpy would crash on null.
    bool read(uint64_t va, void* dst, size_t size) override {
        if (!dst || !size) return false;
        return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(va), dst, size, nullptr) != FALSE;
    }

    bool write(uint64_t va, const void* src, size_t size) override {
        if (!src || !size) return false;
        return WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<LPVOID>(va), src, size, nullptr) != FALSE;
    }

private:
    bool open_ = false;
    uint32_t pid_ = 0;
};

} // namespace

std::unique_ptr<Driver> createMockDriver() { return std::make_unique<MockDriver>(); }

} // namespace jcc::drv
