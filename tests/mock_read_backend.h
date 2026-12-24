// Test-only in-memory IReadBackend fixture (NEVER linked into jcc_core_read or production binaries).
// Sparse 4KB-page address space: reads crossing into an unmapped page fail strictly (no silent zero-fill).
// Supports fault injection per address range, per scatter item, transport failure, and mutation hooks
// (e.g. simulate target state changing mid-read or between double-read passes).
#pragma once

#include <array>
#include <cstring>
#include <cwctype>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "drv/read_backend.h"

namespace jcc::test {

class MockReadBackend final : public drv::IReadBackend {
public:
    static constexpr size_t kPage = 4096;

    MockReadBackend() {
        identity_.pid = 4242;
        identity_.startTimeFileTime = 0x01DC000000000001ULL;
        identity_.cr3 = 0x2ED5B3000ULL;
        identity_.peb = 0x12345000ULL;
        identity_.gameAssemblyBase = 0x7FF900000000ULL;
        identity_.gameAssemblySize = 0x11030000ULL;
        identity_.mainModuleBase = 0x7FF700000000ULL;
        identity_.mainModuleSize = 0x200000ULL;
        modules_[L"gameassembly.dll"] = {identity_.gameAssemblyBase, identity_.gameAssemblySize, 0x65A00001u};
        modules_[L""] = {identity_.mainModuleBase, identity_.mainModuleSize, 0x65A00002u};
        lease_.queried = true;
        lease_.driverInitialized = true;
        lease_.connected = true;
        lease_.memReady = true;
        lease_.authState = 1;
        lease_.remainingSeconds = 80000;
        lease_.expiresAtUnix = 1798134271ULL;
        lease_.balancePoints = 6;
    }

    // --- fixture construction helpers ---
    void mapPages(uint64_t va, size_t size) {
        const uint64_t first = va & ~(kPage - 1);
        const uint64_t last = (va + size + kPage - 1) & ~(kPage - 1);
        for (uint64_t p = first; p < last; p += kPage) {
            if (pages_.find(p) == pages_.end()) pages_[p] = std::array<uint8_t, kPage>{};
        }
    }

    void writeBytes(uint64_t va, const void* src, size_t size) {
        mapPages(va, size);
        const auto* s = static_cast<const uint8_t*>(src);
        for (size_t i = 0; i < size; ++i) {
            const uint64_t addr = va + i;
            pages_[addr & ~(kPage - 1)][addr & (kPage - 1)] = s[i];
        }
    }

    template <typename T>
    void put(uint64_t va, const T& v) { writeBytes(va, &v, sizeof(T)); }
    void putU8(uint64_t va, uint8_t v) { writeBytes(va, &v, 1); }
    void putU16(uint64_t va, uint16_t v) { writeBytes(va, &v, 2); }
    void putI16(uint64_t va, int16_t v) { writeBytes(va, &v, 2); }
    void putU32(uint64_t va, uint32_t v) { writeBytes(va, &v, 4); }
    void putI32(uint64_t va, int32_t v) { writeBytes(va, &v, 4); }
    void putU64(uint64_t va, uint64_t v) { writeBytes(va, &v, 8); }

    void putCString(uint64_t va, const std::string& s) {
        writeBytes(va, s.c_str(), s.size() + 1);
    }

    void putIl2CppString(uint64_t objVa, const std::wstring& w) {
        putU64(objVa, fakeStringKlass); // optional klass marker
        const int32_t len = static_cast<int32_t>(w.size());
        putI32(objVa + 0x10, len);
        for (size_t i = 0; i < w.size(); ++i) {
            uint16_t ch = static_cast<uint16_t>(w[i]);
            putU16(objVa + 0x14 + i * 2, ch);
        }
    }

    template <typename T>
    T get(uint64_t va) const {
        T out{};
        readBytesDirect(va, &out, sizeof(T));
        return out;
    }

    bool isMapped(uint64_t va, size_t size) const {
        for (size_t done = 0; done < size; ) {
            const uint64_t addr = va + done;
            const uint64_t pageBase = addr & ~(kPage - 1);
            if (pages_.find(pageBase) == pages_.end()) return false;
            const size_t inPage = static_cast<size_t>(addr & (kPage - 1));
            const size_t chunk = (kPage - inPage < size - done) ? (kPage - inPage) : (size - done);
            done += chunk;
        }
        return true;
    }

    // --- fault injection controls ---
    void addFailRange(uint64_t lo, uint64_t hiExclusive) { failRanges_.emplace_back(lo, hiExclusive); }
    void clearFailRanges() { failRanges_.clear(); }

    // --- identity / module / lease setters ---
    drv::ProcessIdentity identity_;
    std::map<std::wstring, drv::ReadModuleInfo> modules_;
    drv::LeaseStatus lease_;
    bool transportFailAll = false;
    bool processGone = false;
    bool open_ = false;
    bool attached_ = false;
    uint32_t attachedPid_ = 0;
    uint64_t failAttachWithExpectedStartTime = 0; // when nonzero, attach fails if expectedStartTime mismatches
    bool enforceExpectedStartTime = true;
    std::wstring selfImageName = L"mock_target.exe";
    std::vector<drv::ProcessInfoEntry> listedProcesses;
    uint64_t fakeStringKlass = 0xF0F0F0F000ULL;
    uint64_t classCachePtrVa = 0x7FF900000000ULL + 0xB0C97E8ULL;

    // Hooks
    std::function<void()> onBeforeAnyRead;                      // called before servicing a read/scatter batch
    std::function<bool(uint64_t, size_t)> scatterItemFailHook;  // return true -> that item gets ok=false
    std::function<void()> onScatterBatch;                       // called after a scatter batch completes

    bool open() override { open_ = true; return true; }
    void close() override { open_ = false; attached_ = false; attachedPid_ = 0; }
    bool isOpen() const override { return open_; }

    uint32_t findProcess(const wchar_t* imageName) override {
        if (!open_ || processGone || !imageName) return 0;
        std::wstring want(imageName);
        for (auto& ch : want) ch = static_cast<wchar_t>(std::towlower(ch));
        std::wstring self = selfImageName;
        for (auto& ch : self) ch = static_cast<wchar_t>(std::towlower(ch));
        return want == self ? identity_.pid : 0;
    }

    std::vector<drv::ProcessInfoEntry> listProcesses() override {
        if (!open_) return {};
        if (!listedProcesses.empty()) return listedProcesses;
        if (processGone) return {};
        return {{identity_.pid, 100, "mock_target.exe"}};
    }

    bool attach(uint32_t pid, uint64_t expectedStartTime = 0) override {
        if (!open_ || processGone || pid != identity_.pid || pid == 0) return false;
        if (enforceExpectedStartTime && expectedStartTime != 0 && expectedStartTime != identity_.startTimeFileTime) return false;
        attached_ = true;
        attachedPid_ = pid;
        return true;
    }

    uint32_t attachedPid() const override { return attachedPid_; }

    bool processIdentity(drv::ProcessIdentity& out) override {
        if (!open_ || !attached_ || processGone || attachedPid_ != identity_.pid) return false;
        out = identity_;
        return true;
    }

    bool moduleBase(const wchar_t* moduleName, drv::ReadModuleInfo& out) override {
        if (!open_ || !attached_ || processGone) return false;
        std::wstring key = moduleName ? moduleName : L"";
        for (auto& ch : key) ch = static_cast<wchar_t>(std::towlower(ch));
        const auto it = modules_.find(key);
        if (it == modules_.end()) return false;
        out = it->second;
        return true;
    }

    bool read(uint64_t va, void* dst, size_t size) override {
        ++stats_.readCalls;
        stats_.bytesRequested += size;
        if (transportFailAll) return false;
        if (onBeforeAnyRead) onBeforeAnyRead();
        if (!open_ || !dst || size == 0 || !isMapped(va, size)) return false;
        if (inFailRange(va, size)) return false;
        readBytesDirect(va, dst, size);
        ++stats_.itemsRequested;
        ++stats_.itemsOk;
        stats_.bytesOk += size;
        return true;
    }

    bool readScatter(std::vector<drv::ScatterEntry>& entries) override {
        ++stats_.scatterCalls;
        stats_.itemsRequested += entries.size();
        for (const auto& e : entries) stats_.bytesRequested += e.size;
        if (transportFailAll) return false;
        if (onBeforeAnyRead) onBeforeAnyRead();
        for (auto& e : entries) {
            e.ok = false;
            if (!open_ || e.size == 0) { e.ok = (e.size == 0); continue; }
            if (!dstPtrValid(e.dst)) continue;
            if (!isMapped(e.va, e.size) || inFailRange(e.va, e.size)) continue;
            if (scatterItemFailHook && scatterItemFailHook(e.va, e.size)) continue;
            readBytesDirect(e.va, e.dst, e.size);
            e.ok = true;
            ++stats_.itemsOk;
            stats_.bytesOk += e.size;
        }
        if (onScatterBatch) onScatterBatch();
        return true;
    }

    drv::LeaseStatus leaseStatus() override { return lease_; }
    drv::BackendIoStats ioStats() const override { return stats_; }
    std::string lastError() const override { return lastError_; }

private:
    std::unordered_map<uint64_t, std::array<uint8_t, kPage>> pages_;
    std::vector<std::pair<uint64_t, uint64_t>> failRanges_;
    drv::BackendIoStats stats_{};
    std::string lastError_;

    static bool dstPtrValid(const void* p) { return p != nullptr; }

    bool inFailRange(uint64_t va, size_t size) const {
        const uint64_t end = va + size;
        for (const auto& r : failRanges_) {
            if (va < r.second && end > r.first) return true;
        }
        return false;
    }

    void readBytesDirect(uint64_t va, void* dst, size_t size) const {
        auto* d = static_cast<uint8_t*>(dst);
        for (size_t i = 0; i < size; ++i) {
            const uint64_t addr = va + i;
            const auto it = pages_.find(addr & ~(kPage - 1));
            if (it == pages_.end()) { d[i] = 0; continue; }
            d[i] = it->second[addr & (kPage - 1)];
        }
    }
};

} // namespace jcc::test
