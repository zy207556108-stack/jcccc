// Kernel-driver backend on top of the DEV_TAO_VM SDK (cvm_sdk.h).
//
// Detection-relevant choices kept in this file:
//   * The API key is read from JCC_DRIVER_KEY (or JCC_DRIVER_KEY_FILE /
//     driver_key.txt), with an optional compile-time sdk_key.h fallback only
//     when JCC_WITH_INLINE_SDK_KEY is enabled. The key buffer is passed to
//     CvmSdkInitializeAndWipeKey and temporary copies are zeroed.
//   * The config leaves Reserved = 0, so the SDK does not unlink the driver
//     from PsLoadedModuleList (that triggers PatchGuard 0x109); the default
//     load-trace scrub still runs.
//   * Every call goes through the driver's registry channel -- no OpenProcess
//     handle, no ReadProcessMemory, no window enumeration on the target.
#include "drv/drv_api.h"

#if defined(JCC_WITH_INLINE_SDK_KEY) && __has_include("drv/sdk_key.h")
#include "drv/sdk_key.h"
#define JCC_HAS_INLINE_SDK_KEY 1
#else
#define JCC_HAS_INLINE_SDK_KEY 0
#endif
#ifndef JCC_DRIVER_KEY_ENV
#define JCC_DRIVER_KEY_ENV L"JCC_DRIVER_KEY"
#endif

namespace jcc::drv {
namespace {

class UnavailableDriver final : public Driver {
public:
    bool open() override { return false; }
    void close() override {}
    bool isOpen() const override { return false; }
    uint32_t findProcess(const wchar_t*) override { return 0; }
    bool attach(uint32_t) override { return false; }
    uint32_t pid() const override { return 0; }
    bool moduleBase(const wchar_t*, ModuleInfo&) override { return false; }
    bool read(uint64_t, void*, size_t) override { return false; }
    bool write(uint64_t, const void*, size_t) override { return false; }
    std::string lastError() const override { return "built without JCC_WITH_SDK"; }
};

} // namespace
} // namespace jcc::drv

#ifdef JCC_WITH_SDK

// SDK headers expect windows.h first and are not /W4-clean; scope the warning
// suppression to this translation unit only.
#pragma warning(push)
#pragma warning(disable : 4201 4324 4459 4702 4703 4996)
#include <windows.h>
#include "cvm_sdk.h"
#include "cvm_obf_str.h"
#pragma warning(pop)

#include <algorithm>
#include <cstring>
#include <vector>

namespace jcc::drv {
namespace {

std::string statusText(CVM_STATUS st) {
    const char* name = CvmStatusToString(st);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(st));
    return std::string(name ? name : "CVM") + " (" + buf + ")";
}

class SdkDriver final : public Driver {
public:
    ~SdkDriver() override { close(); }

    bool open() override {
        if (open_) return true;

        char keyBuf[160] = {0};
        std::string key;
        if (!loadKey(key)) {
            lastError_ = "no driver key: set JCC_DRIVER_KEY env or provide driver_key.txt (or JCC_DRIVER_KEY_FILE)";
            return false;
        }
        strncpy_s(keyBuf, sizeof(keyBuf), key.c_str(), _TRUNCATE);
        SecureZeroMemory(&key[0], key.size());
        key.clear();

        CVM_AUTH_INFO auth{};
        const CVM_STATUS st = CvmSdkInitializeAndWipeKey(&ctx_, keyBuf, &auth);
        SecureZeroMemory(keyBuf, sizeof(keyBuf));
        if (st != CVM_SUCCESS) {
            char err[1024] = {0};
            CvmSdkGetLastError(err, sizeof(err));
            lastError_ = "CvmSdkInitializeAndWipeKey failed: " + statusText(st) + " - " + err;
            return false;
        }
        auth_ = auth;
        open_ = true;
        return true;
    }

    void close() override {
        if (!open_) return;
        CvmSdkUnloadAndCleanup(&ctx_, nullptr);
        open_ = false;
        pid_ = 0;
    }

    bool isOpen() const override { return open_; }
    uint32_t pid() const override { return pid_; }
    std::string lastError() const override { return lastError_; }

    std::vector<ProcessEntry> listProcesses() override {
        std::vector<ProcessEntry> out;
        if (!open_) return out;
        std::vector<CVM_PROCESS_ENTRY> entries(1024);
        ULONG count = 0;
        const CVM_STATUS st = CvmProcEnumerate(&ctx_, entries.data(),
                                               static_cast<ULONG>(entries.size()), &count);
        if (st != CVM_SUCCESS) {
            lastError_ = "CvmProcEnumerate failed: " + statusText(st);
            return out;
        }
        if (count > entries.size()) count = static_cast<ULONG>(entries.size());
        out.reserve(count);
        for (ULONG i = 0; i < count; ++i) {
            const std::wstring wide = entryName(entries[i].ImageName);
            ProcessEntry e;
            e.pid = entries[i].ProcessId;
            e.imageName = wideToUtf8(wide);
            out.push_back(std::move(e));
        }
        return out;
    }

    uint32_t findProcess(const wchar_t* imageName) override {
        if (!open_ || !imageName || !*imageName) return 0;
        std::vector<CVM_PROCESS_ENTRY> entries(1024);
        ULONG count = 0;
        CVM_STATUS st = CvmProcEnumerate(&ctx_, entries.data(),
                                         static_cast<ULONG>(entries.size()), &count);
        if (st != CVM_SUCCESS) {
            lastError_ = "CvmProcEnumerate failed: " + statusText(st);
            return 0;
        }
        if (count > entries.size()) count = static_cast<ULONG>(entries.size());
        for (ULONG i = 0; i < count; ++i) {
            if (entries[i].ProcessId == 0 || entries[i].ProcessId == 4) continue;
            const std::wstring name = entryName(entries[i].ImageName);
            if (!name.empty() && _wcsicmp(name.c_str(), imageName) == 0) {
                return entries[i].ProcessId;
            }
        }
        return 0;
    }

    bool attach(uint32_t pid) override {
        if (!open_) return false;
        const CVM_STATUS st = CvmMemSetProcess(&ctx_, pid);
        if (st != CVM_SUCCESS) {
            lastError_ = "CvmMemSetProcess failed: " + statusText(st);
            return false;
        }
        pid_ = pid;
        return true;
    }

    bool moduleBase(const wchar_t* moduleName, ModuleInfo& out) override {
        if (!open_ || !pid_) return false;
        std::vector<CVM_MODULE_ENTRY> modules(512);
        ULONG count = 0;
        CVM_STATUS st = CvmModuleEnumerate(&ctx_, modules.data(),
                                           static_cast<ULONG>(modules.size()), &count);
        if (st != CVM_SUCCESS) {
            lastError_ = "CvmModuleEnumerate failed: " + statusText(st);
            return false;
        }
        if (count > modules.size()) count = static_cast<ULONG>(modules.size());
        for (ULONG i = 0; i < count; ++i) {
            const bool match = moduleName ? (_wcsicmp(modules[i].BaseDllName, moduleName) == 0)
                                          : (i == 0);
            if (!match) continue;
            out.base = modules[i].DllBase;
            out.size = modules[i].SizeOfImage;
            return out.base != 0;
        }
        lastError_ = "module not found";
        return false;
    }

    bool read(uint64_t va, void* dst, size_t size) override {
        if (!open_ || !dst || !size) return false;
        auto* out = static_cast<uint8_t*>(dst);
        size_t done = 0;
        while (done < size) {
            const size_t chunk = std::min<size_t>(size - done, 8u * 1024u * 1024u);
            const CVM_STATUS st = CvmMemReadVirtual(&ctx_, va + done, out + done,
                                                    static_cast<ULONG>(chunk));
            if (st != CVM_SUCCESS) {
                lastError_ = "CvmMemReadVirtual failed: " + statusText(st);
                return false;
            }
            done += chunk;
        }
        return true;
    }

    bool write(uint64_t va, const void* src, size_t size) override {
        if (!open_ || !src || !size) return false;
        const auto* in = static_cast<const uint8_t*>(src);
        size_t done = 0;
        while (done < size) {
            const size_t chunk = std::min<size_t>(size - done, 8u * 1024u * 1024u);
            const CVM_STATUS st = CvmMemWriteVirtual(&ctx_, va + done,
                                                     const_cast<uint8_t*>(in + done),
                                                     static_cast<ULONG>(chunk));
            if (st != CVM_SUCCESS) {
                lastError_ = "CvmMemWriteVirtual failed: " + statusText(st);
                return false;
            }
            done += chunk;
        }
        return true;
    }

    bool processDirectoryTable(uint64_t& cr3) override {
        if (!open_ || !pid_) return false;
        CVM_PROCESS_INFO info{};
        if (CvmProcGetInfo(&ctx_, &info) != CVM_SUCCESS || !info.Cr3) return false;
        cr3 = info.Cr3;
        return true;
    }

    bool readPhysical(uint64_t pa, void* dst, size_t size) override {
        if (!open_ || !dst || !size) return false;
        return CvmMemReadPhysical(&ctx_, pa, dst, static_cast<ULONG>(size)) == CVM_SUCCESS;
    }

    bool writePhysical(uint64_t pa, const void* src, size_t size) override {
        if (!open_ || !src || !size) return false;
        return CvmMemWritePhysical(&ctx_, pa, const_cast<void*>(src),
                                   static_cast<ULONG>(size)) == CVM_SUCCESS;
    }

private:
    static void wipeString(std::string& s) {
        if (!s.empty()) SecureZeroMemory(s.data(), s.size());
        s.clear();
        s.shrink_to_fit();
    }

    static bool loadKeyFromFile(const std::wstring& path, std::string& key) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        char buf[4096] = {0};
        DWORD got = 0;
        const BOOL ok = ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr);
        CloseHandle(h);
        if (!ok || got == 0) {
            SecureZeroMemory(buf, sizeof(buf));
            return false;
        }
        std::string content(buf, static_cast<size_t>(got));
        SecureZeroMemory(buf, sizeof(buf));
        const size_t first = content.find_first_not_of(" \t\r\n");
        size_t last = std::string::npos;
        if (first != std::string::npos) {
            const size_t end = content.find_first_of(" \t\r\n", first);
            last = (end == std::string::npos) ? content.size() : end;
        }
        if (first != std::string::npos) key = content.substr(first, last - first);
        wipeString(content);
        if (key.size() < 1 || key.size() > 128) {
            wipeString(key);
            return false;
        }
        return true;
    }

    static bool loadKey(std::string& key) {
        wchar_t envValue[512] = {0};
        const DWORD n = GetEnvironmentVariableW(JCC_DRIVER_KEY_ENV, envValue,
                                                static_cast<DWORD>(std::size(envValue)));
        if (n > 0 && n < std::size(envValue)) {
            const int needed = WideCharToMultiByte(CP_UTF8, 0, envValue, static_cast<int>(n),
                                                   nullptr, 0, nullptr, nullptr);
            if (needed > 0) {
                std::string candidate(static_cast<size_t>(needed), '\0');
                WideCharToMultiByte(CP_UTF8, 0, envValue, static_cast<int>(n),
                                    candidate.data(), needed, nullptr, nullptr);
                SecureZeroMemory(envValue, sizeof(envValue));
                SetEnvironmentVariableW(JCC_DRIVER_KEY_ENV, nullptr);
                if (candidate.size() <= 128) {
                    key = std::move(candidate);
                    wipeString(candidate);
                    return !key.empty();
                }
                wipeString(candidate);
            } else {
                SecureZeroMemory(envValue, sizeof(envValue));
                SetEnvironmentVariableW(JCC_DRIVER_KEY_ENV, nullptr);
            }
        } else {
            SecureZeroMemory(envValue, sizeof(envValue));
        }

        wchar_t fileEnv[1024] = {0};
        const DWORD fn = GetEnvironmentVariableW(L"JCC_DRIVER_KEY_FILE", fileEnv,
                                                 static_cast<DWORD>(std::size(fileEnv)));
        std::wstring keyFile;
        if (fn > 0 && fn < std::size(fileEnv)) keyFile.assign(fileEnv, fn);
        SecureZeroMemory(fileEnv, sizeof(fileEnv));
        if (keyFile.empty()) keyFile = L"driver_key.txt";
        const bool fileOk = loadKeyFromFile(keyFile, key);
        SecureZeroMemory(keyFile.data(), keyFile.size() * sizeof(wchar_t));
        keyFile.clear();
        if (fileOk) return true;

#if JCC_HAS_INLINE_SDK_KEY
        key = CVM_OBF_A(JCC_SAMPLE_DRIVER_KEY);
        if (!key.empty()) return true;
        wipeString(key);
#endif
        return false;
    }

    static std::string wideToUtf8(const std::wstring& wide) {
        if (wide.empty()) return {};
        const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1,
                                               nullptr, 0, nullptr, nullptr);
        if (needed <= 1) return {};
        std::string out(static_cast<size_t>(needed - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), needed, nullptr, nullptr);
        return out;
    }

    static std::wstring entryName(const CHAR* ansiName) {
        std::wstring wide;
        // ImageName is ANSI; try UTF-8 first, then the system code page.
        for (UINT cp : {CP_UTF8, CP_ACP}) {
            const int needed = MultiByteToWideChar(cp, 0, ansiName, -1, nullptr, 0);
            if (needed <= 1) continue;
            wide.resize(static_cast<size_t>(needed - 1));
            MultiByteToWideChar(cp, 0, ansiName, -1, wide.data(), needed);
            if (cp == CP_UTF8) {
                // If the round trip is lossless it was valid UTF-8.
                const int back = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1,
                                                     nullptr, 0, nullptr, nullptr);
                std::string utf8(static_cast<size_t>(back), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, utf8.data(), back,
                                    nullptr, nullptr);
                if (utf8 == ansiName) return wide;
            } else {
                return wide;
            }
        }
        return wide;
    }

    CVM_CONTEXT ctx_{};
    CVM_AUTH_INFO auth_{};
    bool open_ = false;
    uint32_t pid_ = 0;
    std::string lastError_;
};

} // namespace

std::unique_ptr<Driver> createSdkDriver() { return std::make_unique<SdkDriver>(); }

} // namespace jcc::drv

#else // !JCC_WITH_SDK

namespace jcc::drv {
std::unique_ptr<Driver> createSdkDriver() { return std::make_unique<UnavailableDriver>(); }
} // namespace jcc::drv

#endif // JCC_WITH_SDK
