#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "drv/read_backend.h"

namespace jcc::drv {
namespace {

constexpr size_t kMaxWireItemSize = 65536;           // host rscatter per-item hard limit (1..65536)
constexpr size_t kMaxBatchWireItems = 50000;         // well below host 200000 limit
constexpr uint64_t kMaxBatchWireBytes = 32ULL * 1024ULL * 1024ULL;
constexpr size_t kMaxReadApiBytes = 64ULL * 1024ULL * 1024ULL; // single read() guard against abuse/overflow
constexpr size_t kMaxRspBytes = 16ULL * 1024ULL * 1024ULL;
const wchar_t* const kHostWakeEventName = L"Local\\JccDrvHostInboxEvent";

std::atomic<uint64_t> g_stemSeq{0};

std::string makeStem() {
    const uint64_t ticks = static_cast<uint64_t>(GetTickCount64());
    const unsigned long pidPart = static_cast<unsigned long>(GetCurrentProcessId() % 100000UL);
    const uint64_t seq = g_stemSeq.fetch_add(1, std::memory_order_relaxed) % 1000000ULL;
    const uint64_t thHash = static_cast<uint64_t>(
        std::hash<std::thread::id>{}(std::this_thread::get_id())) & 0xFFFFULL;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%020llu_%05lu_%06llu_%04llx",
                  static_cast<unsigned long long>(ticks), pidPart,
                  static_cast<unsigned long long>(seq),
                  static_cast<unsigned long long>(thHash));
    return std::string(buf);
}

std::wstring widenAscii(const std::string& s) {
    std::wstring out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    return out;
}

std::wstring toWideUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
        if (n <= 0) return widenAscii(s);
        std::wstring out(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
        return out;
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::string toForwardSlashUtf8(std::wstring path) {
    for (wchar_t& ch : path) {
        if (ch == L'\\') ch = L'/';
    }
    std::string u8 = wideToUtf8(path);
    while (!u8.empty() && u8.back() == '/') u8.pop_back();
    return u8;
}

bool writeLocalFile(const std::wstring& path, const void* data, size_t size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char* p = static_cast<const char*>(data);
    size_t off = 0;
    bool ok = true;
    while (off < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - off, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(h, p + off, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        off += static_cast<size_t>(written);
    }
    CloseHandle(h);
    return ok;
}

void sleepPreciseMs(uint32_t ms) {
    if (ms == 0) return;
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    static HANDLE s_hiResTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (s_hiResTimer != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL;
        if (SetWaitableTimer(s_hiResTimer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(s_hiResTimer, ms + 100);
            return;
        }
    }
    Sleep(ms);
}

bool readLocalFileShared(const std::wstring& path, std::string& out, size_t maxBytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out.clear();
    char buf[8192];
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        out.append(buf, static_cast<size_t>(got));
        if (out.size() > maxBytes) {
            ok = false;
            break;
        }
    }
    CloseHandle(h);
    return ok;
}

bool isCompleteRsp(const std::string& s) {
    if (s.size() < 2) return false;
    const bool prefixOk = (s.rfind("OK", 0) == 0 || s.rfind("ERR", 0) == 0);
    return prefixOk && s.back() == '\n';
}

std::string firstLineHead(const std::string& s, size_t maxLen = 300) {
    const size_t end = s.find_first_of("\r\n");
    std::string line = (end == std::string::npos) ? s : s.substr(0, end);
    if (line.size() > maxLen) line.resize(maxLen);
    return line;
}

// First occurrence of each key wins so trailing free-text fields (e.g. lastDetail=...) cannot
// clobber real fields parsed from earlier lines.
std::map<std::string, std::string> parseKvTokens(const std::string& text) {
    std::map<std::string, std::string> kv;
    std::istringstream iss(text);
    std::string tok;
    while (iss >> tok) {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        kv.emplace(tok.substr(0, eq), tok.substr(eq + 1));
    }
    return kv;
}

bool parseU64(const std::string& s, uint64_t& out) {
    if (s.empty() || s[0] == '-') return false;
    char* end = nullptr;
    const int base = (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 0 : 10;
    errno = 0;
    const unsigned long long v = std::strtoull(s.c_str(), &end, base);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

bool kvU64(const std::map<std::string, std::string>& kv, const char* key, uint64_t& out) {
    const auto it = kv.find(key);
    if (it == kv.end()) return false;
    return parseU64(it->second, out);
}

uint64_t kvU64Or(const std::map<std::string, std::string>& kv, const char* key,
                 const char* fallbackKey, uint64_t defVal = 0) {
    uint64_t v = defVal;
    if (kvU64(kv, key, v)) return v;
    if (fallbackKey && kvU64(kv, fallbackKey, v)) return v;
    return defVal;
}

bool kvBool(const std::map<std::string, std::string>& kv, const char* key, bool& out, bool& found) {
    uint64_t v = 0;
    found = kvU64(kv, key, v);
    out = (v != 0);
    return found;
}

uint64_t loadU64(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t loadU32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint16_t loadU16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

class HostClientReadBackend final : public IReadBackend {
public:
    explicit HostClientReadBackend(const HostClientBackendConfig& cfg) : cfg_(cfg) {
        baseDir_ = cfg_.hostBaseDir.empty() ? L"D:\\jcc\\build\\drv_host" : cfg_.hostBaseDir;
        while (!baseDir_.empty() && (baseDir_.back() == L'\\' || baseDir_.back() == L'/')) {
            baseDir_.pop_back();
        }
        inboxDir_ = baseDir_ + L"\\inbox";
        workDir_ = baseDir_ + L"\\work";
        workDirSlashUtf8_ = toForwardSlashUtf8(workDir_);
    }

    ~HostClientReadBackend() override { close(); }

    bool open() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return openLocked();
    }

    void close() override {
        std::lock_guard<std::mutex> lock(mutex_);
        closeLocked();
    }

    bool isOpen() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return open_;
    }

    uint32_t findProcess(const wchar_t* imageName) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!open_ || imageName == nullptr || imageName[0] == L'\0') return 0;
        const auto procs = listProcessesLocked();
        uint32_t best = 0;
        for (const auto& p : procs) {
            if (p.pid == 0) continue;
            const std::wstring wname = toWideUtf8(p.imageName);
            if (!wname.empty() && _wcsicmp(wname.c_str(), imageName) == 0) {
                // Multiple processes can share an image name; pick the smallest pid deterministically.
                if (best == 0 || p.pid < best) best = p.pid;
            }
        }
        return best;
    }

    std::vector<ProcessInfoEntry> listProcesses() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return listProcessesLocked();
    }

    bool attach(uint32_t pid, uint64_t expectedStartTime = 0) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return attachLocked(pid, expectedStartTime);
    }

    uint32_t attachedPid() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return attachedPid_;
    }

    bool processIdentity(ProcessIdentity& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return processIdentityLocked(out);
    }

    bool moduleBase(const wchar_t* moduleName, ReadModuleInfo& out) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return moduleBaseLocked(moduleName, out);
    }

    bool read(uint64_t va, void* dst, size_t size) override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++ioStats_.readCalls;
        return readMemoryLocked(va, dst, size);
    }

    bool readScatter(std::vector<ScatterEntry>& entries) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return scatterImplLocked(entries);
    }

    LeaseStatus leaseStatus() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return leaseStatusLocked();
    }

    BackendIoStats ioStats() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return ioStats_;
    }

    std::string lastError() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        return lastError_;
    }

private:
    // NOTE: every *Locked helper below is called ONLY with mutex_ already held. Never call public
    // methods from inside these helpers (mutex_ is a non-recursive std::mutex).

    bool openLocked() {
        if (wakeEvent_) {
            CloseHandle(wakeEvent_);
            wakeEvent_ = nullptr;
        }
        open_ = false;
        inlineHexSupported_ = false;

        const uint32_t shortTimeout = std::max<uint32_t>(1u, std::min<uint32_t>(cfg_.defaultTimeoutMs, 5000u));
        std::string rsp;
        const bool sent = sendCommandLocked("status", shortTimeout, rsp);
        bool drvInit = false, connected = false, memReady = false;
        if (sent && rsp.rfind("OK", 0) == 0) {
            const auto kv = parseKvTokens(rsp);
            bool f1 = false, f2 = false, f3 = false;
            kvBool(kv, "driverInitialized", drvInit, f1);
            kvBool(kv, "Connected", connected, f2);
            kvBool(kv, "MemReady", memReady, f3);
            if (f1 && f2 && f3 && drvInit && connected && memReady) {
                open_ = true;
                uint64_t ihex = 0;
                inlineHexSupported_ = (kvU64(kv, "rscatterHex", ihex) && ihex == 1);
                wakeEvent_ = OpenEventW(EVENT_MODIFY_STATE, FALSE, kHostWakeEventName);
                lastError_.clear();
                return true;
            }
        }

        std::string detail = sent ? firstLineHead(rsp, 200) : lastError_;
        clearAttachLocked();
        open_ = false;
        lastError_ = "resident jcc_drv_host not ready or not responding at " + wideToUtf8(baseDir_) +
                     " (" + detail + "); run `python tools/start_driver_host.py`";
        return false;
    }

    void closeLocked() {
        if (wakeEvent_) {
            CloseHandle(wakeEvent_);
            wakeEvent_ = nullptr;
        }
        open_ = false;
        inlineHexSupported_ = false;
        clearAttachLocked();
        // Intentionally sends NO command to the resident host (never disconnect/unload/init/exit).
    }

    void clearAttachLocked() {
        attached_ = false;
        attachedPid_ = 0;
        cr3_ = 0;
        peb_ = 0;
        mainBase_ = 0;
        mainSize_ = 0;
        gaBase_ = 0;
        gaSize_ = 0;
        pinnedStartTime_ = 0;
        lastStartTimeCheckMs_ = 0;
    }

    // Atomic command enqueue (.tmp -> .cmd), optional event wake, poll for complete .rsp and clean it.
    // On timeout .cmd is left untouched for the host and the stem is never reused.
    bool sendCommandLocked(const std::string& cmdLine, uint32_t timeoutMs, std::string& rspOut,
                           const std::string& stemIn = std::string()) {
        rspOut.clear();
        const std::string stem = stemIn.empty() ? makeStem() : stemIn;
        const std::wstring wstem = widenAscii(stem);

        CreateDirectoryW(inboxDir_.c_str(), nullptr);
        CreateDirectoryW(workDir_.c_str(), nullptr);

        const std::wstring tmpPath = inboxDir_ + L"\\" + wstem + L".tmp";
        const std::wstring cmdPath = inboxDir_ + L"\\" + wstem + L".cmd";
        const std::wstring rspPath = workDir_ + L"\\" + wstem + L".rsp";
        const std::wstring progPath = workDir_ + L"\\" + wstem + L".progress";

        DeleteFileW(rspPath.c_str());
        if (!writeLocalFile(tmpPath, cmdLine.data(), cmdLine.size())) {
            const DWORD err = GetLastError();
            DeleteFileW(tmpPath.c_str());
            lastError_ = "failed to write tmp command file err=" + std::to_string(err);
            return false;
        }
        if (!MoveFileExW(tmpPath.c_str(), cmdPath.c_str(), 0)) {
            const DWORD err = GetLastError();
            DeleteFileW(tmpPath.c_str());
            lastError_ = "failed to atomically move .tmp to .cmd err=" + std::to_string(err);
            return false;
        }

        if (wakeEvent_ != nullptr) SetEvent(wakeEvent_);

        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(rspPath.c_str(), GetFileExInfoStandard, &fad)) {
                std::string first;
                if (readLocalFileShared(rspPath, first, kMaxRspBytes) && isCompleteRsp(first)) {
                    // New host publishes .rsp via atomic rename after .bin/.ok are complete, so first is
                    // already authoritative. Keep one immediate no-sleep re-read for legacy host compat.
                    std::string second;
                    if (readLocalFileShared(rspPath, second, kMaxRspBytes) &&
                        isCompleteRsp(second) && second == first) {
                        DeleteFileW(rspPath.c_str());
                        DeleteFileW(progPath.c_str());
                        rspOut = std::move(second);
                        return true;
                    }
                }
            }
            const auto now = std::chrono::steady_clock::now();
            const uint64_t elapsedMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count());
            if (elapsedMs >= static_cast<uint64_t>(timeoutMs)) {
                // Never delete .cmd here: the host may still be executing it. Orphan late .rsp files
                // can never collide with future requests because stems are never reused.
                DeleteFileW(rspPath.c_str());
                DeleteFileW(progPath.c_str());
                std::string head = cmdLine.substr(0, 80);
                for (char& c : head) {
                    if (c == '\r' || c == '\n') c = ' ';
                }
                lastError_ = "timeout after " + std::to_string(elapsedMs) +
                             "ms waiting for host rsp (cmd head=" + head + ")";
                return false;
            }
            if (elapsedMs < 15) {
                SwitchToThread();
            } else {
                sleepPreciseMs(1);
            }
        }
    }

    std::vector<ProcessInfoEntry> listProcessesLocked() {
        std::vector<ProcessInfoEntry> out;
        if (!open_) {
            lastError_ = "listProcesses: backend not open";
            return out;
        }
        std::string rsp;
        if (!sendCommandLocked("procs all", std::max<uint32_t>(1u, cfg_.defaultTimeoutMs), rsp)) {
            return out;
        }
        if (rsp.rfind("OK", 0) != 0) {
            lastError_ = "procs all failed: " + firstLineHead(rsp);
            return out;
        }
        lastError_.clear();
        std::istringstream iss(rsp);
        std::string line;
        bool firstLine = true;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (firstLine) {
                firstLine = false;
                continue;
            }
            if (line.empty()) continue;
            std::istringstream ls(line);
            uint64_t pid = 0;
            std::string name, tok;
            if (!(ls >> pid >> name)) continue;
            uint64_t ppid = 0;
            while (ls >> tok) {
                if (tok.rfind("parent=", 0) == 0) {
                    parseU64(tok.substr(7), ppid);
                }
            }
            if (pid > 0xFFFFFFFFULL || ppid > 0xFFFFFFFFULL) continue;
            out.push_back(ProcessInfoEntry{static_cast<uint32_t>(pid), static_cast<uint32_t>(ppid), name});
        }
        return out;
    }

    bool parsePinfoResponse(const std::string& rsp, uint32_t& outPid, uint64_t& outCr3, uint64_t& outPeb,
                            uint64_t& outMainBase, uint64_t& outMainSize, uint64_t& outGaBase,
                            uint64_t& outGaSize) const {
        if (rsp.rfind("OK", 0) != 0) return false;
        const auto kv = parseKvTokens(rsp);
        uint64_t pid64 = 0, cr3 = 0;
        if (!kvU64(kv, "pid", pid64) || pid64 > 0xFFFFFFFFULL) return false;
        if (!kvU64(kv, "cr3", cr3) || cr3 == 0) return false;
        outPid = static_cast<uint32_t>(pid64);
        outCr3 = cr3;
        outPeb = kvU64Or(kv, "peb", nullptr, 0);
        outMainBase = kvU64Or(kv, "mainBase", nullptr, 0);
        outMainSize = kvU64Or(kv, "mainSize", nullptr, 0);
        outGaBase = kvU64Or(kv, "gaBase", nullptr, 0);
        outGaSize = kvU64Or(kv, "gaSize", nullptr, 0);
        return true;
    }

    bool attachLocked(uint32_t pid, uint64_t expectedStartTime) {
        clearAttachLocked();
        if (!open_) {
            lastError_ = "attach failed: backend not open";
            return false;
        }
        if (pid == 0) {
            lastError_ = "attach failed: pid must be non-zero";
            return false;
        }

        uint64_t st = 0;
        const bool stOk = queryProcessStartTimeFileTime(pid, st) && st != 0;
        uint64_t pinnedStart = 0;
        if (stOk) {
            if (expectedStartTime != 0 && st != expectedStartTime) {
                lastError_ = "attach failed: PID StartTime mismatch for pid " + std::to_string(pid) +
                             " (live=" + std::to_string(st) + " expected=" +
                             std::to_string(expectedStartTime) + "; PID reuse protection)";
                return false; // Fail before sending pinfo.
            }
            pinnedStart = (expectedStartTime != 0) ? expectedStartTime : st;
        } else if (expectedStartTime != 0) {
            lastError_ = "attach failed: cannot query live process StartTime to verify expectedStartTime for pid " +
                         std::to_string(pid);
            return false; // Fail-closed when caller pinned expectedStartTime.
        }

        std::string rsp;
        const std::string cmd = "pinfo " + std::to_string(pid);
        if (!sendCommandLocked(cmd, std::max<uint32_t>(1u, cfg_.defaultTimeoutMs), rsp)) {
            return false;
        }
        uint32_t respPid = 0;
        uint64_t cr3 = 0, peb = 0, mainBase = 0, mainSize = 0, gaBase = 0, gaSize = 0;
        if (!parsePinfoResponse(rsp, respPid, cr3, peb, mainBase, mainSize, gaBase, gaSize) ||
            respPid != pid || cr3 == 0) {
            std::string err = "attach pinfo failed for pid " + std::to_string(pid) + ": " + firstLineHead(rsp);
            if (rsp.find("unknown") != std::string::npos) {
                err += " (宿主版本过旧不支持 pinfo/rscatter，请重启常驻宿主)";
            }
            lastError_ = err;
            clearAttachLocked();
            return false;
        }

        attachedPid_ = pid;
        cr3_ = cr3;
        peb_ = peb;
        mainBase_ = mainBase;
        mainSize_ = mainSize;
        gaBase_ = gaBase;
        gaSize_ = gaSize;
        pinnedStartTime_ = pinnedStart;
        lastStartTimeCheckMs_ = static_cast<uint64_t>(GetTickCount64());
        attached_ = true;
        lastError_.clear();
        return true;
    }

    bool processIdentityLocked(ProcessIdentity& out) {
        out = ProcessIdentity{};
        if (!attached_ || attachedPid_ == 0) {
            lastError_ = "processIdentity: not attached";
            return false;
        }

        const uint64_t nowMs = static_cast<uint64_t>(GetTickCount64());
        if (pinnedStartTime_ == 0 || lastStartTimeCheckMs_ == 0 || nowMs < lastStartTimeCheckMs_ ||
            nowMs - lastStartTimeCheckMs_ >= 1000) {
            uint64_t stNow = 0;
            const bool stOk = queryProcessStartTimeFileTime(attachedPid_, stNow);
            if (pinnedStartTime_ != 0) {
                if (!stOk || stNow == 0 || stNow != pinnedStartTime_) {
                    lastError_ = "process start time changed or process exited (PID reuse / restart detected)";
                    return false;
                }
            } else if (stOk && stNow != 0) {
                pinnedStartTime_ = stNow;
            }
            lastStartTimeCheckMs_ = nowMs;
        }

        const std::string cmd = "pinfo " + std::to_string(attachedPid_);
        std::string rsp;
        if (!sendCommandLocked(cmd, std::max<uint32_t>(1u, cfg_.defaultTimeoutMs), rsp)) {
            return false;
        }
        uint32_t respPid = 0;
        uint64_t cr3 = 0, peb = 0, mainBase = 0, mainSize = 0, gaBase = 0, gaSize = 0;
        if (!parsePinfoResponse(rsp, respPid, cr3, peb, mainBase, mainSize, gaBase, gaSize) ||
            respPid != attachedPid_ || cr3 == 0) {
            lastError_ = "processIdentity pinfo failed (target exited or identity lost): " + firstLineHead(rsp);
            return false;
        }

        if (cr3 != cr3_) {
            // Fail-closed on CR3 change: refresh cached CR3 to the live value, but return false for
            // THIS call so upper layers (GameReader) treat identity as stale, trigger rebind and bump
            // processEpoch, and never keep reading new page tables under a stale binding assumption.
            cr3_ = cr3;
            peb_ = peb;
            mainBase_ = mainBase;
            mainSize_ = mainSize;
            gaBase_ = gaBase;
            gaSize_ = gaSize;
            lastError_ = "process CR3 changed (identity stale; rebind required)";
            return false;
        }

        peb_ = peb;
        mainBase_ = mainBase;
        mainSize_ = mainSize;
        gaBase_ = gaBase;
        gaSize_ = gaSize;

        out.pid = attachedPid_;
        out.startTimeFileTime = pinnedStartTime_;
        out.cr3 = cr3_;
        out.peb = peb_;
        out.mainModuleBase = mainBase_;
        out.mainModuleSize = mainSize_;
        out.gameAssemblyBase = gaBase_;
        out.gameAssemblySize = gaSize_;
        lastError_.clear();
        return true;
    }

    LeaseStatus leaseStatusLocked() {
        LeaseStatus ls{};
        std::string rsp;
        const uint32_t shortTimeout = std::max<uint32_t>(1u, std::min<uint32_t>(cfg_.defaultTimeoutMs, 5000u));
        if (!sendCommandLocked("status", shortTimeout, rsp)) {
            return LeaseStatus{}; // lastError_ already set by sendCommandLocked
        }
        if (rsp.rfind("OK", 0) != 0) {
            lastError_ = "leaseStatus status command failed: " + firstLineHead(rsp);
            return LeaseStatus{};
        }
        const auto kv = parseKvTokens(rsp);
        bool foundDrvInit = false;
        ls.driverInitialized = false;
        ls.connected = false;
        ls.memReady = false;
        kvBool(kv, "driverInitialized", ls.driverInitialized, foundDrvInit);
        bool dummyFound = false;
        kvBool(kv, "Connected", ls.connected, dummyFound);
        kvBool(kv, "MemReady", ls.memReady, dummyFound);

        ls.queried = foundDrvInit;
        ls.authState = static_cast<uint32_t>(kvU64Or(kv, "auth.State", "State", 0));
        ls.remainingSeconds = kvU64Or(kv, "auth.RemainingSeconds", "RemainingSeconds", 0);
        ls.balancePoints = kvU64Or(kv, "auth.BalancePoints", "BalancePoints", 0);
        ls.deducted = kvU64Or(kv, "auth.Deducted", "Deducted", 0);
        ls.expiresAtUnix = kvU64Or(kv, "auth.ExpiresAtUnix", "ExpiresAtUnix", 0);
        if (!ls.queried) {
            lastError_ = "status response missing driverInitialized field";
            return LeaseStatus{};
        }
        lastError_.clear();
        return ls;
    }

    // I/O stats convention:
    // - readCalls counts public read() API calls only (success or failure).
    // - scatterCalls / itemsRequested / bytesRequested / itemsOk / bytesOk are tallied uniformly at
    //   the wire rscatter layer (read() goes through the same wire path, so read() never re-adds
    //   bytesRequested). itemsOk/bytesOk count only wire items whose ok byte == 1 and data copied.
    struct WireItem {
        size_t parentIdx = 0;
        size_t dstOffset = 0;
        uint64_t va = 0;
        size_t size = 0;
    };

    bool readMemoryLocked(uint64_t va, void* dst, size_t size) {
        if (size == 0) return true;
        if (dst == nullptr) {
            lastError_ = "read: dst is null";
            return false;
        }
        if (size > kMaxReadApiBytes) {
            lastError_ = "read: size exceeds 64MB single-call limit";
            return false;
        }
        if (size > static_cast<size_t>(-1) - va || va + size < va) {
            lastError_ = "read: va + size address overflow";
            return false;
        }

        std::vector<ScatterEntry> subs;
        subs.reserve((size + kMaxWireItemSize - 1) / kMaxWireItemSize);
        auto* dstBytes = static_cast<uint8_t*>(dst);
        size_t off = 0;
        while (off < size) {
            const size_t chunk = std::min<size_t>(kMaxWireItemSize, size - off);
            subs.push_back(ScatterEntry{va + off, dstBytes + off, chunk, false});
            off += chunk;
        }
        const bool transportOk = scatterImplLocked(subs);
        if (!transportOk) return false; // caller must NOT use dst on false (partial pieces possible)
        for (const auto& s : subs) {
            if (!s.ok) {
                lastError_ = "read: one or more sub-ranges failed to read";
                return false;
            }
        }
        return true;
    }

    void deleteRscatterArtifactsLocked(const std::wstring& pairsW, const std::wstring& binW,
                                       const std::wstring& okW, const std::wstring& rspW,
                                       const std::wstring& progW) {
        DeleteFileW(pairsW.c_str());
        DeleteFileW(binW.c_str());
        DeleteFileW(okW.c_str());
        DeleteFileW(rspW.c_str());
        DeleteFileW(progW.c_str());
    }

    bool scatterImplLocked(std::vector<ScatterEntry>& entries) {
        for (auto& e : entries) e.ok = false;
        if (entries.empty()) return true;
        if (!attached_ || attachedPid_ == 0 || cr3_ == 0) {
            lastError_ = "readScatter: backend not attached";
            return false;
        }

        std::vector<WireItem> wireItems;
        std::vector<std::vector<uint32_t>> parentSubs(entries.size());
        std::vector<uint8_t> subOk;
        uint64_t totalWireBytes = 0;

        for (size_t i = 0; i < entries.size(); ++i) {
            auto& e = entries[i];
            if (e.size == 0) {
                e.ok = true; // trivial success, never sent on wire
                continue;
            }
            if (e.dst == nullptr) continue; // stays ok=false, skipped on wire
            if (e.size > static_cast<size_t>(-1) - e.va || e.va + e.size < e.va) continue; // overflow -> ok=false
            size_t off = 0;
            while (off < e.size) {
                const size_t subSize = std::min<size_t>(kMaxWireItemSize, e.size - off);
                const uint32_t subIdx = static_cast<uint32_t>(wireItems.size());
                wireItems.push_back(WireItem{i, off, e.va + off, subSize});
                parentSubs[i].push_back(subIdx);
                subOk.push_back(0);
                totalWireBytes += static_cast<uint64_t>(subSize);
                off += subSize;
            }
        }

        if (wireItems.empty()) return true; // only trivial/skipped items existed

        auto backfillParentOk = [&]() {
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].size == 0) {
                    entries[i].ok = true;
                    continue;
                }
                const auto& subs = parentSubs[i];
                if (subs.empty()) {
                    entries[i].ok = false;
                    continue;
                }
                bool allOk = true;
                for (uint32_t s : subs) {
                    if (!subOk[s]) {
                        allOk = false;
                        break;
                    }
                }
                entries[i].ok = allOk;
            }
        };

        constexpr size_t kInlineMaxItemBytes = 8192;   // per-item inline cap (hex <= 16KB)
        constexpr size_t kInlineMaxItems = 1024;       // max wire items per rscatter_hex command
        constexpr uint64_t kInlineMaxBytes = 32768;    // max raw bytes per rscatter_hex command (hex <= 64KB)

        bool allInlineSized = inlineHexSupported_;
        if (allInlineSized) {
            for (const auto& w : wireItems) {
                if (w.size > kInlineMaxItemBytes) {
                    allInlineSized = false;
                    break;
                }
            }
        }

        if (allInlineSized) {
            auto hexNibble = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };

            size_t iBegin = 0;
            bool fallbackToFile = false;
            while (iBegin < wireItems.size()) {
                size_t iEnd = iBegin;
                uint64_t ibytes = 0;
                while (iEnd < wireItems.size()) {
                    const uint64_t sz = static_cast<uint64_t>(wireItems[iEnd].size);
                    if (iEnd > iBegin &&
                        ((iEnd - iBegin) >= kInlineMaxItems || ibytes + sz > kInlineMaxBytes)) {
                        break;
                    }
                    ibytes += sz;
                    ++iEnd;
                }

                char cr3Hex[32];
                std::snprintf(cr3Hex, sizeof(cr3Hex), "0x%llX", static_cast<unsigned long long>(cr3_));
                std::string cmd = "rscatter_hex " + std::to_string(attachedPid_) + " " + cr3Hex;
                cmd.reserve(cmd.size() + (iEnd - iBegin) * 24 + 8);
                for (size_t k = iBegin; k < iEnd; ++k) {
                    cmd.push_back(' ');
                    cmd += std::to_string(wireItems[k].va);
                    cmd.push_back(' ');
                    cmd += std::to_string(wireItems[k].size);
                }

                const uint32_t timeoutMs = (ibytes > cfg_.largeRequestBytes ||
                                            totalWireBytes > cfg_.largeRequestBytes)
                                               ? cfg_.largeTimeoutMs
                                               : cfg_.defaultTimeoutMs;

                ++ioStats_.scatterCalls;
                ioStats_.itemsRequested += static_cast<uint64_t>(iEnd - iBegin);
                ioStats_.bytesRequested += ibytes;

                std::string rsp;
                if (!sendCommandLocked(cmd, std::max<uint32_t>(1u, timeoutMs), rsp)) {
                    return false;
                }
                if (rsp.rfind("OK rscatter_hex", 0) != 0) {
                    if (rsp.find("unknown") != std::string::npos) {
                        inlineHexSupported_ = false;
                        std::fill(subOk.begin(), subOk.end(), uint8_t{0});
                        fallbackToFile = true;
                        break;
                    }
                    lastError_ = "rscatter_hex failed: " + firstLineHead(rsp);
                    return false;
                }

                const auto kv = parseKvTokens(rsp);
                uint64_t n = 0, bytes = 0, respCr3 = 0;
                if (!kvU64(kv, "n", n) || !kvU64(kv, "bytes", bytes) ||
                    n != static_cast<uint64_t>(iEnd - iBegin) || bytes != ibytes) {
                    lastError_ = "rscatter_hex response n/bytes mismatch: " + firstLineHead(rsp);
                    return false;
                }

                const size_t nl1 = rsp.find('\n');
                const size_t nl2 = (nl1 == std::string::npos) ? std::string::npos : rsp.find('\n', nl1 + 1);
                if (nl1 == std::string::npos || nl2 == std::string::npos) {
                    lastError_ = "rscatter_hex response missing ok/hex lines";
                    return false;
                }
                std::string okLine = rsp.substr(nl1 + 1, nl2 - nl1 - 1);
                if (!okLine.empty() && okLine.back() == '\r') okLine.pop_back();
                if (okLine.size() != static_cast<size_t>(n)) {
                    lastError_ = "rscatter_hex ok-line length mismatch";
                    return false;
                }

                size_t hexBegin = nl2 + 1;
                size_t hexEnd = rsp.size();
                while (hexEnd > hexBegin && (rsp[hexEnd - 1] == '\n' || rsp[hexEnd - 1] == '\r')) --hexEnd;
                if (hexEnd - hexBegin != static_cast<size_t>(bytes) * 2) {
                    lastError_ = "rscatter_hex hex-body length mismatch";
                    return false;
                }

                std::string binData;
                binData.resize(static_cast<size_t>(bytes));
                for (size_t j = 0; j < binData.size(); ++j) {
                    const int hi = hexNibble(rsp[hexBegin + j * 2]);
                    const int lo = hexNibble(rsp[hexBegin + j * 2 + 1]);
                    if (hi < 0 || lo < 0) {
                        lastError_ = "rscatter_hex invalid hex digit in body";
                        return false;
                    }
                    binData[j] = static_cast<char>((hi << 4) | lo);
                }

                size_t pos = 0;
                uint64_t okFlagCount = 0;
                for (size_t k = iBegin; k < iEnd; ++k) {
                    const size_t subSize = wireItems[k].size;
                    const size_t j = k - iBegin;
                    const bool itemOk = (okLine[j] == '1');
                    if (itemOk) ++okFlagCount;
                    if (itemOk && pos + subSize <= binData.size()) {
                        auto* dstPtr = static_cast<uint8_t*>(entries[wireItems[k].parentIdx].dst) +
                                       wireItems[k].dstOffset;
                        std::memcpy(dstPtr, binData.data() + pos, subSize);
                        subOk[k] = 1;
                        ioStats_.bytesOk += static_cast<uint64_t>(subSize);
                    }
                    pos += subSize;
                }
                ioStats_.itemsOk += okFlagCount;

                if (kvU64(kv, "cr3", respCr3) && respCr3 != 0 && respCr3 != cr3_) {
                    cr3_ = respCr3;
                }

                iBegin = iEnd;
            }

            if (!fallbackToFile) {
                backfillParentOk();
                lastError_.clear();
                return true;
            }
        }

        size_t bBegin = 0;
        while (bBegin < wireItems.size()) {
            size_t bEnd = bBegin;
            uint64_t batchBytes = 0;
            while (bEnd < wireItems.size()) {
                const uint64_t sz = static_cast<uint64_t>(wireItems[bEnd].size);
                if (bEnd > bBegin &&
                    ((bEnd - bBegin) >= kMaxBatchWireItems || batchBytes + sz > kMaxBatchWireBytes)) {
                    break;
                }
                batchBytes += sz;
                ++bEnd;
            }

            const std::string stem = makeStem();
            const std::wstring wstem = widenAscii(stem);
            const std::wstring pairsW = workDir_ + L"\\" + wstem + L".pairs";
            const std::wstring binW = workDir_ + L"\\" + wstem + L".bin";
            const std::wstring okW = workDir_ + L"\\" + wstem + L".ok";
            const std::wstring rspW = workDir_ + L"\\" + wstem + L".rsp";
            const std::wstring progW = workDir_ + L"\\" + wstem + L".progress";
            const std::string baseSlash = workDirSlashUtf8_ + "/" + stem;

            std::string pairsText;
            pairsText.reserve((bEnd - bBegin) * 24);
            for (size_t k = bBegin; k < bEnd; ++k) {
                pairsText += std::to_string(wireItems[k].va);
                pairsText.push_back(' ');
                pairsText += std::to_string(wireItems[k].size);
                pairsText.push_back('\n');
            }

            if (!writeLocalFile(pairsW, pairsText.data(), pairsText.size())) {
                const DWORD err = GetLastError();
                lastError_ = "rscatter: failed to write pairs file err=" + std::to_string(err);
                deleteRscatterArtifactsLocked(pairsW, binW, okW, rspW, progW);
                return false;
            }

            char cr3Hex[32];
            std::snprintf(cr3Hex, sizeof(cr3Hex), "0x%llX", static_cast<unsigned long long>(cr3_));
            const std::string cmd = "rscatter " + std::to_string(attachedPid_) + " " + cr3Hex +
                                    " \"" + baseSlash + ".pairs\" \"" + baseSlash +
                                    ".bin\" \"" + baseSlash + ".ok\"";

            const uint32_t timeoutMs = (batchBytes > cfg_.largeRequestBytes ||
                                        totalWireBytes > cfg_.largeRequestBytes)
                                           ? cfg_.largeTimeoutMs
                                           : cfg_.defaultTimeoutMs;

            ++ioStats_.scatterCalls;
            ioStats_.itemsRequested += static_cast<uint64_t>(bEnd - bBegin);
            ioStats_.bytesRequested += batchBytes;

            std::string rsp;
            const bool sent = sendCommandLocked(cmd, std::max<uint32_t>(1u, timeoutMs), rsp, stem);
            if (!sent) {
                deleteRscatterArtifactsLocked(pairsW, binW, okW, rspW, progW);
                return false; // transport timeout/failure: lastError_ already set, entry.ok left false
            }

            if (rsp.rfind("OK rscatter", 0) != 0) {
                lastError_ = "rscatter failed: " + firstLineHead(rsp);
                if (rsp.find("unknown") != std::string::npos) {
                    lastError_ += "; 宿主版本过旧不支持 pinfo/rscatter，请重启常驻宿主";
                }
                deleteRscatterArtifactsLocked(pairsW, binW, okW, rspW, progW);
                return false;
            }

            const auto kv = parseKvTokens(rsp);
            uint64_t n = 0, bytes = 0, respCr3 = 0;
            if (!kvU64(kv, "n", n) || !kvU64(kv, "bytes", bytes) ||
                n != static_cast<uint64_t>(bEnd - bBegin) || bytes != batchBytes) {
                lastError_ = "rscatter response n/bytes mismatch: " + firstLineHead(rsp);
                deleteRscatterArtifactsLocked(pairsW, binW, okW, rspW, progW);
                return false;
            }

            std::string binData, okData;
            if (!readLocalFileShared(binW, binData, static_cast<size_t>(bytes) + 1) ||
                !readLocalFileShared(okW, okData, static_cast<size_t>(n) + 1) ||
                binData.size() != static_cast<size_t>(bytes) ||
                okData.size() != static_cast<size_t>(n)) {
                lastError_ = "rscatter output files missing or size mismatch (bin/ok)";
                deleteRscatterArtifactsLocked(pairsW, binW, okW, rspW, progW);
                return false;
            }

            size_t pos = 0; // fixed stride per item, reset for every batch blob
            uint64_t okCountBatch = 0;
            uint64_t okFlagCount = 0;
            for (size_t k = bBegin; k < bEnd; ++k) {
                const size_t subSize = wireItems[k].size;
                const size_t j = k - bBegin;
                const bool itemOk = (static_cast<uint8_t>(okData[j]) == 1);
                if (itemOk) ++okFlagCount;
                if (itemOk && pos + subSize <= binData.size()) {
                    auto* dstPtr = static_cast<uint8_t*>(entries[wireItems[k].parentIdx].dst) +
                                   wireItems[k].dstOffset;
                    std::memcpy(dstPtr, binData.data() + pos, subSize);
                    subOk[k] = 1;
                    ++okCountBatch;
                    ioStats_.bytesOk += static_cast<uint64_t>(subSize);
                }
                pos += subSize; // ALWAYS advance by subSize even when ok==0 (fixed-size blob slots)
            }
            ioStats_.itemsOk += okFlagCount;

            if (kvU64(kv, "cr3", respCr3) && respCr3 != 0 && respCr3 != cr3_) {
                cr3_ = respCr3; // keep cached pin in sync with host-reported cr3
            }

            deleteRscatterArtifactsLocked(pairsW, binW, okW, rspW, progW);
            bBegin = bEnd;
        }

        // All batches completed transport-successfully: backfill parent entry.ok strictly.
        // A parent item is ok=true iff every wire piece of it succeeded.
        backfillParentOk();
        lastError_.clear();
        return true;
    }

    uint32_t readPeTimestampLocked(uint64_t base) {
        if (!isUserVa(base)) return 0;
        uint32_t eLfanew = 0;
        if (!readMemoryLocked(base + 0x3C, &eLfanew, sizeof(eLfanew))) return 0;
        if (eLfanew == 0 || eLfanew >= 0x1000u) return 0;
        uint32_t tds = 0;
        if (!readMemoryLocked(base + eLfanew + 8ULL, &tds, sizeof(tds))) return 0;
        return tds;
    }

    bool moduleBaseLocked(const wchar_t* moduleName, ReadModuleInfo& out) {
        out = ReadModuleInfo{};
        if (!attached_) {
            lastError_ = "moduleBase: backend not attached";
            return false;
        }

        const bool wantMain = (moduleName == nullptr || moduleName[0] == L'\0' ||
                               _wcsicmp(moduleName, L"jkchess_hd.exe") == 0);
        if (wantMain) {
            if (mainBase_ == 0) {
                ProcessIdentity id;
                processIdentityLocked(id);
            }
            if (mainBase_ == 0) {
                lastError_ = "moduleBase: main module base unavailable";
                return false;
            }
            out.base = mainBase_;
            out.size = mainSize_;
            out.timeDateStamp = readPeTimestampLocked(mainBase_);
            return true;
        }

        const bool wantGa = (_wcsicmp(moduleName, L"GameAssembly.dll") == 0);
        if (wantGa && gaBase_ != 0) {
            out.base = gaBase_;
            out.size = gaSize_;
            out.timeDateStamp = readPeTimestampLocked(gaBase_);
            return true;
        }

        if (peb_ == 0) {
            ProcessIdentity id;
            processIdentityLocked(id);
        }
        if (!isUserVa(peb_)) {
            lastError_ = "moduleBase: PEB address unavailable";
            return false;
        }

        uint64_t ldr = 0;
        if (!readMemoryLocked(peb_ + 0x18ULL, &ldr, sizeof(ldr)) || !isUserVa(ldr)) {
            lastError_ = "moduleBase: failed to read PEB->Ldr";
            return false;
        }
        const uint64_t head = ldr + 0x10ULL; // InLoadOrderModuleList LIST_ENTRY head
        if (!isUserVa(head)) {
            lastError_ = "moduleBase: invalid Ldr list head address";
            return false;
        }
        uint64_t cur = 0;
        if (!readMemoryLocked(head, &cur, sizeof(cur))) {
            lastError_ = "moduleBase: failed to read Ldr list head Flink";
            return false;
        }

        std::unordered_set<uint64_t> visited;
        for (int iter = 0; iter < 512 && cur != 0 && cur != head; ++iter) {
            if (!isUserVa(cur)) break;
            if (!visited.insert(cur).second) break; // cycle guard

            // InLoadOrderLinks is at offset 0 of LDR_DATA_TABLE_ENTRY, so cur is the entry base and
            // Flink is at block offset +0x00.
            uint8_t blk[0x70];
            if (!readMemoryLocked(cur, blk, sizeof(blk))) break;
            const uint64_t nextFlink = loadU64(blk + 0x00);
            const uint64_t dllBase = loadU64(blk + 0x30);
            const uint32_t sizeOfImage = loadU32(blk + 0x40);
            const uint16_t nameLen = loadU16(blk + 0x58);
            const uint64_t nameBuf = loadU64(blk + 0x60);

            if (nameBuf != 0 && isUserVa(nameBuf) && nameLen > 0 && nameLen <= 520 &&
                (nameLen % 2 == 0) && nameBuf + nameLen >= nameBuf) {
                std::vector<wchar_t> wbuf(static_cast<size_t>(nameLen / 2) + 1, L'\0');
                if (readMemoryLocked(nameBuf, wbuf.data(), static_cast<size_t>(nameLen)) &&
                    _wcsicmp(wbuf.data(), moduleName) == 0) {
                    if (dllBase == 0 || !isUserVa(dllBase)) {
                        lastError_ = "moduleBase: matched module has invalid DllBase";
                        return false;
                    }
                    out.base = dllBase;
                    out.size = sizeOfImage;
                    out.timeDateStamp = readPeTimestampLocked(dllBase);
                    lastError_.clear();
                    return true;
                }
            }
            cur = nextFlink;
        }

        lastError_ = "moduleBase: module not found in remote PEB LDR list: " + wideToUtf8(moduleName);
        return false;
    }

    HostClientBackendConfig cfg_;
    std::wstring baseDir_;
    std::wstring inboxDir_;
    std::wstring workDir_;
    std::string workDirSlashUtf8_;

    mutable std::mutex mutex_;
    bool open_ = false;
    HANDLE wakeEvent_ = nullptr;

    bool attached_ = false;
    uint32_t attachedPid_ = 0;
    uint64_t cr3_ = 0;
    uint64_t peb_ = 0;
    uint64_t mainBase_ = 0;
    uint64_t mainSize_ = 0;
    uint64_t gaBase_ = 0;
    uint64_t gaSize_ = 0;
    uint64_t pinnedStartTime_ = 0;
    uint64_t lastStartTimeCheckMs_ = 0;
    bool inlineHexSupported_ = false;

    std::string lastError_;
    BackendIoStats ioStats_{};
};

} // namespace

std::unique_ptr<IReadBackend> createHostClientReadBackend(const wchar_t* hostBaseDir) {
    HostClientBackendConfig cfg;
    if (hostBaseDir != nullptr && hostBaseDir[0] != L'\0') {
        cfg.hostBaseDir = hostBaseDir;
    }
    return std::make_unique<HostClientReadBackend>(cfg);
}

std::unique_ptr<IReadBackend> createHostClientReadBackendWithConfig(const HostClientBackendConfig& cfg) {
    return std::make_unique<HostClientReadBackend>(cfg);
}

} // namespace jcc::drv
