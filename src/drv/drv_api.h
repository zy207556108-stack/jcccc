// Driver contract. Everything above this file talks to jcc::drv::Driver only,
// so integrating an SDK means implementing this interface in drv_sdk.cpp and
// touching nothing else.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace jcc::drv {

struct ModuleInfo {
    uint64_t base = 0;
    uint64_t size = 0;
};

struct ProcessEntry {
    uint32_t pid = 0;
    std::string imageName; // UTF-8
};

class Driver {
public:
    virtual ~Driver() = default;

    // Device lifetime.
    virtual bool open() = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;

    // Target process. findProcess returns 0 when no match exists.
    virtual uint32_t findProcess(const wchar_t* imageName) = 0;
    virtual bool attach(uint32_t pid) = 0;
    virtual uint32_t pid() const = 0;
    virtual std::vector<ProcessEntry> listProcesses() { return {}; }

    // Module of the attached process; nullptr asks for the main image.
    virtual bool moduleBase(const wchar_t* moduleName, ModuleInfo& out) = 0;

    // Virtual-address access in the attached process. A call either transfers
    // the whole range or reports failure; callers never see partial reads.
    virtual bool read(uint64_t va, void* dst, size_t size) = 0;
    virtual bool write(uint64_t va, const void* src, size_t size) = 0;

    // Optional physical path, used when the virtual path is blocked. The
    // defaults report "unsupported", so a virtual-only SDK needs no changes.
    virtual bool processDirectoryTable(uint64_t& cr3) { (void)cr3; return false; }
    virtual bool readPhysical(uint64_t pa, void* dst, size_t size) { (void)pa; (void)dst; (void)size; return false; }
    virtual bool writePhysical(uint64_t pa, const void* src, size_t size) { (void)pa; (void)src; (void)size; return false; }

    // Human-readable reason for the last failed call. Optional.
    virtual std::string lastError() const { return {}; }
};

// Real kernel driver. Uses the DEV_TAO_VM SDK when linked in (JCC_WITH_SDK),
// otherwise reports unavailable.
std::unique_ptr<Driver> createSdkDriver();

// Reads and writes this process, so upper layers can be tested without a driver.
std::unique_ptr<Driver> createMockDriver();

} // namespace jcc::drv
