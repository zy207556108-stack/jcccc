// Phase-0 probe: open the kernel driver, find the game process, attach, and
// report the module layout. Also the first real check that the SDK link works
// end to end.
//
//   jcc_probe.exe --list
//   jcc_probe.exe --name "GoldenSpatula.exe" --modules
//   jcc_probe.exe --pid 1234 --read 0x7FF600000000 64
//
// With --mock the probe runs against the mock driver on this process instead.
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "drv/drv_api.h"
#include "mem/mem.h"

namespace {

void usage() {
    std::printf(
        "usage: jcc_probe.exe [--mock] [--list] [--name IMAGE] [--pid PID]\n"
        "                     [--modules] [--read VA SIZE] [--key KEY]\n");
}

std::wstring widen(const std::string& text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
    return out;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);

    bool useMock = false;
    bool list = false;
    bool modules = false;
    std::wstring imageName;
    uint32_t pid = 0;
    uint64_t readVa = 0;
    size_t readSize = 0;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        auto next = [&](const wchar_t* what) -> const wchar_t* {
            if (i + 1 >= argc) {
                std::printf("missing value for %ls\n", what);
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == L"--mock") {
            useMock = true;
        } else if (arg == L"--list") {
            list = true;
        } else if (arg == L"--modules") {
            modules = true;
        } else if (arg == L"--name") {
            imageName = next(L"--name");
        } else if (arg == L"--pid") {
            pid = static_cast<uint32_t>(wcstoul(next(L"--pid"), nullptr, 0));
        } else if (arg == L"--read") {
            readVa = wcstoull(next(L"--read"), nullptr, 0);
            readSize = static_cast<size_t>(wcstoull(next(L"--read"), nullptr, 0));
        } else if (arg == L"--key") {
            SetEnvironmentVariableW(L"JCC_DRIVER_KEY", next(L"--key"));
        } else {
            usage();
            return 2;
        }
    }

    auto driver = useMock ? jcc::drv::createMockDriver() : jcc::drv::createSdkDriver();
    if (!driver->open()) {
        std::printf("[FAIL] driver open: %s\n", driver->lastError().c_str());
        return 1;
    }
    std::printf("[ OK ] driver open (%s)\n", useMock ? "mock" : "DEV_TAO_VM SDK");

    if (useMock) {
        pid = GetCurrentProcessId();
    }
    if (list) {
        const auto processes = driver->listProcesses();
        std::printf("[INFO] %zu processes\n", processes.size());
        for (const auto& p : processes) {
            std::printf("  %6u  %s\n", p.pid, p.imageName.c_str());
        }
    }

    if (pid == 0 && !imageName.empty()) {
        pid = driver->findProcess(imageName.c_str());
        if (pid == 0) {
            std::printf("[FAIL] process not found: %ls\n", imageName.c_str());
            return 1;
        }
    }
    if (pid == 0) {
        std::printf("[INFO] no process selected; use --pid or --name\n");
        return 0;
    }

    if (!driver->attach(pid)) {
        std::printf("[FAIL] attach %u: %s\n", pid, driver->lastError().c_str());
        return 1;
    }
    std::printf("[ OK ] attached PID %u\n", pid);

    uint64_t cr3 = 0;
    if (driver->processDirectoryTable(cr3)) {
        std::printf("[INFO] CR3 = 0x%llX\n", static_cast<unsigned long long>(cr3));
    }

    jcc::mem::Mem mem(*driver);

    if (modules) {
        const wchar_t* names[] = {L"GameAssembly.dll", L"UnityPlayer.dll", L"ntdll.dll"};
        for (const wchar_t* name : names) {
            jcc::drv::ModuleInfo info{};
            if (!driver->moduleBase(name, info)) continue;
            IMAGE_DOS_HEADER dos{};
            IMAGE_NT_HEADERS64 nt{};
            if (mem.read(info.base, dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
                mem.read(info.base + static_cast<uint64_t>(dos.e_lfanew), nt) &&
                nt.Signature == IMAGE_NT_SIGNATURE) {
                std::printf("[ OK ] %ls base=0x%llX size=0x%llX stamp=0x%08lX\n", name,
                            static_cast<unsigned long long>(info.base),
                            static_cast<unsigned long long>(info.size),
                            static_cast<unsigned long>(nt.FileHeader.TimeDateStamp));
            } else {
                std::printf("[FAIL] %ls base=0x%llX (header unreadable)\n", name,
                            static_cast<unsigned long long>(info.base));
            }
        }
    }

    if (readVa && readSize) {
        std::vector<uint8_t> buf(readSize);
        if (!mem.readRaw(readVa, buf.data(), buf.size())) {
            std::printf("[FAIL] read 0x%llX: %s\n", static_cast<unsigned long long>(readVa),
                        driver->lastError().c_str());
        } else {
            std::printf("[ OK ] read 0x%llX (%zu bytes):", static_cast<unsigned long long>(readVa),
                        readSize);
            for (size_t i = 0; i < buf.size() && i < 64; ++i) {
                std::printf("%s%02X", (i % 16 == 0) ? "\n  " : " ", buf[i]);
            }
            std::printf("\n");
        }
    }

    driver->close();
    return 0;
}
