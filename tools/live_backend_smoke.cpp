// Read-only smoke check for HostClientReadBackend against a caller-specified benign child PID.
// Never writes to target process. Returns 0 only when strict read matches expected bytes and
// partial-failure scatter semantics behave fail-closed.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "drv/read_backend.h"

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) {
        std::printf("usage: live_backend_smoke.exe <pid> <vaHex> <size> <expectedFile> [hostBaseDir]\n");
        return 2;
    }
    const uint32_t pid = static_cast<uint32_t>(std::wcstoul(argv[1], nullptr, 10));
    const uint64_t va = std::wcstoull(argv[2], nullptr, 0);
    const size_t size = static_cast<size_t>(std::wcstoull(argv[3], nullptr, 0));
    std::ifstream ef(argv[4], std::ios::binary);
    if (!ef || pid == 0 || size == 0) {
        std::printf("[FAIL] bad args / expected file unreadable\n");
        return 2;
    }
    std::vector<uint8_t> expected((std::istreambuf_iterator<char>(ef)), std::istreambuf_iterator<char>());

    std::unique_ptr<jcc::drv::IReadBackend> be = argc >= 6
        ? jcc::drv::createHostClientReadBackend(argv[5])
        : jcc::drv::createHostClientReadBackend();
    if (!be) {
        std::printf("[FAIL] createHostClientReadBackend returned null\n");
        return 1;
    }
    if (!be->open()) {
        std::printf("[FAIL] backend open: %s\n", be->lastError().c_str());
        return 1;
    }
    jcc::drv::LeaseStatus ls = be->leaseStatus();
    std::printf("[INFO] lease queried=%d init=%d conn=%d mem=%d remain=%llu points=%llu deducted=%llu\n",
                ls.queried, ls.driverInitialized, ls.connected, ls.memReady,
                (unsigned long long)ls.remainingSeconds, (unsigned long long)ls.balancePoints,
                (unsigned long long)ls.deducted);

    uint64_t st = 0;
    const bool haveSt = jcc::drv::queryProcessStartTimeFileTime(pid, st);
    if (!be->attach(pid, haveSt ? st : 0)) {
        std::printf("[FAIL] attach %u: %s\n", pid, be->lastError().c_str());
        return 1;
    }

    jcc::drv::ProcessIdentity id{};
    if (!be->processIdentity(id) || id.pid != pid || id.cr3 == 0) {
        std::printf("[FAIL] processIdentity pid=%u cr3=%llx err=%s\n", id.pid,
                    (unsigned long long)id.cr3, be->lastError().c_str());
        return 1;
    }
    std::printf("[INFO] identity pid=%u cr3=0x%llX startMatch=%d gaBase=0x%llX\n", id.pid,
                (unsigned long long)id.cr3, id.startTimeFileTime == st,
                (unsigned long long)id.gameAssemblyBase);

    std::vector<uint8_t> buf(size, 0);
    if (!be->read(va, buf.data(), buf.size())) {
        std::printf("[FAIL] read(%llu, %zu) failed: %s\n", (unsigned long long)va, size, be->lastError().c_str());
        return 1;
    }
    const size_t cmpLen = expected.size() < buf.size() ? expected.size() : buf.size();
    if (cmpLen != size || std::memcmp(buf.data(), expected.data(), size) != 0) {
        size_t firstBad = 0;
        while (firstBad < cmpLen && buf[firstBad] == expected[firstBad]) ++firstBad;
        std::printf("[FAIL] content mismatch at byte %zu (size=%zu expected=%zu)\n", firstBad, size, expected.size());
        return 1;
    }
    std::printf("[ OK ] strict read matched all %zu bytes\n", size);

    // Scatter with 3 items: valid start, invalid address 0x1 (must fail per-item), valid tail
    uint8_t b0[128]{}, bBad[64]{}, b2[128]{};
    jcc::drv::ScatterEntry entries[3] = {
        {va, b0, sizeof(b0), false},
        {0x1ULL, bBad, sizeof(bBad), false},
        {va + size - sizeof(b2), b2, sizeof(b2), false},
    };
    std::vector<jcc::drv::ScatterEntry> ev(entries, entries + 3);
    if (!be->readScatter(ev)) {
        std::printf("[FAIL] readScatter transport failed: %s\n", be->lastError().c_str());
        return 1;
    }
    if (!ev[0].ok || ev[1].ok || !ev[2].ok) {
        std::printf("[FAIL] per-item ok flags unexpected: %d %d %d\n", ev[0].ok, ev[1].ok, ev[2].ok);
        return 1;
    }
    if (std::memcmp(b0, expected.data(), sizeof(b0)) != 0 ||
        std::memcmp(b2, expected.data() + (size - sizeof(b2)), sizeof(b2)) != 0) {
        std::printf("[FAIL] scatter item content mismatch\n");
        return 1;
    }
    std::printf("[ OK ] scatter per-item isolation verified (valid ok, unmapped not ok)\n");

    const jcc::drv::BackendIoStats ios = be->ioStats();
    std::printf("[INFO] ioStats readCalls=%llu scatterCalls=%llu items=%llu/%llu bytes=%llu/%llu\n",
                (unsigned long long)ios.readCalls, (unsigned long long)ios.scatterCalls,
                (unsigned long long)ios.itemsOk, (unsigned long long)ios.itemsRequested,
                (unsigned long long)ios.bytesOk, (unsigned long long)ios.bytesRequested);
    be->close();
    std::printf("ALL PASS\n");
    return 0;
}
