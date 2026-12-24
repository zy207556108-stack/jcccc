#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "drv/read_backend.h"

namespace jcc::drv {

// Read-only process creation time via NtQuerySystemInformation(SystemProcessInformation).
// Opens NO handle to any process (no target-process handle API is used at all).
//
// x64 SYSTEM_PROCESS_INFORMATION byte layout (verified at runtime on this machine against
// GetProcessTimes(GetCurrentProcess()) CreateTime FILETIME and GetCurrentProcessId()):
//   +0x00  ULONG          NextEntryOffset
//   +0x04  ULONG          NumberOfThreads
//   +0x08  LARGE_INTEGER  WorkingSetPrivateSize
//   +0x10  ULONG          HardFaultCount
//   +0x14  ULONG          NumberOfThreadsHighWatermark
//   +0x18  ULONGLONG      CycleTime
//   +0x20  LARGE_INTEGER  CreateTime            (int64 100ns FILETIME UTC ticks)
//   +0x28  LARGE_INTEGER  UserTime
//   +0x30  LARGE_INTEGER  KernelTime
//   +0x38  UNICODE_STRING ImageName             (16 bytes on x64)
//   +0x48  LONG           BasePriority          (4 bytes + 4 bytes padding)
//   +0x50  HANDLE         UniqueProcessId       (8 bytes)
//   +0x58  HANDLE         InheritedFromUniqueProcessId
// All fields are read with memcpy from raw byte offsets to avoid alignment/packing assumptions.
bool queryProcessStartTimeFileTime(uint32_t pid, uint64_t& startTimeOut) {
    startTimeOut = 0;
    static_assert(sizeof(void*) == 8, "x64 SYSTEM_PROCESS_INFORMATION offsets require 64-bit build");

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;

    using NtQsiFn = long (__stdcall*)(unsigned long, void*, unsigned long, unsigned long*);
    auto ntQsi = reinterpret_cast<NtQsiFn>(GetProcAddress(ntdll, "NtQuerySystemInformation"));
    if (!ntQsi) return false;

    constexpr unsigned long kSystemProcessInformation = 5UL;
    constexpr unsigned long kStatusInfoLengthMismatch = 0xC0000004UL;
    constexpr unsigned long kStatusBufferTooSmall = 0xC0000023UL;
    constexpr size_t kInitialBufSize = 1024u * 1024u;
    constexpr size_t kMaxBufSize = 64u * 1024u * 1024u;

    std::vector<uint8_t> buffer;
    size_t bufSize = kInitialBufSize;
    unsigned long returnedLen = 0;
    for (;;) {
        buffer.resize(bufSize);
        returnedLen = 0;
        const long status = ntQsi(kSystemProcessInformation, buffer.data(),
                                  static_cast<unsigned long>(buffer.size()), &returnedLen);
        if (status == 0) break;
        const unsigned long ustatus = static_cast<unsigned long>(status);
        if ((ustatus == kStatusInfoLengthMismatch || ustatus == kStatusBufferTooSmall) && bufSize < kMaxBufSize) {
            bufSize *= 2;
            if (bufSize > kMaxBufSize) bufSize = kMaxBufSize;
            continue;
        }
        return false;
    }

    const size_t limit = (returnedLen == 0 || static_cast<size_t>(returnedLen) > buffer.size())
                             ? buffer.size()
                             : static_cast<size_t>(returnedLen);

    size_t pos = 0;
    while (pos + 0x60 <= limit) {
        uint32_t nextOffset = 0;
        int64_t createTime = 0;
        uint64_t uniquePid = 0;
        std::memcpy(&nextOffset, buffer.data() + pos + 0x00, sizeof(nextOffset));
        std::memcpy(&createTime, buffer.data() + pos + 0x20, sizeof(createTime));
        std::memcpy(&uniquePid, buffer.data() + pos + 0x50, sizeof(uniquePid));

        if (uniquePid == static_cast<uint64_t>(pid)) {
            if (createTime <= 0) return false;
            startTimeOut = static_cast<uint64_t>(createTime);
            return true;
        }
        if (nextOffset == 0) break;
        if (nextOffset < 0x60u) return false;
        pos += static_cast<size_t>(nextOffset);
    }
    return false;
}

} // namespace jcc::drv
