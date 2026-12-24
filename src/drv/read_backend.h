// Narrow read-only memory backend contract (ADR-007, docs/00 section 3.1).
// Exposes ONLY read capabilities: no write, no writePhysical, no inject/APC/remote-thread, no EPT.
// Production game/il2cpp/app modules depend on IReadBackend only and link jcc_core_read (no SDK .lib).
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace jcc::drv {

inline constexpr uint64_t kMinUserVa = 0x10000ULL;
inline constexpr uint64_t kMaxUserVaExclusive = 0x0000800000000000ULL;
inline bool isUserVa(uint64_t va) noexcept { return va >= kMinUserVa && va < kMaxUserVaExclusive; }
inline bool isAlignedUserPtr(uint64_t p) noexcept { return isUserVa(p) && (p & 7ULL) == 0; }

inline uint64_t steadyNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct ReadModuleInfo {
    uint64_t base = 0;
    uint64_t size = 0;
    uint32_t timeDateStamp = 0;
};

struct ProcessIdentity {
    uint32_t pid = 0;
    uint64_t startTimeFileTime = 0; // Windows FILETIME 100ns UTC ticks; 0 if unknown
    uint64_t cr3 = 0;
    uint64_t peb = 0;
    uint64_t mainModuleBase = 0;
    uint64_t mainModuleSize = 0;
    uint64_t gameAssemblyBase = 0;
    uint64_t gameAssemblySize = 0;
};

struct ProcessInfoEntry {
    uint32_t pid = 0;
    uint32_t parentPid = 0;
    std::string imageName; // UTF-8
};

struct ScatterEntry {
    uint64_t va = 0;
    void* dst = nullptr;
    size_t size = 0;      // 0 -> ok=true trivially; sizes > 65536 are chunked by backend transparently
    bool ok = false;      // OUT: true iff exact [va, va+size) was read without partial/zero-fill fabrication
};

struct LeaseStatus {
    bool queried = false;
    bool driverInitialized = false;
    bool connected = false;
    bool memReady = false;
    uint32_t authState = 0;
    uint64_t remainingSeconds = 0;
    uint64_t expiresAtUnix = 0;
    uint64_t balancePoints = 0;
    uint64_t deducted = 0;
};

struct BackendIoStats {
    uint64_t readCalls = 0;
    uint64_t scatterCalls = 0;
    uint64_t itemsRequested = 0;
    uint64_t itemsOk = 0;
    uint64_t bytesRequested = 0;
    uint64_t bytesOk = 0;
};

// Process creation time via NtQuerySystemInformation(SystemProcessInformation):
// read-only system query that opens NO handle to the target process.
// Returns false when pid is not found or query fails.
bool queryProcessStartTimeFileTime(uint32_t pid, uint64_t& startTimeOut);

class IReadBackend {
public:
    virtual ~IReadBackend() = default;

    virtual bool open() = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;

    // Read-only process discovery. findProcess returns 0 when not found.
    virtual uint32_t findProcess(const wchar_t* imageName) = 0;
    virtual std::vector<ProcessInfoEntry> listProcesses() = 0;

    // Bind to target process. When expectedStartTime != 0 it must match the live process StartTime
    // (protects against PID reuse). Implementations serialize context switching + reads internally.
    virtual bool attach(uint32_t pid, uint64_t expectedStartTime = 0) = 0;
    virtual uint32_t attachedPid() const = 0;

    // Live identity of currently attached process (refresh CR3 from target; fail when process changed/gone).
    virtual bool processIdentity(ProcessIdentity& out) = 0;
    virtual bool moduleBase(const wchar_t* moduleName, ReadModuleInfo& out) = 0;

    // Strict contiguous read: true ONLY when every byte in [va, va+size) succeeded.
    virtual bool read(uint64_t va, void* dst, size_t size) = 0;
    // Batch read: returns false on transport-level failure; per-item outcome is in entry.ok.
    // Items with entry.ok == false may contain undefined/zero buffer and MUST be discarded by caller.
    virtual bool readScatter(std::vector<ScatterEntry>& entries) = 0;

    virtual LeaseStatus leaseStatus() { return {}; }
    virtual BackendIoStats ioStats() const { return {}; }
    virtual std::string lastError() const { return {}; }
};

struct HostClientBackendConfig {
    std::wstring hostBaseDir = L"D:\\jcc\\build\\drv_host";
    uint32_t defaultTimeoutMs = 15000;
    uint32_t largeTimeoutMs = 90000;
    uint64_t largeRequestBytes = 262144; // above this use largeTimeoutMs
};

// Resident jcc_drv_host file-queue client:
// - spawns NO subprocess, links NO SDK static library, opens NO handle to target process;
// - uses pid-scoped read-only host commands (pinfo / rscatter) so concurrent attach by other tools
//   cannot silently redirect reads to a different PID;
// - reassembles >64KB items from <=64KB wire pieces and verifies per-item ok flags strictly.
std::unique_ptr<IReadBackend> createHostClientReadBackend(const wchar_t* hostBaseDir = nullptr);
std::unique_ptr<IReadBackend> createHostClientReadBackendWithConfig(const HostClientBackendConfig& cfg);

} // namespace jcc::drv
