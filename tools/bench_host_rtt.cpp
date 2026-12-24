// Read-only HostClientReadBackend round-trip latency benchmark against a caller-specified
// benign process (e.g. a self-spawned python child that allocates a known buffer).
// Usage: bench_host_rtt <pid> <vaHex> [iterations=60]
// Never writes to target process; prints one JSON object on stdout.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#include "drv/read_backend.h"

static double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct StatLine {
    double avg = 0, p50 = 0, p95 = 0, minv = 0, maxv = 0;
};

static StatLine makeStat(std::vector<double> v) {
    StatLine s{};
    if (v.empty()) return s;
    std::sort(v.begin(), v.end());
    s.avg = std::accumulate(v.begin(), v.end(), 0.0) / v.size();
    s.p50 = v[v.size() / 2];
    s.p95 = v[static_cast<size_t>(v.size() * 0.95)];
    s.minv = v.front();
    s.maxv = v.back();
    return s;
}

static void printStat(const char* key, const StatLine& s, bool last) {
    std::printf("  \"%s\": {\"avgMs\": %.3f, \"p50Ms\": %.3f, \"p95Ms\": %.3f, \"minMs\": %.3f, \"maxMs\": %.3f}%s\n",
                key, s.avg, s.p50, s.p95, s.minv, s.maxv, last ? "" : ",");
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: bench_host_rtt <pid> <vaHex> [iterations=60]\n");
        return 2;
    }
    const uint32_t pid = static_cast<uint32_t>(std::wcstoul(argv[1], nullptr, 10));
    const uint64_t va = std::wcstoull(argv[2], nullptr, 0);
    const int iters = argc >= 4 ? std::max(20, _wtoi(argv[3])) : 60;

    HANDLE hWake = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\JccDrvHostInboxEvent");
    const bool canSignalWake = (hWake != nullptr) && (SetEvent(hWake) != 0);
    if (hWake) CloseHandle(hWake);

    auto be = jcc::drv::createHostClientReadBackend();
    if (!be || !be->open()) {
        std::printf("{\"ok\": false, \"error\": \"backend open failed\"}\n");
        return 1;
    }
    uint64_t st = 0;
    jcc::drv::queryProcessStartTimeFileTime(pid, st);
    if (!be->attach(pid, st)) {
        std::printf("{\"ok\": false, \"error\": \"attach failed\"}\n");
        return 1;
    }

    std::vector<double> tId, tS1, tS23;
    for (int i = 0; i < iters; ++i) {
        jcc::drv::ProcessIdentity id{};
        uint8_t bufs[23][64]{};
        std::vector<jcc::drv::ScatterEntry> e1 = {{va, bufs[0], 64, false}};
        std::vector<jcc::drv::ScatterEntry> e23;
        for (int k = 0; k < 23; ++k) e23.push_back({va + k * 64, bufs[k], 64, false});

        const double a0 = nowMs();
        const bool okId = be->processIdentity(id);
        const double a1 = nowMs();
        const bool ok1 = be->readScatter(e1);
        const double a2 = nowMs();
        const bool ok23 = be->readScatter(e23);
        const double a3 = nowMs();

        if (i >= 10 && okId && ok1 && ok23) {
            tId.push_back(a1 - a0);
            tS1.push_back(a2 - a1);
            tS23.push_back(a3 - a2);
        }
    }
    be->close();

    std::printf("{\n  \"ok\": true,\n  \"benchPid\": %u,\n  \"canSignalHostWakeEvent\": %s,\n  \"samples\": %zu,\n",
                GetCurrentProcessId(), canSignalWake ? "true" : "false", tId.size());
    printStat("processIdentity", makeStat(tId), false);
    printStat("readScatter_1x64B", makeStat(tS1), false);
    printStat("readScatter_23x64B", makeStat(tS23), true);
    std::printf("}\n");
    return tId.empty() ? 1 : 0;
}
