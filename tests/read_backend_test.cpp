#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "drv/read_backend.h"

using namespace jcc::drv;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s\n", msg.c_str());
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", msg.c_str());
    }
    std::fflush(stdout);
}

void section(const char* title) {
    std::printf("\n=== %s ===\n", title);
    std::fflush(stdout);
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
        if (n <= 0) return std::wstring(s.begin(), s.end());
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

std::string forwardSlashPath(const std::filesystem::path& p) {
    std::string s = wideToUtf8(p.wstring());
    for (char& c : s) {
        if (c == '\\') c = '/';
    }
    return s;
}

std::string hexU(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(buf);
}

bool writeFileWin32(const std::wstring& path, const void* data, size_t size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const char* p = static_cast<const char*>(data);
    size_t off = 0;
    bool ok = true;
    while (off < size) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>((size - off) > (1u << 20) ? (1u << 20) : (size - off));
        if (!WriteFile(h, p + off, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        off += static_cast<size_t>(written);
    }
    CloseHandle(h);
    return ok;
}

bool writeFileWin32(const std::wstring& path, const std::string& s) {
    return writeFileWin32(path, s.data(), s.size());
}

bool readFileWin32(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out.clear();
    char buf[4096];
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        out.append(buf, got);
    }
    CloseHandle(h);
    return ok;
}

std::string trimCopy(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::vector<std::string> splitArgs(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inQ = false;
    for (char c : line) {
        if (c == '"') {
            inQ = !inQ;
            continue;
        }
        if ((c == ' ' || c == '\t') && !inQ) {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

size_t countDirEntries(const std::filesystem::path& dir, const wchar_t* extFilter = nullptr) {
    std::error_code ec;
    size_t n = 0;
    for (auto it = std::filesystem::directory_iterator(dir, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        if (extFilter == nullptr || it->path().extension() == extFilter) ++n;
    }
    return n;
}

uint8_t patternAt(uint64_t addr) {
    const uint64_t x = addr * 0x9E3779B97F4A7C15ULL;
    return static_cast<uint8_t>(((x >> 11) ^ (x >> 29) ^ (x >> 43) ^ (addr * 17ULL)) & 0xFFULL);
}

std::string makeStatusRsp(int remainingSeconds = 79909, int deducted = 0) {
    std::ostringstream oss;
    oss << "OK driverInitialized=1 Connected=1 MemReady=1 Version=65536 VirtCapability=0x0 VirtEnabled=0 TargetProcessId=0\n"
        << "auth.State=1 auth.RemainingSeconds=" << remainingSeconds
        << " auth.BalancePoints=6 auth.Deducted=" << deducted
        << " auth.ExpiresAtUnix=1798134271 auth.AuthorizedSessions=1\n"
        << "auxServiceCount=0 auxService=\n"
        << "attachedPid=0 cr3=0x0 gaBase=0x0 gaSize=0x0\n"
        << "lastDetail=simulated status\n";
    return oss.str();
}

const char* const kProcsRsp =
    "OK matched processes (filter=all):\n"
    "1234 jkchess_hd.exe parent=500\n"
    "5678 other.exe parent=500\n"
    "9012 JKCHESS_HD.exe parent=600\n";

// Simulated single-threaded resident host serving <root>\inbox\*.cmd into <root>\work\*.rsp.
class FakeHost {
public:
    using Handler = std::function<std::string(const std::string& cmdLine, const std::string& stem)>;

    explicit FakeHost(bool writeReadyFile = true) {
        static std::atomic<int> seq{0};
        const int id = seq.fetch_add(1, std::memory_order_relaxed);
        root_ = std::filesystem::temp_directory_path() /
                ("jcc_hcb_test_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(id));
        inboxPath_ = root_ / "inbox";
        workPath_ = root_ / "work";
        std::error_code ec;
        std::filesystem::create_directories(inboxPath_, ec);
        std::filesystem::create_directories(workPath_, ec);
        rootW_ = root_.wstring();
        inboxW_ = inboxPath_.wstring();
        workW_ = workPath_.wstring();
        workSlashUtf8_ = forwardSlashPath(workPath_);
        if (writeReadyFile) {
            writeFileWin32((root_ / "status.txt").wstring(), std::string("READY\n"));
        }
        thread_ = std::thread(&FakeHost::run, this);
    }

    ~FakeHost() {
        stop();
        std::error_code ec;
        std::filesystem::remove_all(root_, ec); // ONLY our own unique PID-suffixed temp root
    }

    FakeHost(const FakeHost&) = delete;
    FakeHost& operator=(const FakeHost&) = delete;

    const std::wstring& rootW() const { return rootW_; }
    const std::string& workSlashUtf8() const { return workSlashUtf8_; }

    std::filesystem::path inboxDir() const { return inboxPath_; }
    std::filesystem::path workDir() const { return workPath_; }

    void removeStatusFile() { DeleteFileW((root_ / "status.txt").wstring().c_str()); }

    void setHandler(Handler h) {
        std::lock_guard<std::mutex> lk(mu_);
        handler_ = std::move(h);
    }

    std::vector<std::string> commandsSnapshot() const {
        std::lock_guard<std::mutex> lk(mu_);
        return commands_;
    }

    size_t commandCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return commands_.size();
    }

    size_t countCommandsStartingWith(const std::string& prefix) const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto& c : commands_) {
            if (c.rfind(prefix, 0) == 0) ++n;
        }
        return n;
    }

    void deferRsp(const std::string& stem, const std::string& content, uint32_t delayMs) {
        std::lock_guard<std::mutex> lk(mu_);
        deferred_.push_back(DeferredRsp{
            std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs),
            (workPath_ / (stem + ".rsp")).wstring(), content});
    }

    void stop() {
        stop_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) thread_.join();
    }

private:
    struct DeferredRsp {
        std::chrono::steady_clock::time_point due;
        std::wstring rspPath;
        std::string content;
    };

    void run() {
        std::error_code ec;
        while (!stop_.load(std::memory_order_relaxed)) {
            std::vector<DeferredRsp> dueNow;
            {
                std::lock_guard<std::mutex> lk(mu_);
                const auto now = std::chrono::steady_clock::now();
                auto it = deferred_.begin();
                while (it != deferred_.end()) {
                    if (it->due <= now) {
                        dueNow.push_back(std::move(*it));
                        it = deferred_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            for (const auto& d : dueNow) {
                writeFileWin32(d.rspPath, d.content);
            }

            std::vector<std::filesystem::path> cmds;
            ec.clear();
            for (auto it = std::filesystem::directory_iterator(inboxPath_, ec);
                 !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
                std::error_code ec2;
                if (it->is_regular_file(ec2) && it->path().extension() == L".cmd") {
                    cmds.push_back(it->path());
                }
            }
            std::sort(cmds.begin(), cmds.end(), [](const auto& a, const auto& b) {
                return a.filename().wstring() < b.filename().wstring();
            });

            for (const auto& cmdPath : cmds) {
                if (stop_.load(std::memory_order_relaxed)) break;
                const std::string stem = wideToUtf8(cmdPath.stem().wstring());
                std::string cmdText;
                if (!readFileWin32(cmdPath.wstring(), cmdText)) continue;
                cmdText = trimCopy(cmdText);

                Handler h;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    commands_.push_back(cmdText);
                    h = handler_;
                }

                const std::wstring progW = (workPath_ / (stem + ".progress")).wstring();
                writeFileWin32(progW, std::string("progress=1\n")); // real host leaves this for cleanup

                std::string rsp;
                if (h) {
                    try {
                        rsp = h(cmdText, stem);
                    } catch (...) {
                        rsp = "ERR fake host handler exception\n";
                    }
                }

                DeleteFileW(cmdPath.wstring().c_str());
                if (!rsp.empty()) {
                    writeFileWin32((workPath_ / (stem + ".rsp")).wstring(), rsp);
                }
            }
            Sleep(2);
        }
    }

    std::filesystem::path root_, inboxPath_, workPath_;
    std::wstring rootW_, inboxW_, workW_;
    std::string workSlashUtf8_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    mutable std::mutex mu_;
    Handler handler_;
    std::vector<std::string> commands_;
    std::vector<DeferredRsp> deferred_;
};

// Sparse fake remote address space + rscatter server emulation with fixed-stride blob slots.
struct FakeMemory {
    struct RscatterSummary {
        uint32_t pid = 0;
        uint64_t expectedCr3 = 0;
        std::string expectedCr3Token;
        size_t itemCount = 0;
    };

    std::map<uint64_t, uint8_t> bytes_;
    std::vector<std::pair<uint64_t, uint64_t>> failRanges_;
    std::function<bool(size_t wireIdxInCmd, uint64_t va, size_t size)> failItemHook_;

    bool deletePairsAfterRead_ = false;
    bool writeDecoyFilesOnCr3Error_ = false;
    bool corruptResponseCount_ = false;
    bool forceUnknownCommand_ = false;

    mutable std::mutex logMu_;
    std::vector<RscatterSummary> summaries_;
    std::vector<std::pair<uint64_t, uint64_t>> allWireItems_;

    void zeroRegion(uint64_t va, size_t size) {
        for (size_t i = 0; i < size; ++i) bytes_[va + i] = 0;
    }

    void fillPattern(uint64_t va, size_t size) {
        for (size_t i = 0; i < size; ++i) bytes_[va + i] = patternAt(va + i);
    }

    void putBytes(uint64_t va, const void* src, size_t size) {
        const auto* p = static_cast<const uint8_t*>(src);
        for (size_t i = 0; i < size; ++i) bytes_[va + i] = p[i];
    }

    void putU8(uint64_t va, uint8_t v) { bytes_[va] = v; }
    void putU16(uint64_t va, uint16_t v) { putBytes(va, &v, sizeof(v)); }
    void putU32(uint64_t va, uint32_t v) { putBytes(va, &v, sizeof(v)); }
    void putU64(uint64_t va, uint64_t v) { putBytes(va, &v, sizeof(v)); }

    void putWideString(uint64_t va, const std::wstring& s) {
        static_assert(sizeof(wchar_t) == 2, "UTF-16 wchar_t expected");
        putBytes(va, s.data(), s.size() * sizeof(wchar_t));
        putU16(va + s.size() * sizeof(wchar_t), 0);
    }

    void addFailRange(uint64_t lo, size_t size) {
        failRanges_.emplace_back(lo, lo + size);
    }

    void clearFailRanges() { failRanges_.clear(); }

    size_t totalWireItemsSeen() const {
        std::lock_guard<std::mutex> lk(logMu_);
        return allWireItems_.size();
    }

    std::vector<std::pair<uint64_t, uint64_t>> wireItemsSince(size_t index) const {
        std::lock_guard<std::mutex> lk(logMu_);
        if (index > allWireItems_.size()) return {};
        return std::vector<std::pair<uint64_t, uint64_t>>(allWireItems_.begin() + index, allWireItems_.end());
    }

    std::vector<RscatterSummary> summariesSince(size_t prevSummaryCount) const {
        std::lock_guard<std::mutex> lk(logMu_);
        if (prevSummaryCount > summaries_.size()) return {};
        return std::vector<RscatterSummary>(summaries_.begin() + prevSummaryCount, summaries_.end());
    }

    size_t summaryCount() const {
        std::lock_guard<std::mutex> lk(logMu_);
        return summaries_.size();
    }

    bool isItemReadable(uint64_t va, size_t size) const {
        if (size == 0 || size > 65536) return false;
        if (va + size < va) return false;
        for (const auto& r : failRanges_) {
            if (va < r.second && (va + size) > r.first) return false;
        }
        for (size_t i = 0; i < size; ++i) {
            if (bytes_.find(va + i) == bytes_.end()) return false;
        }
        return true;
    }

    std::string serveRscatter(const std::string& cmdLine, uint64_t liveCr3) {
        const auto args = splitArgs(cmdLine);
        if (args.size() < 6) return "ERR rscatter usage error\n";
        const uint32_t pid = static_cast<uint32_t>(std::strtoul(args[1].c_str(), nullptr, 10));
        const uint64_t expectedCr3 = std::strtoull(args[2].c_str(), nullptr, 0);
        const std::wstring pairsPath = utf8ToWide(args[3]);
        const std::wstring binPath = utf8ToWide(args[4]);
        const std::wstring okPath = utf8ToWide(args[5]);

        if (forceUnknownCommand_) {
            return "ERR unknown command: rscatter (unsupported in this host build)\n";
        }

        std::string pairsContent;
        if (!readFileWin32(pairsPath, pairsContent)) {
            return "ERR rscatter cannot open pairsFile\n";
        }
        std::vector<std::pair<uint64_t, size_t>> items;
        std::istringstream iss(pairsContent);
        std::string line;
        while (std::getline(iss, line)) {
            const auto parts = splitArgs(line);
            if (parts.size() < 2) continue;
            const uint64_t va = std::strtoull(parts[0].c_str(), nullptr, 10);
            const uint64_t sz = std::strtoull(parts[1].c_str(), nullptr, 10);
            items.emplace_back(va, static_cast<size_t>(sz));
        }
        if (deletePairsAfterRead_) DeleteFileW(pairsPath.c_str());

        uint64_t totalBytes = 0;
        {
            std::lock_guard<std::mutex> lk(logMu_);
            RscatterSummary s;
            s.pid = pid;
            s.expectedCr3 = expectedCr3;
            s.expectedCr3Token = args[2];
            s.itemCount = items.size();
            summaries_.push_back(s);
            for (const auto& it : items) {
                allWireItems_.emplace_back(it.first, it.second);
                totalBytes += it.second;
            }
        }

        if (expectedCr3 != 0 && expectedCr3 != liveCr3) {
            if (writeDecoyFilesOnCr3Error_) {
                std::vector<uint8_t> decoyBin(totalBytes, 0x55);
                std::vector<uint8_t> decoyOk(items.size(), 1);
                writeFileWin32(binPath, decoyBin.data(), decoyBin.size());
                writeFileWin32(okPath, decoyOk.data(), decoyOk.size());
            }
            return "ERR rscatter cr3_mismatch expected=" + args[2] + " live=" + hexU(liveCr3) + "\n";
        }

        std::vector<uint8_t> blob;
        std::vector<uint8_t> okb;
        blob.reserve(static_cast<size_t>(totalBytes));
        okb.reserve(items.size());
        size_t okCount = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            const uint64_t va = items[i].first;
            const size_t sz = items[i].second;
            const bool ok = isItemReadable(va, sz) &&
                            !(failItemHook_ && failItemHook_(i, va, sz));
            if (ok) {
                for (size_t j = 0; j < sz; ++j) blob.push_back(bytes_.at(va + j));
                okb.push_back(1);
                ++okCount;
            } else {
                blob.insert(blob.end(), sz, 0); // host zero-fills failed slots; client must honor okb
                okb.push_back(0);
            }
        }

        if (!writeFileWin32(binPath, blob.data(), blob.size()) ||
            !writeFileWin32(okPath, okb.data(), okb.size())) {
            return "ERR rscatter write outBin/okFile failed\n";
        }

        const uint64_t reportedN = corruptResponseCount_ ? items.size() + 7 : items.size();
        std::ostringstream oss;
        oss << "OK rscatter pid=" << pid << " cr3=" << hexU(liveCr3)
            << " preCr3=" << hexU(liveCr3) << " postCr3=" << hexU(liveCr3)
            << " n=" << reportedN << " ok=" << okCount << " bytes=" << blob.size() << "\n";
        return oss.str();
    }
};

struct StandardFixture {
    uint32_t selfPid = GetCurrentProcessId();
    uint64_t baseCr3 = 0x2ED5AB3000ULL;
    std::atomic<uint64_t> curCr3{0x2ED5AB3000ULL};
    std::atomic<uint64_t> curPeb{0x7FF800100000ULL};
    uint64_t mainBase = 0x7FF700000000ULL;
    uint64_t mainSize = 0x250000ULL;
    uint64_t gaBase = 0x7FF900000000ULL;
    uint64_t gaSize = 0x11030000ULL;

    std::atomic<bool> pinfoFail{false};
    std::atomic<bool> pinfoWrongPid{false};

    FakeMemory mem;
    FakeHost host;
    HostClientBackendConfig cfg;
    std::unique_ptr<IReadBackend> backend;
    uint64_t selfStart = 0;

    StandardFixture() {
        queryProcessStartTimeFileTime(selfPid, selfStart);
        cfg.hostBaseDir = host.rootW();
        cfg.defaultTimeoutMs = 3000;
        cfg.largeTimeoutMs = 8000;
        cfg.largeRequestBytes = 262144;
        host.setHandler([this](const std::string& cmdLine, const std::string&) -> std::string {
            const auto args = splitArgs(cmdLine);
            if (args.empty()) return "ERR empty command\n";
            if (args[0] == "status") return makeStatusRsp();
            if (args[0] == "procs") return kProcsRsp;
            if (args[0] == "pinfo") {
                if (pinfoFail.load()) return "ERR pinfo ProcGetInfo failed (simulated)\n";
                uint32_t pid = args.size() > 1 ? static_cast<uint32_t>(std::strtoul(args[1].c_str(), nullptr, 10)) : 0;
                if (pinfoWrongPid.load()) pid += 77;
                std::ostringstream oss;
                oss << "OK pinfo pid=" << pid << " cr3=" << hexU(curCr3.load())
                    << " peb=" << hexU(curPeb.load())
                    << " mainBase=" << hexU(mainBase) << " mainSize=" << hexU(mainSize)
                    << " gaBase=" << hexU(gaBase) << " gaSize=" << hexU(gaSize) << "\n";
                return oss.str();
            }
            if (args[0] == "rscatter") {
                return mem.serveRscatter(cmdLine, curCr3.load());
            }
            return "ERR unknown command: " + args[0] + "\n";
        });
        backend = jcc::drv::createHostClientReadBackendWithConfig(cfg);
    }

    bool openAndAttach() {
        return backend->open() && backend->attach(selfPid, 0);
    }

    void setupLdrModules(uint64_t ntdllBase, uint64_t ntdllSize, uint32_t ntdllTds,
                         uint64_t unityBase, uint64_t unitySize, uint32_t unityTds) {
        const uint64_t peb = curPeb.load();
        const uint64_t ldr = 0x50000000ULL;
        const uint64_t head = ldr + 0x10;
        const uint64_t node1 = 0x50010000ULL;
        const uint64_t node2 = 0x50020000ULL;
        const uint64_t nameBuf1 = 0x50030000ULL;
        const uint64_t nameBuf2 = 0x50031000ULL;

        mem.zeroRegion(peb, 0x1000);
        mem.zeroRegion(ldr, 0x1000);
        mem.zeroRegion(node1, 0x1000);
        mem.zeroRegion(node2, 0x1000);
        mem.zeroRegion(nameBuf1, 0x1000);
        mem.zeroRegion(nameBuf2, 0x1000);
        mem.zeroRegion(ntdllBase, 0x1000);
        mem.zeroRegion(unityBase, 0x1000);

        mem.putU64(peb + 0x18, ldr);
        mem.putU64(head + 0x00, node1); // head.Flink
        mem.putU64(head + 0x08, node2); // head.Blink

        const std::wstring unityName = L"UnityPlayer.dll";
        const std::wstring ntdllName = L"ntdll.dll";

        // Node 1: UnityPlayer.dll
        mem.putU64(node1 + 0x00, node2);
        mem.putU64(node1 + 0x08, head);
        mem.putU64(node1 + 0x30, unityBase);
        mem.putU32(node1 + 0x40, static_cast<uint32_t>(unitySize));
        mem.putU16(node1 + 0x58, static_cast<uint16_t>(unityName.size() * 2));
        mem.putU64(node1 + 0x60, nameBuf1);
        mem.putWideString(nameBuf1, unityName);

        // Node 2: ntdll.dll
        mem.putU64(node2 + 0x00, head); // Flink back to list head -> circular list complete
        mem.putU64(node2 + 0x08, node1);
        mem.putU64(node2 + 0x30, ntdllBase);
        mem.putU32(node2 + 0x40, static_cast<uint32_t>(ntdllSize));
        mem.putU16(node2 + 0x58, static_cast<uint16_t>(ntdllName.size() * 2));
        mem.putU64(node2 + 0x60, nameBuf2);
        mem.putWideString(nameBuf2, ntdllName);

        auto writePeHeader = [&](uint64_t base, uint32_t eLfanew, uint32_t tds) {
            mem.putU8(base, 'M');
            mem.putU8(base + 1, 'Z');
            mem.putU32(base + 0x3C, eLfanew);
            mem.putU32(base + eLfanew + 8, tds);
        };
        writePeHeader(ntdllBase, 0x100, ntdllTds);
        writePeHeader(unityBase, 0x80, unityTds);
    }
};

void testProcessStartTimeQuery() {
    section("Process StartTime query via NtQuerySystemInformation (no target process handle)");

    uint64_t st = 0;
    const bool ok = jcc::drv::queryProcessStartTimeFileTime(GetCurrentProcessId(), st);
    check(ok && st != 0, "self pid start time query succeeds and is non-zero");

    FILETIME ftC{}, ftE{}, ftK{}, ftU{};
    const BOOL gotTimes = GetProcessTimes(GetCurrentProcess(), &ftC, &ftE, &ftK, &ftU);
    const uint64_t expected = (static_cast<uint64_t>(ftC.dwHighDateTime) << 32) | ftC.dwLowDateTime;
    check(gotTimes != FALSE && st == expected,
          "self start time exactly equals GetProcessTimes CreateTime FILETIME");

    // Collect running pids from a read-only toolhelp snapshot (opens no process handles).
    std::unordered_set<uint32_t> livePids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                livePids.insert(pe.th32ProcessID);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    check(livePids.count(GetCurrentProcessId()) == 1, "toolhelp snapshot sanity check sees current pid");

    uint32_t otherPid = 0;
    for (uint32_t cand : livePids) {
        if (cand != 0 && cand != GetCurrentProcessId()) {
            if (cand == 4) {
                otherPid = cand;
                break;
            }
            if (otherPid == 0) otherPid = cand;
        }
    }
    if (otherPid != 0) {
        uint64_t otherSt = 0;
        const bool otherOk = jcc::drv::queryProcessStartTimeFileTime(otherPid, otherSt);
        check(otherOk && otherSt != 0, "another live pid start time query succeeds (pid=" + std::to_string(otherPid) + ")");
    }

    uint32_t absentPid = 0xFFFFFFFEu;
    while (livePids.count(absentPid) != 0 || absentPid == 0) --absentPid;
    uint64_t absentOut = 0x123456789ABCDEF0ULL;
    const bool absentOk = jcc::drv::queryProcessStartTimeFileTime(absentPid, absentOut);
    check(!absentOk && absentOut == 0, "non-existent pid returns false and leaves out=0");
}

void testOpenCloseListLeaseFind() {
    section("open / close / leaseStatus / listProcesses / findProcess");

    FakeHost host;
    HostClientBackendConfig cfg;
    cfg.hostBaseDir = host.rootW();
    cfg.defaultTimeoutMs = 2000;
    host.setHandler([](const std::string& cmdLine, const std::string&) -> std::string {
        const auto args = splitArgs(cmdLine);
        if (args.empty()) return "ERR empty\n";
        if (args[0] == "status") return makeStatusRsp();
        if (args[0] == "procs") return kProcsRsp;
        return "ERR unknown command\n";
    });

    {
        auto b = jcc::drv::createHostClientReadBackendWithConfig(cfg);
        check(b != nullptr, "createHostClientReadBackendWithConfig returns non-null");
        check(!b->isOpen(), "initial isOpen() is false");
        check(b->findProcess(L"jkchess_hd.exe") == 0, "findProcess before open() returns 0");
        check(b->listProcesses().empty(), "listProcesses before open() returns empty");

        check(b->open(), "open() succeeds against simulated resident host");
        check(b->isOpen(), "isOpen() true after open()");

        const auto ls = b->leaseStatus();
        check(ls.queried && ls.driverInitialized && ls.connected && ls.memReady,
              "leaseStatus queried/driverInitialized/connected/memReady flags parsed");
        check(ls.authState == 1 && ls.remainingSeconds == 79909 && ls.balancePoints == 6 &&
                  ls.deducted == 0 && ls.expiresAtUnix == 1798134271ULL,
              "leaseStatus auth.* numeric fields parsed accurately");

        const auto procs = b->listProcesses();
        bool procsOk = procs.size() == 3;
        if (procsOk) {
            procsOk = (procs[0].pid == 1234 && procs[0].parentPid == 500 && procs[0].imageName == "jkchess_hd.exe" &&
                       procs[1].pid == 5678 && procs[1].parentPid == 500 && procs[1].imageName == "other.exe" &&
                       procs[2].pid == 9012 && procs[2].parentPid == 600 && procs[2].imageName == "JKCHESS_HD.exe");
        }
        check(procsOk, "listProcesses parses pid / imageName / parent= correctly");

        check(b->findProcess(L"JKCHESS_hd.EXE") == 1234, "findProcess case-insensitive match returns smallest matching pid");
        check(b->findProcess(L"other.exe") == 5678, "findProcess finds second process");
        check(b->findProcess(L"missing.exe") == 0, "findProcess returns 0 for missing image");
        check(b->findProcess(nullptr) == 0 && b->findProcess(L"") == 0, "findProcess handles null/empty image name");

        b->close();
        check(!b->isOpen() && b->attachedPid() == 0, "close() resets open and attach state locally");

        const auto cmds = host.commandsSnapshot();
        bool sawForbidden = false;
        bool sawStatus = false, sawProcs = false;
        for (const auto& c : cmds) {
            const auto a = splitArgs(c);
            if (a.empty()) continue;
            const std::string& op = a[0];
            if (op == "disconnect" || op == "shutdown_driver" || op == "exit_keep_driver" ||
                op == "init" || op == "serve") {
                sawForbidden = true;
            }
            if (op == "status") sawStatus = true;
            if (op == "procs") sawProcs = true;
        }
        check(sawStatus && sawProcs, "host received status and procs commands");
        check(!sawForbidden, "close() and lifecycle never emit disconnect/shutdown/exit/init/serve commands");
        check(countDirEntries(host.inboxDir()) == 0, "inbox directory clean (no leftover .tmp/.cmd)");
        check(countDirEntries(host.workDir()) == 0,
              "work directory clean (client cleaned .rsp and .progress)");
    }

    // Factory with explicit wchar_t dir + status.txt absent (status command probe is authoritative).
    host.removeStatusFile();
    {
        auto b2 = jcc::drv::createHostClientReadBackend(host.rootW().c_str());
        check(b2 != nullptr && b2->open(),
              "createHostClientReadBackend(dir) works and open() succeeds even without status.txt");
        b2->close();
    }

    // Default factory nullptr -> non-null object, never open default real host dir in tests.
    {
        auto defB = jcc::drv::createHostClientReadBackend(nullptr);
        check(defB != nullptr && !defB->isOpen(), "createHostClientReadBackend(nullptr) constructs default-config object");
        check(defB->findProcess(L"anything.exe") == 0, "unopened default object findProcess is inert");
        defB->close();
    }

    // open() rejects driver-not-ready status response with actionable error.
    {
        FakeHost badHost;
        HostClientBackendConfig badCfg;
        badCfg.hostBaseDir = badHost.rootW();
        badCfg.defaultTimeoutMs = 1000;
        badHost.setHandler([](const std::string& cmd, const std::string&) -> std::string {
            if (splitArgs(cmd)[0] == "status") {
                return "OK driverInitialized=0 Connected=0 MemReady=0 Version=0\nauth.State=0 auth.RemainingSeconds=0\n";
            }
            return "ERR unknown\n";
        });
        auto bb = jcc::drv::createHostClientReadBackendWithConfig(badCfg);
        const bool opened = bb->open();
        check(!opened && !bb->isOpen(), "open() fails when driverInitialized/MemReady/Connected are 0");
        check(bb->lastError().find("python tools/start_driver_host.py") != std::string::npos,
              "open() failure lastError gives start_driver_host.py guidance");
        bb->close();
    }
}

void testAttachAndProcessIdentity() {
    section("attach / processIdentity fail-closed semantics");

    StandardFixture fx;
    check(fx.selfStart != 0, "fixture obtained real self StartTime");
    check(!fx.backend->attach(fx.selfPid, 0), "attach before open() fails");

    check(fx.openAndAttach(), "open() + attach(selfPid, 0) succeeds");
    check(fx.backend->attachedPid() == fx.selfPid, "attachedPid() equals attached self pid");

    jcc::drv::ProcessIdentity id{};
    check(fx.backend->processIdentity(id), "processIdentity succeeds when process unchanged");
    check(id.pid == fx.selfPid && id.cr3 == fx.baseCr3 && id.peb == fx.curPeb.load() &&
              id.startTimeFileTime == fx.selfStart && id.mainModuleBase == fx.mainBase &&
              id.mainModuleSize == fx.mainSize && id.gameAssemblyBase == fx.gaBase &&
              id.gameAssemblySize == fx.gaSize,
          "processIdentity fields match pinfo + pinned StartTime");

    const size_t pinfoBefore = fx.host.countCommandsStartingWith("pinfo ");
    const uint64_t wrongStart = fx.selfStart + 1234567ULL;
    check(!fx.backend->attach(fx.selfPid, wrongStart), "attach with wrong expectedStartTime fails (PID reuse guard)");
    check(fx.backend->lastError().find("StartTime") != std::string::npos,
          "StartTime mismatch error message is descriptive");
    check(fx.host.countCommandsStartingWith("pinfo ") == pinfoBefore,
          "StartTime mismatch fails BEFORE sending pinfo command");

    check(fx.backend->attach(fx.selfPid, fx.selfStart), "attach with exact expectedStartTime succeeds");

    // StartTime query failure with pinned expectedStartTime fails closed (pid=0 invalid, or absent pid with expected).
    check(!fx.backend->attach(0xFFFFFFFEu, 0x1122334455ULL),
          "attach with expectedStartTime fails closed when StartTime cannot be queried");

    // pinfo host ERR and wrong pid rejection.
    fx.pinfoFail.store(true);
    check(!fx.backend->attach(fx.selfPid, 0), "attach fails when host returns ERR pinfo");
    check(fx.backend->lastError().find("ProcGetInfo failed") != std::string::npos,
          "attach failure lastError includes host response");
    fx.pinfoFail.store(false);

    fx.pinfoWrongPid.store(true);
    check(!fx.backend->attach(fx.selfPid, 0), "attach rejects pinfo response whose pid != requested pid");
    fx.pinfoWrongPid.store(false);

    check(fx.backend->attach(0, 0) == false, "attach pid=0 rejected");
    check(fx.backend->attach(fx.selfPid, 0), "re-attach clean state succeeds");

    // CR3 change between processIdentity calls -> fail-closed false, cache updated, next check consistent.
    fx.curCr3.store(fx.baseCr3 + 0x4000ULL);
    check(!fx.backend->processIdentity(id) &&
              fx.backend->lastError().find("CR3") != std::string::npos,
          "processIdentity returns false with CR3-changed error when live CR3 changed");
    {
        const bool secondIdOk = fx.backend->processIdentity(id);
        check(secondIdOk && id.cr3 == fx.baseCr3 + 0x4000ULL,
              "processIdentity updated internal cr3_ to live value after fail-closed false [err=" +
                  fx.backend->lastError() + " id.cr3=" + hexU(id.cr3) + "]");
    }

    fx.curCr3.store(fx.baseCr3);
    check(fx.backend->attach(fx.selfPid, 0), "re-attach after CR3 restore succeeds");

    {
        StandardFixture g0;
        std::atomic<uint64_t> gaB{0}, gaS{0};
        const uint64_t cr3v = g0.baseCr3, pebv = g0.curPeb.load();
        g0.host.setHandler([&](const std::string& cmdLine, const std::string&) -> std::string {
            const auto args = splitArgs(cmdLine);
            if (args[0] == "status") return makeStatusRsp();
            if (args[0] == "pinfo") {
                std::ostringstream oss;
                oss << "OK pinfo pid=" << g0.selfPid << " cr3=" << hexU(cr3v) << " peb=" << hexU(pebv)
                    << " mainBase=" << hexU(g0.mainBase) << " mainSize=" << hexU(g0.mainSize)
                    << " gaBase=" << hexU(gaB.load()) << " gaSize=" << hexU(gaS.load()) << "\n";
                return oss.str();
            }
            return "ERR unknown\n";
        });
        check(g0.openAndAttach(), "attach succeeds on non-game pinfo where gaBase=0x0 gaSize=0x0");
        jcc::drv::ProcessIdentity gid{};
        check(g0.backend->processIdentity(gid) && gid.gameAssemblyBase == 0 && gid.cr3 == cr3v,
              "processIdentity accepts gaBase=0 for non-game target");
    }

    fx.backend->close();
    check(fx.backend->attachedPid() == 0 && !fx.backend->isOpen(), "close() clears attachedPid and open state");
}

void testReadScatterAndModules() {
    section("read / readScatter strict per-item semantics, chunking, CR3 pin, moduleBase");

    StandardFixture fx;
    check(fx.openAndAttach(), "open + attach succeeded for read tests");

    const uint64_t memBase = 0x40000000ULL;
    fx.mem.fillPattern(memBase, 0x100000); // 1MB mapped fake remote memory

    // a) Small reads: non-aligned odd VA and cross-page VA.
    {
        uint8_t buf[128];
        std::memset(buf, 0, sizeof(buf));
        const uint64_t vaOdd = memBase + 0x123ULL; // odd, unaligned
        check(fx.backend->read(vaOdd, buf, 37), "read at odd unaligned VA succeeds");
        bool exact = true;
        for (int i = 0; i < 37; ++i) {
            if (buf[i] != patternAt(vaOdd + i)) exact = false;
        }
        check(exact, "read odd VA bytes match remote memory byte-for-byte");

        const uint64_t vaCrossPage = memBase + 0x1FF8ULL; // crosses 0x...2000 page boundary
        std::memset(buf, 0, sizeof(buf));
        check(fx.backend->read(vaCrossPage, buf, 100), "read crossing 4KB page boundary succeeds");
        exact = true;
        for (int i = 0; i < 100; ++i) {
            if (buf[i] != patternAt(vaCrossPage + i)) exact = false;
        }
        check(exact, "cross-page read bytes exact");
        check(fx.backend->read(memBase, nullptr, 0), "read size=0 returns true with null dst");
        check(!fx.backend->read(memBase, nullptr, 16), "read size>0 with null dst returns false");
        check(!fx.backend->read(0xFFFFFFFFFFFFFFF0ULL, buf, 64), "read va+size overflow returns false");
        check(!fx.backend->read(memBase, buf, 64ULL * 1024ULL * 1024ULL + 1), "read >64MB single call rejected");
    }

    // b) Failure items are never fabricated as ok; read returns false on partial failure; stride offsets.
    {
        const uint64_t unreadVa = memBase + 0x30000ULL; // 0x30000..0x30200 unreadable
        fx.mem.addFailRange(unreadVa, 0x200);

        uint8_t crossBuf[0x300];
        std::memset(crossBuf, 0xAA, sizeof(crossBuf));
        check(!fx.backend->read(memBase + 0x2FF00ULL, crossBuf, sizeof(crossBuf)),
              "read crossing success+unreadable range returns false (no partial success fabrication)");

        uint8_t b0[100], b1[200], b2[300];
        std::memset(b0, 0xAA, sizeof(b0));
        std::memset(b1, 0xAA, sizeof(b1));
        std::memset(b2, 0xAA, sizeof(b2));
        std::vector<jcc::drv::ScatterEntry> entries = {
            {memBase + 0x1000, b0, sizeof(b0), true},   // pre-set true to verify backend resets/overwrites
            {unreadVa + 0x40, b1, sizeof(b1), true},
            {memBase + 0x2000, b2, sizeof(b2), true},
        };
        const bool transportOk = fx.backend->readScatter(entries);
        check(transportOk, "readScatter returns true (transport OK) when individual items fail");
        check(entries[0].ok && !entries[1].ok && entries[2].ok,
              "readScatter sets per-item ok flags strictly (item1 ok=false, others ok=true)");
        bool dataOk = true;
        for (size_t i = 0; i < 100; ++i) {
            if (b0[i] != patternAt(memBase + 0x1000 + i)) dataOk = false;
        }
        for (size_t i = 0; i < 300; ++i) {
            if (b2[i] != patternAt(memBase + 0x2000 + i)) dataOk = false;
        }
        check(dataOk, "readScatter reassembles fixed-stride blob offsets correctly around failed item");
        bool b1Untouched = true;
        for (size_t i = 0; i < sizeof(b1); ++i) {
            if (b1[i] != 0xAA) b1Untouched = false;
        }
        check(b1Untouched, "failed scatter item buffer is never overwritten with host zero-fill");

        // Unmapped VA (not present in fake remote pages) naturally yields ok=0 via host, not client filter.
        uint8_t unmappedBuf[32];
        jcc::drv::ScatterEntry unmappedItem{0x10000ULL, unmappedBuf, 32, false};
        std::vector<jcc::drv::ScatterEntry> one = {unmappedItem};
        check(fx.backend->readScatter(one) && !one[0].ok,
              "unmapped low VA 0x10000 passes to host and returns entry.ok=false");

        // Zero-size entry trivially ok, null-dst non-zero entry ok=false without crashing.
        uint8_t okBuf[16];
        std::vector<jcc::drv::ScatterEntry> mixed = {
            {0, nullptr, 0, false}, {memBase + 0x50, nullptr, 16, true}, {memBase + 0x50, okBuf, 16, false}};
        const size_t wireBefore = fx.mem.totalWireItemsSeen();
        check(fx.backend->readScatter(mixed), "mixed trivial/null/valid scatter transport ok");
        check(mixed[0].ok && !mixed[1].ok && mixed[2].ok, "size=0 -> ok=true; null dst -> ok=false");
        const auto newWire = fx.mem.wireItemsSince(wireBefore);
        check(newWire.size() == 1 && newWire[0].second == 16,
              "size=0 and null-dst items are not sent on wire");
        fx.mem.clearFailRanges();
    }

    // c) Large item chunking: 200000-byte item split into <=65536 contiguous wire pieces.
    {
        const uint64_t bigVa = memBase + 0x400ULL; // non-aligned start
        const size_t bigSize = 200000;
        std::vector<uint8_t> bigBuf(bigSize, 0);

        const size_t wireBefore = fx.mem.totalWireItemsSeen();
        check(fx.backend->read(bigVa, bigBuf.data(), bigSize), "200000-byte read succeeds via internal chunking");
        bool exact = true;
        for (size_t i = 0; i < bigSize; ++i) {
            if (bigBuf[i] != patternAt(bigVa + i)) {
                exact = false;
                break;
            }
        }
        check(exact, "200000-byte read reassembled data exact");
        auto wire = fx.mem.wireItemsSince(wireBefore);
        bool wireOk = (wire.size() == 4); // 65536*3 + 3392
        uint64_t expectVa = bigVa;
        for (const auto& w : wire) {
            if (w.second == 0 || w.second > 65536 || w.first != expectVa) wireOk = false;
            expectVa += w.second;
        }
        check(wireOk && expectVa == bigVa + bigSize,
              "rscatter pairs wire items all <=65536 and contiguous with no gaps/overlaps");

        // Parent ScatterEntry of 200000 bytes: middle wire slice fails -> parent ok=false, others ok.
        fx.mem.failItemHook_ = [&](size_t, uint64_t va, size_t) {
            return va == bigVa + 65536; // fail second 64KB wire slice only
        };
        std::vector<uint8_t> p0(64, 0), p2(64, 0);
        bigBuf.assign(bigSize, 0);
        std::vector<jcc::drv::ScatterEntry> entries = {
            {memBase + 0x80, p0.data(), 64, false},
            {bigVa, bigBuf.data(), bigSize, false},
            {memBase + 0xC0, p2.data(), 64, false},
        };
        check(fx.backend->readScatter(entries), "large-item partial slice failure still transport OK");
        check(entries[0].ok && !entries[1].ok && entries[2].ok,
              "parent ScatterEntry with one failed wire slice has ok=false while siblings succeed");
        check(!fx.backend->read(bigVa, bigBuf.data(), bigSize),
              "read() returns false when one internal wire slice fails");
        fx.mem.failItemHook_ = nullptr;

        // All slices succeed -> parent ok=true.
        std::vector<jcc::drv::ScatterEntry> okBig = {{bigVa, bigBuf.data(), bigSize, false}};
        check(fx.backend->readScatter(okBig) && okBig[0].ok, "parent item ok=true once all wire slices succeed");

        check(countDirEntries(fx.host.workDir()) == 0 && countDirEntries(fx.host.inboxDir()) == 0,
              "no leftover .pairs/.bin/.ok/.rsp/.progress/.cmd/.tmp files after reads");
    }

    // d) expectedCr3 token correctness, pairs host-deletion tolerance, cr3_mismatch & decoy file rejection.
    {
        size_t sumBefore = fx.mem.summaryCount();
        uint8_t smallBuf[32];
        check(fx.backend->read(memBase + 0x77, smallBuf, 32), "baseline read for expectedCr3 token check");
        auto sums = fx.mem.summariesSince(sumBefore);
        bool cr3TokenOk = !sums.empty();
        for (const auto& s : sums) {
            if (s.pid != fx.selfPid || s.expectedCr3 != fx.baseCr3 ||
                s.expectedCr3Token.rfind("0x", 0) != 0) {
                cr3TokenOk = false;
            }
        }
        check(cr3TokenOk, "rscatter command passes pid and expectedCr3 as 0x-prefixed hex token matching bound cr3");
        check(!sums.empty() && sums[0].expectedCr3Token == "0x2ED5AB3000",
              "expectedCr3 hex token uses uppercase hex digits (0x2ED5AB3000)");

        fx.mem.deletePairsAfterRead_ = true;
        check(fx.backend->read(memBase + 0x99, smallBuf, 32),
              "read succeeds and cleans up cleanly when host deletes pairsFile itself");
        fx.mem.deletePairsAfterRead_ = false;

        // Simulate host rejecting CR3 mismatch (live CR3 changed behind client's back) and writing decoy files.
        fx.mem.writeDecoyFilesOnCr3Error_ = true;
        fx.curCr3.store(fx.baseCr3 + 0x8000ULL);
        uint8_t guardBuf[64];
        std::memset(guardBuf, 0xAA, sizeof(guardBuf));
        check(!fx.backend->read(memBase + 0x100, guardBuf, sizeof(guardBuf)),
              "read returns false on ERR rscatter cr3_mismatch");
        bool guardIntact = true;
        for (uint8_t b : guardBuf) {
            if (b != 0xAA) guardIntact = false;
        }
        check(guardIntact, "decoy bin file accompanying ERR response is never copied into dst");
        uint8_t sbuf[64];
        std::memset(sbuf, 0xAA, sizeof(sbuf));
        std::vector<jcc::drv::ScatterEntry> sEntries = {{memBase + 0x200, sbuf, 64, false}};
        check(!fx.backend->readScatter(sEntries) && !sEntries[0].ok,
              "readScatter returns false on ERR rscatter cr3_mismatch with entry.ok=false");
        check(fx.backend->lastError().find("cr3_mismatch") != std::string::npos,
              "lastError surfaces host cr3_mismatch reason");

        fx.curCr3.store(fx.baseCr3); // restore live CR3 to match pinned cr3_
        check(fx.backend->read(memBase + 0x100, guardBuf, sizeof(guardBuf)) &&
                  guardBuf[0] == patternAt(memBase + 0x100),
              "reads recover once live CR3 matches pinned cr3_ again");
        fx.mem.writeDecoyFilesOnCr3Error_ = false;

        // Old host returning ERR unknown command -> hint in lastError.
        fx.mem.forceUnknownCommand_ = true;
        check(!fx.backend->readScatter(sEntries), "readScatter returns false on old host unknown command");
        check(fx.backend->lastError().find("宿主版本过旧不支持 pinfo/rscatter，请重启常驻宿主") != std::string::npos,
              "unknown command error appends old-host upgrade/restart hint in lastError");
        fx.mem.forceUnknownCommand_ = false;

        // Malformed OK rscatter n= mismatch rejected.
        fx.mem.corruptResponseCount_ = true;
        check(!fx.backend->readScatter(sEntries), "OK rscatter with mismatched n= is rejected");
        fx.mem.corruptResponseCount_ = false;
    }

    // e) moduleBase via cached main/GA and PEB LDR traversal.
    {
        const uint64_t ntdllBase = 0x7FFA12340000ULL;
        const uint64_t ntdllSize = 0x1F5000ULL;
        const uint32_t ntdllTds = 0x65A0BEEFu;
        const uint64_t unityBase = 0x7FF810000000ULL;
        const uint64_t unitySize = 0x1400000ULL;
        fx.setupLdrModules(ntdllBase, ntdllSize, ntdllTds, unityBase, unitySize, 0x11112222u);

        jcc::drv::ReadModuleInfo mi{};
        check(fx.backend->moduleBase(L"GameAssembly.dll", mi) && mi.base == fx.gaBase && mi.size == fx.gaSize,
              "moduleBase(GameAssembly.dll) returns cached gaBase/gaSize");
        check(fx.backend->moduleBase(L"gameassembly.DLL", mi) && mi.base == fx.gaBase,
              "moduleBase(GameAssembly.dll) comparison is case-insensitive");
        check(fx.backend->moduleBase(L"jkchess_hd.exe", mi) && mi.base == fx.mainBase && mi.size == fx.mainSize,
              "moduleBase(jkchess_hd.exe) returns cached mainBase/mainSize");
        check(fx.backend->moduleBase(L"", mi) && mi.base == fx.mainBase, "moduleBase(L\"\") returns main module");
        check(fx.backend->moduleBase(nullptr, mi) && mi.base == fx.mainBase, "moduleBase(nullptr) returns main module");

        mi = {};
        check(fx.backend->moduleBase(L"ntdll.dll", mi) && mi.base == ntdllBase &&
                  mi.size == ntdllSize && mi.timeDateStamp == ntdllTds,
              "moduleBase(ntdll.dll) via PEB LDR returns base, size and exact TimeDateStamp");
        check(fx.backend->moduleBase(L"NTDLL.DLL", mi) && mi.base == ntdllBase && mi.timeDateStamp == ntdllTds,
              "moduleBase PEB LDR name comparison is case-insensitive");
        check(fx.backend->moduleBase(L"UnityPlayer.dll", mi) && mi.base == unityBase && mi.size == unitySize &&
                  mi.timeDateStamp == 0x11112222u,
              "moduleBase(UnityPlayer.dll) finds first LDR node with its own PE TimeDateStamp");
        check(!fx.backend->moduleBase(L"definitely_missing_module.dll", mi),
              "moduleBase returns false for module absent from LDR list");

        // Cycle guard: corrupt Flink into a cycle not containing head -> bounded walk, returns false quickly.
        fx.mem.putU64(0x50020000ULL + 0x00, 0x50010000ULL); // node2.Flink = node1
        const auto t0 = std::chrono::steady_clock::now();
        const bool cycRes = fx.backend->moduleBase(L"never_here.dll", mi);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0).count();
        check(!cycRes && elapsedMs < 5000, "moduleBase cycle guard terminates promptly on corrupted Flink cycle");
    }

    // processIdentity failure when target pinfo reports process gone.
    fx.host.setHandler([](const std::string& cmd, const std::string&) -> std::string {
        const auto a = splitArgs(cmd);
        if (a[0] == "status") return makeStatusRsp();
        if (a[0] == "pinfo") return "ERR pinfo ProcGetInfo failed: process exited\n";
        return "ERR unknown\n";
    });
    jcc::drv::ProcessIdentity id{};
    check(!fx.backend->processIdentity(id), "processIdentity returns false when pinfo reports target exited");

    fx.backend->close();
}

void testTimeoutAndOrphanResponses() {
    section("Timeouts and orphan late responses");

    // 3a. Non-responding host -> open() and leaseStatus() time out quickly, no hang.
    {
        FakeHost host;
        host.setHandler([](const std::string&, const std::string&) -> std::string {
            return std::string(); // never write .rsp
        });
        HostClientBackendConfig cfg;
        cfg.hostBaseDir = host.rootW();
        cfg.defaultTimeoutMs = 150;
        auto b = jcc::drv::createHostClientReadBackendWithConfig(cfg);

        auto t0 = std::chrono::steady_clock::now();
        const bool opened = b->open();
        const auto openMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
        check(!opened && openMs < 1000, "open() times out and returns false within 1s when host never responds");
        check(b->lastError().find("timeout after") != std::string::npos &&
                  b->lastError().find("start_driver_host.py") != std::string::npos,
              "open() timeout lastError mentions timeout and start_driver_host.py");

        t0 = std::chrono::steady_clock::now();
        const auto ls = b->leaseStatus();
        const auto lsMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0).count();
        check(!ls.queried && lsMs < 1000, "leaseStatus() returns queried=false within 1s on timeout");
        b->close();
    }

    // 3b. Late .rsp after timeout must never pollute subsequent or later commands (unique stems).
    {
        FakeHost host;
        std::atomic<int> mode{0}; // 0 = immediate normal; 1 = defer 350ms with decoy values; 2 = defer indefinitely
        host.setHandler([&](const std::string& cmdLine, const std::string& stem) -> std::string {
            const auto args = splitArgs(cmdLine);
            if (!args.empty() && args[0] == "status") {
                const int m = mode.load();
                if (m == 1) {
                    host.deferRsp(stem, makeStatusRsp(111111, 7), 350);
                    return std::string();
                }
                if (m == 2) {
                    return std::string(); // never respond
                }
            }
            return makeStatusRsp(4242, 0);
        });

        HostClientBackendConfig cfg;
        cfg.hostBaseDir = host.rootW();
        cfg.defaultTimeoutMs = 120;
        cfg.largeTimeoutMs = 500;
        auto b = jcc::drv::createHostClientReadBackendWithConfig(cfg);
        check(b->open(), "open() succeeds against responsive simulated host before late-response test");

        mode.store(1);
        auto t0 = std::chrono::steady_clock::now();
        const auto lsLate1 = b->leaseStatus();
        const auto ms1 = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0).count();
        check(!lsLate1.queried && ms1 < 1000, "slow command times out before deferred response arrives");

        mode.store(0);
        const auto lsFresh = b->leaseStatus();
        check(lsFresh.queried && lsFresh.remainingSeconds == 4242 && lsFresh.deducted == 0,
              "immediate next command returns fresh response, not the timed-out command's data");

        Sleep(450); // allow the 350ms deferred orphan .rsp to actually land on disk
        const size_t orphanRspCount = countDirEntries(host.workDir(), L".rsp");
        check(orphanRspCount >= 1, "late orphan .rsp really arrived on disk after client timeout");

        const auto lsAfterOrphanLanded = b->leaseStatus();
        check(lsAfterOrphanLanded.queried && lsAfterOrphanLanded.remainingSeconds == 4242 &&
                  lsAfterOrphanLanded.deducted == 0,
              "late orphan .rsp sitting on disk never pollutes later commands (stem uniqueness)");
        check(countDirEntries(host.workDir(), L".rsp") == orphanRspCount,
              "client neither consumed nor deleted files belonging to other (orphan) stems");

        b->close();
        host.stop();
        std::error_code ec;
        std::filesystem::remove_all(host.workDir().parent_path(), ec); // clean while still owned; destructor also safe
        check(!std::filesystem::exists(host.workDir().parent_path(), ec),
              "test temporary root directory removed cleanly with remove_all");
    }
}

} // namespace

int main(int, char**) {
    std::printf("jcc_read_backend_test (offline FakeHost file-queue tests)\n");
    std::fflush(stdout);

    testProcessStartTimeQuery();
    testOpenCloseListLeaseFind();
    testAttachAndProcessIdentity();
    testReadScatterAndModules();
    testTimeoutAndOrphanResponses();

    std::printf("\nSUMMARY: pass=%d fail=%d\n", g_pass, g_fail);
    std::fflush(stdout);
    return g_fail == 0 ? 0 : 1;
}
