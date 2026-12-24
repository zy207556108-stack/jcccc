// Read-only probe built on IReadBackend (jcc_core_read, no SDK link).
// Default backend is the resident host client (createHostClientReadBackend).
// Direct SDK research belongs in jcc_drv_host; --mock runs local self-process checks.

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "drv/read_backend.h"

namespace {

using jcc::drv::IReadBackend;
using jcc::drv::ProcessInfoEntry;
using jcc::drv::ProcessIdentity;
using jcc::drv::ReadModuleInfo;
using jcc::drv::ScatterEntry;

std::wstring selfBaseNameW() {
    wchar_t buf[1024] = {0};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(_countof(buf)));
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

bool peImageInfo(HMODULE h, uint64_t& base, uint64_t& size, uint32_t& stamp) {
    if (!h) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos->e_lfanew <= 0 || dos->e_lfanew > 0x100000) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        reinterpret_cast<const uint8_t*>(h) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    base = reinterpret_cast<uint64_t>(h);
    size = nt->OptionalHeader.SizeOfImage;
    stamp = nt->FileHeader.TimeDateStamp;
    return base != 0 && size != 0;
}

bool isReadableProtect(DWORD protect) noexcept {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    switch (protect & 0xFF) {
        case PAGE_READONLY:
        case PAGE_READWRITE:
        case PAGE_EXECUTE_READ:
        case PAGE_EXECUTE_READWRITE:
        case PAGE_WRITECOPY:
        case PAGE_EXECUTE_WRITECOPY:
            return true;
        default:
            return false;
    }
}

class SelfReadBackend final : public IReadBackend {
public:
    bool open() override { open_ = true; lastError_.clear(); return true; }
    void close() override { open_ = false; attachedPid_ = 0; }
    bool isOpen() const override { return open_; }

    uint32_t findProcess(const wchar_t* imageName) override {
        if (!imageName || !*imageName) return GetCurrentProcessId();
        const std::wstring selfName = selfBaseNameW();
        return (!selfName.empty() && _wcsicmp(selfName.c_str(), imageName) == 0) ? GetCurrentProcessId() : 0;
    }

    std::vector<ProcessInfoEntry> listProcesses() override {
        ProcessInfoEntry e;
        e.pid = GetCurrentProcessId();
        e.parentPid = 0;
        e.imageName = wideToUtf8(selfBaseNameW());
        return {e};
    }

    bool attach(uint32_t pid, uint64_t expectedStartTime = 0) override {
        if (!open_) { lastError_ = "backend not open"; return false; }
        if (pid != GetCurrentProcessId()) {
            lastError_ = "mock backend only supports current process";
            return false;
        }
        if (expectedStartTime != 0) {
            uint64_t live = 0;
            if (!jcc::drv::queryProcessStartTimeFileTime(pid, live) || live != expectedStartTime) {
                lastError_ = "process start time mismatch";
                return false;
            }
        }
        attachedPid_ = pid;
        lastError_.clear();
        return true;
    }

    uint32_t attachedPid() const override { return attachedPid_; }

    bool processIdentity(ProcessIdentity& out) override {
        if (!open_ || attachedPid_ == 0) {
            lastError_ = "not attached";
            return false;
        }
        out = {};
        out.pid = attachedPid_;
        uint64_t b = 0, s = 0;
        uint32_t ts = 0;
        if (peImageInfo(GetModuleHandleW(nullptr), b, s, ts)) {
            out.mainModuleBase = b;
            out.mainModuleSize = s;
        }
        ReadModuleInfo ga{};
        if (moduleBase(L"GameAssembly.dll", ga)) {
            out.gameAssemblyBase = ga.base;
            out.gameAssemblySize = ga.size;
        }
        return true;
    }

    bool moduleBase(const wchar_t* moduleName, ReadModuleInfo& out) override {
        if (!open_) { lastError_ = "backend not open"; return false; }
        HMODULE h = moduleName ? GetModuleHandleW(moduleName) : GetModuleHandleW(nullptr);
        if (!h) {
            lastError_ = "module not loaded";
            return false;
        }
        uint64_t b = 0, s = 0;
        uint32_t ts = 0;
        if (!peImageInfo(h, b, s, ts)) {
            lastError_ = "module PE header invalid";
            return false;
        }
        out.base = b;
        out.size = s;
        out.timeDateStamp = ts;
        lastError_.clear();
        return true;
    }

    bool read(uint64_t va, void* dst, size_t size) override {
        if (size == 0) return true;
        if (!open_ || !dst || va > UINT64_MAX - size) {
            lastError_ = "invalid read range";
            return false;
        }
        const uint64_t end = va + size;
        uint64_t cur = va;
        while (cur < end) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
                lastError_ = "VirtualQuery failed";
                return false;
            }
            if (mbi.State != MEM_COMMIT || !isReadableProtect(mbi.Protect)) {
                lastError_ = "page not committed or not readable";
                return false;
            }
            const uint64_t regionBase = reinterpret_cast<uint64_t>(mbi.BaseAddress);
            if (mbi.RegionSize == 0 || regionBase > cur || mbi.RegionSize > UINT64_MAX - regionBase) {
                lastError_ = "invalid memory region bounds";
                return false;
            }
            const uint64_t regionEnd = regionBase + mbi.RegionSize;
            if (regionEnd <= cur) {
                lastError_ = "empty memory region step";
                return false;
            }
            cur = std::min(end, regionEnd);
        }

        size_t done = 0;
        while (done < size) {
            const uint64_t pageOff = (va + done) & 0xFFFULL;
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(0x1000ULL - pageOff));
            std::memcpy(static_cast<uint8_t*>(dst) + done,
                        reinterpret_cast<const void*>(va + done), chunk);
            done += chunk;
        }
        lastError_.clear();
        return true;
    }

    bool readScatter(std::vector<ScatterEntry>& entries) override {
        if (!open_) {
            lastError_ = "backend not open";
            for (auto& e : entries) e.ok = false;
            return false;
        }
        for (auto& e : entries) {
            e.ok = (e.size == 0) ? true : (e.dst && read(e.va, e.dst, e.size));
        }
        return true;
    }

    std::string lastError() const override { return lastError_; }

private:
    bool open_ = false;
    uint32_t attachedPid_ = 0;
    std::string lastError_;
};

void printUsage() {
    std::printf(
        "usage: jcc_probe [--backend host] [--mock] [--list] [--name IMAGE] [--pid PID]\n"
        "                 [--modules] [--read VA SIZE] [--help]\n"
        "  default backend is the resident host client; --mock reads this process only.\n"
        "  driver keys are never accepted on argv (use JCC_DRIVER_KEY or driver_key.txt).\n");
}

bool parseU64Strict(const std::wstring& s, uint64_t& out) {
    if (s.empty()) return false;
    const wchar_t c0 = s[0];
    if (c0 == L'-' || c0 == L'+' || c0 == L' ' || c0 == L'\t') return false;
    int base = 10;
    if (s.size() >= 2 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
        if (s.size() == 2) return false;
        base = 16;
    }
    errno = 0;
    wchar_t* end = nullptr;
    const unsigned long long v = std::wcstoull(s.c_str(), &end, base);
    if (errno == ERANGE || end == s.c_str() || !end || *end != L'\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

void printProcesses(IReadBackend& backend) {
    const auto procs = backend.listProcesses();
    for (const auto& p : procs) {
        std::printf("[INFO] process pid=%u parent=%u name=%s\n",
                    p.pid, p.parentPid, p.imageName.c_str());
    }
    if (procs.empty()) std::printf("[INFO] no processes listed\n");
}

bool checkModulePeHeader(IReadBackend& backend, uint64_t base) {
    uint8_t dos[64] = {0};
    if (!backend.read(base, dos, sizeof(dos))) return false;
    if (dos[0] != 'M' || dos[1] != 'Z') return false;
    uint32_t peOff = 0;
    std::memcpy(&peOff, dos + 0x3C, 4);
    if (peOff == 0 || peOff > 0x100000) return false;
    uint8_t sig[4] = {0};
    if (!backend.read(base + peOff, sig, sizeof(sig))) return false;
    return sig[0] == 'P' && sig[1] == 'E' && sig[2] == 0 && sig[3] == 0;
}

void printModules(IReadBackend& backend, bool& failed) {
    struct ModReq { const wchar_t* name; const char* label; };
    const ModReq reqs[] = {
        {nullptr, "<main>"},
        {L"GameAssembly.dll", "GameAssembly.dll"},
        {L"UnityPlayer.dll", "UnityPlayer.dll"},
        {L"ntdll.dll", "ntdll.dll"},
    };
    for (const auto& r : reqs) {
        ReadModuleInfo mi{};
        if (!backend.moduleBase(r.name, mi) || mi.base == 0) {
            const std::string err = backend.lastError();
            if (err.find("PE header") != std::string::npos || err.find("pe header") != std::string::npos) {
                std::printf("[FAIL] module PE header invalid: %s (%s)\n", r.label, err.c_str());
                failed = true;
            } else {
                std::printf("[INFO] module not loaded: %s\n", r.label);
            }
            continue;
        }
        if (!checkModulePeHeader(backend, mi.base)) {
            std::printf("[FAIL] module PE header read failed: %s base=0x%llX\n",
                        r.label, static_cast<unsigned long long>(mi.base));
            failed = true;
            continue;
        }
        std::printf("[ OK ] module %s base=0x%llX size=0x%llX timestamp=0x%08lX\n",
                    r.label, static_cast<unsigned long long>(mi.base),
                    static_cast<unsigned long long>(mi.size),
                    static_cast<unsigned long>(mi.timeDateStamp));
    }
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    bool mock = false;
    bool list = false;
    bool modules = false;
    bool hasName = false;
    bool hasPid = false;
    std::wstring imageName;
    uint32_t pid = 0;
    std::vector<std::pair<uint64_t, uint64_t>> reads;

    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--key") {
            std::fprintf(stderr, "[FAIL] --key on command line is disallowed (visible in process command-line logs). Use JCC_DRIVER_KEY environment variable or key file instead.\n");
            return 2;
        }
        if (a == L"--help" || a == L"-h") {
            printUsage();
            return 0;
        }
        if (a == L"--mock") {
            mock = true;
        } else if (a == L"--backend") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "--backend requires a value\n");
                printUsage();
                return 2;
            }
            const std::wstring val = argv[++i];
            if (val != L"host") {
                std::fprintf(stderr, "--backend only supports 'host' (or use --mock)\n");
                return 2;
            }
            mock = false;
        } else if (a == L"--list") {
            list = true;
        } else if (a == L"--name") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "--name requires an image name\n");
                return 2;
            }
            imageName = argv[++i];
            hasName = true;
        } else if (a == L"--pid") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "--pid requires a value\n");
                return 2;
            }
            uint64_t v = 0;
            if (!parseU64Strict(argv[++i], v) || v == 0 || v > 0xFFFFFFFFULL) {
                std::fprintf(stderr, "invalid --pid value\n");
                return 2;
            }
            pid = static_cast<uint32_t>(v);
            hasPid = true;
        } else if (a == L"--modules") {
            modules = true;
        } else if (a == L"--read") {
            if (i + 2 >= argc) {
                std::fprintf(stderr, "--read requires VA and SIZE\n");
                return 2;
            }
            uint64_t va = 0, sz = 0;
            if (!parseU64Strict(argv[++i], va) || !parseU64Strict(argv[++i], sz) ||
                sz == 0 || sz > 64ULL * 1024ULL * 1024ULL) {
                std::fprintf(stderr, "invalid --read VA or SIZE\n");
                return 2;
            }
            reads.emplace_back(va, sz);
        } else {
            std::fprintf(stderr, "unknown argument; use --help for usage\n");
            printUsage();
            return 2;
        }
    }

    std::unique_ptr<IReadBackend> backend = mock
        ? std::unique_ptr<IReadBackend>(std::make_unique<SelfReadBackend>())
        : jcc::drv::createHostClientReadBackend();
    if (!backend) {
        std::printf("[FAIL] failed to create read backend\n");
        return 1;
    }
    if (!backend->open()) {
        std::printf("[FAIL] backend open failed: %s\n", backend->lastError().c_str());
        backend->close();
        return 1;
    }

    bool failed = false;
    const bool bareNoAction = !list && !modules && reads.empty() && !hasName && !hasPid;
    const bool listOnly = list && !modules && reads.empty() && !hasName && !hasPid;
    if (list || bareNoAction) printProcesses(*backend);
    if (bareNoAction || listOnly) {
        backend->close();
        return failed ? 1 : 0;
    }

    uint32_t targetPid = 0;
    if (mock) {
        if (hasName) {
            targetPid = backend->findProcess(imageName.c_str());
            if (targetPid == 0) {
                std::printf("[FAIL] process not found: %s\n", wideToUtf8(imageName).c_str());
                backend->close();
                return 1;
            }
        } else if (hasPid) {
            targetPid = pid;
        } else {
            targetPid = GetCurrentProcessId();
        }
    } else {
        if (hasPid) {
            targetPid = pid;
        } else if (hasName) {
            targetPid = backend->findProcess(imageName.c_str());
            if (targetPid == 0) {
                std::printf("[FAIL] process not found: %s\n", wideToUtf8(imageName).c_str());
                backend->close();
                return 1;
            }
        } else {
            targetPid = backend->findProcess(L"jkchess_hd.exe");
            if (targetPid == 0) {
                std::printf("[INFO] no process selected and jkchess_hd.exe not running\n");
                backend->close();
                return 1;
            }
        }
    }

    if (!backend->attach(targetPid, 0)) {
        std::printf("[FAIL] attach pid=%u failed: %s\n", targetPid, backend->lastError().c_str());
        backend->close();
        return 1;
    }
    std::printf("[INFO] attached pid=%u\n", targetPid);

    if (modules) printModules(*backend, failed);

    for (const auto& req : reads) {
        const size_t sz = static_cast<size_t>(req.second);
        std::vector<uint8_t> buf(sz, 0);
        if (!backend->read(req.first, buf.data(), sz)) {
            std::printf("[FAIL] read va=0x%llX size=%llu (%s)\n",
                        static_cast<unsigned long long>(req.first),
                        static_cast<unsigned long long>(req.second),
                        backend->lastError().c_str());
            failed = true;
            continue;
        }
        std::string hexOut;
        const size_t show = std::min<size_t>(sz, 64);
        hexOut.reserve(show * 3);
        static const char kHex[] = "0123456789ABCDEF";
        for (size_t i = 0; i < show; ++i) {
            if (i) hexOut.push_back(' ');
            hexOut.push_back(kHex[(buf[i] >> 4) & 0xF]);
            hexOut.push_back(kHex[buf[i] & 0xF]);
        }
        std::printf("[ OK ] read va=0x%llX size=%llu data=%s\n",
                    static_cast<unsigned long long>(req.first),
                    static_cast<unsigned long long>(req.second), hexOut.c_str());
    }

    backend->close();
    return failed ? 1 : 0;
}
