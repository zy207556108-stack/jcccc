#define NOMINMAX
#include <windows.h>

#pragma warning(push)
#pragma warning(disable : 4201 4244 4267 4459 4702 4996)
#include "cvm_sdk.h"
#include "cvm_obf_str.h"
#pragma warning(pop)

#if defined(JCC_WITH_INLINE_SDK_KEY) && __has_include("drv/sdk_key.h")
#include "drv/sdk_key.h"
#define JCC_HAS_INLINE_SDK_KEY 1
#else
#define JCC_HAS_INLINE_SDK_KEY 0
#endif
#ifndef JCC_DRIVER_KEY_ENV
#define JCC_DRIVER_KEY_ENV L"JCC_DRIVER_KEY"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

static CVM_CONTEXT g_ctx{};
static CVM_AUTH_INFO g_auth{};
static bool g_initialized = false;
static uint32_t g_attachedPid = 0;
static uint64_t g_cr3 = 0, g_peb = 0;
static uint64_t g_gaBase = 0, g_gaSize = 0;
static uint64_t g_mainBase = 0, g_mainSize = 0;
static uint32_t g_modCachePid = 0;
static uint64_t g_modCacheCr3 = 0;
static std::string g_lastDetail;
static std::string g_baseDir = R"(D:\jcc\build\drv_host)";
static std::string g_progressPath;

static void logMsg(const std::string& s) {
    std::string line = s + "\n";
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
    if (!g_progressPath.empty()) {
        std::ofstream pf(g_progressPath, std::ios::app | std::ios::binary);
        pf << line;
    }
}

static std::string hexU(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(b);
}

static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

static std::string ansiToUtf8(const char* s) {
    if (!s) return {};
    int len = 0;
    while (len < CVM_PROCESS_NAME_MAX && s[len]) ++len;
    if (len == 0) return {};
    for (UINT cp : {CP_UTF8, CP_ACP}) {
        int n = MultiByteToWideChar(cp, 0, s, len, nullptr, 0);
        if (n <= 0) continue;
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(cp, 0, s, len, w.data(), n);
        return wideToUtf8(w);
    }
    return std::string(s, s + len);
}

static std::string stStr(CVM_STATUS st) {
    const char* n = CvmStatusToString(st);
    std::string s = n ? n : "CVM_STATUS";
    return s + "(" + hexU(static_cast<unsigned long>(st)) + ")";
}

static std::string sdkErr() {
    char buf[1024] = {0};
    CvmSdkGetLastError(buf, sizeof(buf));
    return std::string(buf);
}

static std::string csvField(const std::string& s) {
    bool q = s.find_first_of(",\"\r\n") != std::string::npos;
    if (!q) return s;
    std::string out = "\"";
    for (char c : s) {
        if (c == '"') out += "\"\"";
        else if (c != '\r' && c != '\n') out += c;
    }
    out += '"';
    return out;
}

static bool isUserPtr(uint64_t p) {
    return p >= 0x10000ULL && p < 0x0000800000000000ULL;
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::vector<std::string> splitArgs(const std::string& line) {
    std::vector<std::string> out;
    std::string cur;
    bool inQ = false;
    for (char c : line) {
        if (c == '"') { inQ = !inQ; continue; }
        if ((c == ' ' || c == '\t') && !inQ) {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static uint64_t parseU64(const std::string& s, uint64_t def = 0) {
    if (s.empty()) return def;
    try { return std::stoull(s, nullptr, 0); } catch (...) { return def; }
}

static bool writeFile(const std::string& path, const void* data, size_t size) {
    std::error_code ec;
    fs::path p(path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    if (size) f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(f);
}

static bool writeText(const std::string& path, const std::string& text) {
    return writeFile(path, text.data(), text.size());
}

static bool writeFileAtomic(const std::string& path, const void* data, size_t size) {
    const std::string tmp = path + ".tmp";
    if (!writeFile(tmp, data, size)) {
        std::error_code ec;
        fs::remove(tmp, ec);
        return false;
    }
    if (MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) == 0) {
        std::error_code ec;
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

static bool writeTextAtomic(const std::string& path, const std::string& text) {
    return writeFileAtomic(path, text.data(), text.size());
}

static void wipeString(std::string& s) {
    if (!s.empty()) SecureZeroMemory(s.data(), s.size());
    s.clear();
    s.shrink_to_fit();
}

static bool loadKeyFromFile(const std::wstring& path, std::string& key) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[4096] = {0};
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr);
    CloseHandle(h);
    if (!ok || got == 0) {
        SecureZeroMemory(buf, sizeof(buf));
        return false;
    }
    std::string content(buf, static_cast<size_t>(got));
    SecureZeroMemory(buf, sizeof(buf));
    size_t first = content.find_first_not_of(" \t\r\n");
    size_t last = std::string::npos;
    if (first != std::string::npos) {
        size_t end = content.find_first_of(" \t\r\n", first);
        last = (end == std::string::npos) ? content.size() : end;
    }
    if (first != std::string::npos) key = content.substr(first, last - first);
    wipeString(content);
    if (key.size() < 1 || key.size() > 128) {
        wipeString(key);
        return false;
    }
    return true;
}

static bool loadKeyToBuffer(char (&out)[160]) {
    std::memset(out, 0, sizeof(out));
    wchar_t envVal[512] = {0};
    DWORD n = GetEnvironmentVariableW(JCC_DRIVER_KEY_ENV, envVal, static_cast<DWORD>(std::size(envVal)));
    std::string key;
    if (n > 0 && n < std::size(envVal)) {
        int needed = WideCharToMultiByte(CP_UTF8, 0, envVal, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
        if (needed > 0) {
            std::string candidate(static_cast<size_t>(needed), '\0');
            WideCharToMultiByte(CP_UTF8, 0, envVal, static_cast<int>(n), candidate.data(), needed, nullptr, nullptr);
            SecureZeroMemory(envVal, sizeof(envVal));
            SetEnvironmentVariableW(JCC_DRIVER_KEY_ENV, nullptr);
            if (candidate.size() <= 128) {
                key = std::move(candidate);
                wipeString(candidate);
                strncpy_s(out, sizeof(out), key.c_str(), _TRUNCATE);
                wipeString(key);
                return true;
            }
            wipeString(candidate);
        } else {
            SecureZeroMemory(envVal, sizeof(envVal));
            SetEnvironmentVariableW(JCC_DRIVER_KEY_ENV, nullptr);
        }
    } else {
        SecureZeroMemory(envVal, sizeof(envVal));
    }

    wchar_t fileEnv[1024] = {0};
    DWORD fn = GetEnvironmentVariableW(L"JCC_DRIVER_KEY_FILE", fileEnv, static_cast<DWORD>(std::size(fileEnv)));
    std::wstring keyFile;
    if (fn > 0 && fn < std::size(fileEnv)) keyFile.assign(fileEnv, fn);
    SecureZeroMemory(fileEnv, sizeof(fileEnv));
    if (keyFile.empty()) keyFile = utf8ToWide(g_baseDir + "\\driver_key.txt");
    bool fileOk = loadKeyFromFile(keyFile, key);
    SecureZeroMemory(keyFile.data(), keyFile.size() * sizeof(wchar_t));
    keyFile.clear();
    if (fileOk) {
        strncpy_s(out, sizeof(out), key.c_str(), _TRUNCATE);
        wipeString(key);
        return true;
    }

#if JCC_HAS_INLINE_SDK_KEY
    key = CVM_OBF_A(JCC_SAMPLE_DRIVER_KEY);
    if (!key.empty()) {
        strncpy_s(out, sizeof(out), key.c_str(), _TRUNCATE);
        wipeString(key);
        return true;
    }
    wipeString(key);
#endif
    return false;
}

static std::string initDriverNow() {
    if (g_initialized && g_ctx.Connected) return "OK already initialized\n";
    std::memset(&g_ctx, 0, sizeof(g_ctx));
    std::memset(&g_auth, 0, sizeof(g_auth));
    char keyBuf[160];
    if (!loadKeyToBuffer(keyBuf)) return "ERR no driver key: set JCC_DRIVER_KEY env or provide driver_key.txt (or JCC_DRIVER_KEY_FILE)\n";
    logMsg("[drv_host] Calling CvmSdkInitializeAndWipeKey (cloud auth + driver download + load)...");
    CVM_STATUS st = CvmSdkInitializeAndWipeKey(&g_ctx, keyBuf, &g_auth);
    SecureZeroMemory(keyBuf, sizeof(keyBuf));
    if (st != CVM_SUCCESS) {
        g_lastDetail = stStr(st) + " detail=" + sdkErr();
        logMsg("[drv_host] SDK init FAILED: " + g_lastDetail);
        return "ERR init failed: " + g_lastDetail + "\n";
    }
    g_initialized = true;
    wchar_t aux[260] = {0};
    ULONG auxLen = CvmGetAuxServiceName(aux, 260);
    logMsg("[drv_host] SDK init OK. Connected=" + std::to_string(g_ctx.Connected) +
           " MemReady=" + std::to_string(g_ctx.MemReady) +
           " VirtEnabled=" + std::to_string(g_ctx.VirtEnabled) +
           " auth.State=" + std::to_string(g_auth.State) +
           " RemainingSeconds=" + std::to_string(g_auth.RemainingSeconds) +
           " auxSvcCount=" + std::to_string(auxLen) + " auxSvc=" + wideToUtf8(aux));
    return "OK driver initialized and kept resident by this host\n";
}

static bool ensureTarget() {
    if (!g_initialized || !g_ctx.Connected || g_attachedPid == 0) return false;
    if (g_ctx.TargetProcessId != g_attachedPid) {
        CVM_STATUS st = CvmMemSetProcess(&g_ctx, g_attachedPid);
        if (st != CVM_SUCCESS) {
            g_lastDetail = "CvmMemSetProcess(" + std::to_string(g_attachedPid) + ") failed " + stStr(st);
            return false;
        }
    }
    return true;
}

static bool readExact(uint64_t va, void* dst, size_t size) {
    if (!ensureTarget()) return false;
    auto* p = static_cast<uint8_t*>(dst);
    size_t done = 0;
    while (done < size) {
        size_t chunk = std::min<size_t>(size - done, 4u * 1024u * 1024u);
        CVM_STATUS st = CvmMemReadVirtual(&g_ctx, va + done, p + done, static_cast<ULONG>(chunk));
        if (st != CVM_SUCCESS) {
            g_lastDetail = "read fail va=" + hexU(va + done) + " size=" + std::to_string(chunk) + " st=" + stStr(st);
            return false;
        }
        done += chunk;
    }
    return true;
}

static bool readBlock(uint64_t va, size_t size, std::vector<uint8_t>& out) {
    out.resize(size);
    return readExact(va, out.data(), size);
}

template <typename T>
static bool readVal(uint64_t va, T& out) {
    return readExact(va, &out, sizeof(T));
}

static std::string readCString(uint64_t va, size_t maxLen = 128) {
    if (!isUserPtr(va)) return {};
    size_t pageLeft = 0x1000ULL - (va & 0xFFFULL);
    size_t n = std::min<size_t>(std::min<size_t>(maxLen, 256), pageLeft);
    uint8_t buf[256];
    if (n == 0 || !readExact(va, buf, n)) return {};
    size_t len = 0;
    while (len < n && buf[len] != 0) {
        unsigned char c = buf[len];
        if (c < 0x20 || c == 0x7F) return {};
        ++len;
    }
    if (len == n || len == 0) return {};
    return std::string(reinterpret_cast<char*>(buf), len);
}

static bool g_scatterEnabled = false;
static bool g_scatterTested = false;
static bool g_scatterPacked = true;
static ULONG g_scatterOkStatus = 0;

static void testScatterOnce() {
    const uint64_t base = g_mainBase != 0 ? g_mainBase : g_gaBase;
    if (g_scatterTested || !ensureTarget() || base == 0) return;
    g_scatterTested = true;
    // Self-test against the first page of main module PE headers (always mapped & readable for any process).
    uint64_t addrs[4] = {base + 0x00, base + 0x40, base + 0x80, base + 0xC0};
    uint32_t sizes[4] = {32, 16, 24, 32};
    uint8_t expected[128]{};
    size_t off = 0;
    for (int i = 0; i < 4; ++i) {
        if (!readExact(addrs[i], expected + off, sizes[i])) return;
        off += sizes[i];
    }
    {
        uint8_t d[512];
        memset(d, 0xCC, sizeof(d));
        CVM_VIRT_SCATTER_ENTRY e[4];
        for (int i = 0; i < 4; ++i) { e[i].Address = addrs[i]; e[i].Size = sizes[i]; e[i].Status = 0; }
        CVM_STATUS st = CvmMemReadVirtualScatter(&g_ctx, 4, e, d);
        if (st == CVM_SUCCESS && memcmp(d, expected, off) == 0) {
            g_scatterPacked = true;
            g_scatterOkStatus = e[0].Status;
            g_scatterEnabled = true;
            logMsg("[drv_host] Scatter self-test OK (packed)");
            return;
        }
        for (int i = 0; i < 4; ++i) { e[i].Address = addrs[i]; e[i].Size = sizes[i]; e[i].Status = 0; }
        memset(d, 0xCC, sizeof(d));
        st = CvmMemReadVirtualScatter(&g_ctx, 4, e, d);
        bool match = (st == CVM_SUCCESS);
        size_t eoff[4] = {0, 32, 48, 72};
        for (int i = 0; i < 4; ++i) {
            if (memcmp(d + i * 32, expected + eoff[i], sizes[i]) != 0) match = false;
        }
        if (match) {
            g_scatterPacked = false;
            g_scatterOkStatus = e[0].Status;
            g_scatterEnabled = true;
            logMsg("[drv_host] Scatter self-test OK (strided)");
            return;
        }
    }
    g_scatterEnabled = false;
    logMsg("[drv_host] Scatter self-test failed layout check; using direct reads.");
}

static void batchRead(const std::vector<uint64_t>& addrs, const std::vector<uint64_t>& sizes,
                      std::vector<std::vector<uint8_t>>& outs, std::vector<bool>& oks) {
    size_t n = addrs.size();
    outs.resize(n);
    oks.assign(n, false);
    if (n == 0) return;
    uint32_t stride = 0;
    for (uint64_t s : sizes) stride = std::max<uint32_t>(stride, static_cast<uint32_t>(s));
    bool useScatter = g_scatterEnabled && stride > 0 && stride <= 65536;
    if (!useScatter) {
        for (size_t i = 0; i < n; ++i) {
            size_t s = static_cast<size_t>(sizes[i]);
            if (s == 0) { oks[i] = true; continue; }
            outs[i].resize(s);
            if (readExact(addrs[i], outs[i].data(), s)) oks[i] = true;
        }
        return;
    }
    const size_t batchCap = 256;
    for (size_t base = 0; base < n; base += batchCap) {
        size_t end = std::min(n, base + batchCap);
        size_t cnt = end - base;
        std::vector<CVM_VIRT_SCATTER_ENTRY> entries(cnt);
        size_t packedTotal = 0;
        for (size_t i = 0; i < cnt; ++i) {
            uint32_t s = static_cast<uint32_t>(sizes[base + i]);
            entries[i].Address = addrs[base + i];
            entries[i].Size = s ? s : 1;
            entries[i].Status = 0;
            packedTotal += entries[i].Size;
        }
        size_t dataBytes = g_scatterPacked ? packedTotal : cnt * stride;
        std::vector<uint8_t> data(dataBytes, 0);
        CVM_STATUS st = CvmMemReadVirtualScatter(&g_ctx, static_cast<ULONG>(cnt), entries.data(), data.data());
        for (size_t i = 0; i < cnt; ++i) {
            size_t sz = static_cast<size_t>(sizes[base + i]);
            size_t srcOff = g_scatterPacked ? 0 : i * stride;
            if (g_scatterPacked) {
                for (size_t k = 0; k < i; ++k) srcOff += entries[k].Size;
            }
            outs[base + i].assign(data.begin() + static_cast<ptrdiff_t>(srcOff),
                                  data.begin() + static_cast<ptrdiff_t>(srcOff + sz));
            bool ok = (st == CVM_SUCCESS) && (entries[i].Status == g_scatterOkStatus || entries[i].Status == 0);
            if (!ok && sz > 0) {
                if (readExact(addrs[base + i], outs[base + i].data(), sz)) ok = true;
            }
            oks[base + i] = ok || sz == 0;
        }
    }
}

static size_t readPatchedToFile(uint64_t va, size_t size, const std::string& outPath, size_t& failedPagesOut) {
    failedPagesOut = 0;
    const size_t page = 0x1000;
    std::vector<uint8_t> pageBuf(page, 0);
    std::vector<std::string> mapRows;
    size_t failedRanges = 0;
    bool inFail = false;
    size_t failStart = 0, failEnd = 0;
    std::error_code ec;
    fs::create_directories(fs::path(outPath).parent_path(), ec);
    std::ofstream f(outPath, std::ios::binary | std::ios::trunc);
    if (!f) return 0;
    size_t totalPages = (size + page - 1) / page;
    size_t cur = 0;
    auto closeFail = [&]() {
        if (inFail) {
            mapRows.push_back(std::to_string(failStart) + "," + std::to_string(failEnd - failStart));
            inFail = false;
            ++failedRanges;
        }
    };
    while (cur < totalPages) {
        size_t chunkPages = std::min<size_t>(64, totalPages - cur);
        size_t bytes = chunkPages * page;
        size_t remaining = size - cur * page;
        size_t validBytes = std::min(bytes, remaining);
        bytes = ((validBytes + page - 1) / page) * page;
        std::vector<uint8_t> big(bytes, 0);
        bool ok = ensureTarget() && (CvmMemReadVirtual(&g_ctx, va + cur * page, big.data(), static_cast<ULONG>(bytes)) == CVM_SUCCESS);
        if (ok) {
            f.write(reinterpret_cast<const char*>(big.data()), static_cast<std::streamsize>(validBytes));
            closeFail();
        } else {
            for (size_t p = 0; p < chunkPages; ++p) {
                uint64_t pva = va + (cur + p) * page;
                bool pok = ensureTarget() && (CvmMemReadVirtual(&g_ctx, pva, pageBuf.data(), page) == CVM_SUCCESS);
                size_t writeN = std::min(page, size - (cur + p) * page);
                if (pok) {
                    f.write(reinterpret_cast<const char*>(pageBuf.data()), static_cast<std::streamsize>(writeN));
                    closeFail();
                } else {
                    std::fill(pageBuf.begin(), pageBuf.end(), 0);
                    f.write(reinterpret_cast<const char*>(pageBuf.data()), static_cast<std::streamsize>(writeN));
                    ++failedPagesOut;
                    if (!inFail) { inFail = true; failStart = cur + p; }
                    failEnd = cur + p + 1;
                }
            }
        }
        cur += chunkPages;
    }
    closeFail();
    f.close();
    std::string mapText = "startPage,countPages\n";
    for (auto& r : mapRows) mapText += r + "\n";
    writeText(outPath + ".map.csv", mapText);
    return failedRanges;
}

struct ModuleRow { uint64_t base = 0; uint32_t size = 0; std::string name; };

static bool enumModules(std::vector<ModuleRow>& out) {
    if (!g_initialized || !ensureTarget()) return false;
    std::vector<CVM_MODULE_ENTRY> entries(1024);
    ULONG count = 0;
    CVM_STATUS st = CvmModuleEnumerate(&g_ctx, entries.data(), static_cast<ULONG>(entries.size()), &count);
    if (st != CVM_SUCCESS) { g_lastDetail = "CvmModuleEnumerate " + stStr(st); return false; }
    if (count > entries.size()) count = static_cast<ULONG>(entries.size());
    out.clear();
    for (ULONG i = 0; i < count; ++i) {
        ModuleRow r;
        r.base = entries[i].DllBase;
        r.size = entries[i].SizeOfImage;
        r.name = wideToUtf8(entries[i].BaseDllName);
        out.push_back(std::move(r));
    }
    return true;
}

static void refreshModuleCacheForTarget(const CVM_PROCESS_INFO& pi) {
    if (g_modCachePid != g_attachedPid || g_modCacheCr3 != pi.Cr3) {
        g_modCachePid = g_attachedPid;
        g_modCacheCr3 = pi.Cr3;
        g_mainBase = 0;
        g_mainSize = 0;
        g_gaBase = 0;
        g_gaSize = 0;
        std::vector<ModuleRow> mods;
        if (enumModules(mods)) {
            for (const auto& m : mods) {
                if (_stricmp(m.name.c_str(), "GameAssembly.dll") == 0) {
                    g_gaBase = m.base;
                    g_gaSize = m.size;
                    break;
                }
            }
            uint64_t pebImgBase = 0;
            if (g_peb != 0 && readExact(g_peb + 0x10, &pebImgBase, sizeof(pebImgBase)) && pebImgBase != 0) {
                g_mainBase = pebImgBase;
                for (const auto& m : mods) {
                    if (m.base == g_mainBase) {
                        g_mainSize = m.size;
                        break;
                    }
                }
            }
            if (g_mainBase == 0) {
                const ModuleRow* pick = nullptr;
                for (const auto& m : mods) {
                    if (m.name.size() >= 4 && _stricmp(m.name.c_str() + m.name.size() - 4, ".exe") == 0) {
                        pick = &m;
                        break;
                    }
                }
                if (!pick && !mods.empty()) pick = &mods[0];
                if (pick) {
                    g_mainBase = pick->base;
                    g_mainSize = pick->size;
                }
            }
        }
        g_scatterTested = false;
        g_scatterEnabled = false;
    }
    if (!g_scatterTested && (g_mainBase != 0 || g_gaBase != 0)) {
        testScatterOnce();
    }
}

static uint32_t findGamePid() {
    if (!g_initialized) return 0;
    std::vector<CVM_PROCESS_ENTRY> entries(1024);
    ULONG count = 0;
    CVM_STATUS st = CvmProcEnumerate(&g_ctx, entries.data(), static_cast<ULONG>(entries.size()), &count);
    if (st != CVM_SUCCESS) return 0;
    if (count > entries.size()) count = static_cast<ULONG>(entries.size());
    for (ULONG i = 0; i < count; ++i) {
        if (_stricmp(entries[i].ImageName, "jkchess_hd.exe") == 0) return entries[i].ProcessId;
    }
    return 0;
}

static std::string attachGamePid(uint32_t pid) {
    if (!g_initialized) return "ERR driver not initialized\n";
    if (pid == 0) pid = findGamePid();
    if (pid == 0) return "ERR jkchess_hd.exe not found\n";
    CVM_STATUS st = CvmMemSetProcess(&g_ctx, pid);
    if (st != CVM_SUCCESS) return "ERR CvmMemSetProcess failed: " + stStr(st) + " " + sdkErr() + "\n";
    g_attachedPid = pid;
    CVM_PROCESS_INFO pi{};
    if (CvmProcGetInfo(&g_ctx, &pi) == CVM_SUCCESS) { g_cr3 = pi.Cr3; g_peb = pi.Peb; }
    std::vector<ModuleRow> mods;
    if (enumModules(mods)) {
        for (auto& m : mods) {
            if (_stricmp(m.name.c_str(), "GameAssembly.dll") == 0) { g_gaBase = m.base; g_gaSize = m.size; }
        }
    }
    std::ostringstream oss;
    oss << "OK attached pid=" << pid << " cr3=" << hexU(g_cr3) << " peb=" << hexU(g_peb)
        << " gaBase=" << hexU(g_gaBase) << " gaSize=" << hexU(g_gaSize) << "\n";
    if (g_gaBase) {
        uint16_t mz = 0;
        bool mzOk = readExact(g_gaBase, &mz, 2);
        uint64_t metaPtr = 0, metaHdrPtr = 0, domPtr = 0, clsCachePtr = 0, asmBegin = 0, asmEnd = 0;
        readVal(g_gaBase + 0xB0C99E8, metaPtr);
        readVal(g_gaBase + 0xB0C9A48, metaHdrPtr);
        readVal(g_gaBase + 0xB0C97A0, domPtr);
        readVal(g_gaBase + 0xB0C97E8, clsCachePtr);
        readVal(g_gaBase + 0xB0C8A28, asmBegin);
        readVal(g_gaBase + 0xB0C8A30, asmEnd);
        uint32_t magic = 0, mver = 0;
        bool metaHeadOk = metaPtr ? readExact(metaPtr, &magic, 4) : false;
        if (metaPtr) readExact(metaPtr + 4, &mver, 4);
        uint32_t asmCount = (asmEnd >= asmBegin) ? static_cast<uint32_t>((asmEnd - asmBegin) / 8) : 0;
        oss << "peMZOk=" << mzOk << " mz=" << hexU(mz)
            << " s_GlobalMetadata=" << hexU(metaPtr) << " magic=" << hexU(magic) << " ver=" << mver
            << " metaHeadOk=" << metaHeadOk
            << " s_GlobalMetadataHeader=" << hexU(metaHdrPtr)
            << " domain=" << hexU(domPtr) << " classCache=" << hexU(clsCachePtr)
            << " asmVecBegin=" << hexU(asmBegin) << " asmVecEnd=" << hexU(asmEnd)
            << " asmCount=" << asmCount << "\n";
        logMsg("[drv_host] attach: " + oss.str());
        testScatterOnce();
    }
    return oss.str();
}

struct ClassRec {
    uint64_t klass = 0, image = 0, namePtr = 0, fields = 0, staticFields = 0;
    int32_t instanceSize = 0, dataSize = 0;
    uint16_t fieldCount = 0;
    uint8_t initByte = 0;
    std::string name, imageName;
};

static std::string executeCommand(const std::string& cmdLine, bool& quitHost, bool& keepDriverOnExit) {
    auto args = splitArgs(trim(cmdLine));
    if (args.empty()) return "ERR empty command\n";
    const std::string cmd = args[0];

    if (cmd == "status") {
        CVM_AUTH_INFO now = g_auth;
        if (g_initialized) CvmAuthGetStatus(&now);
        wchar_t aux[260] = {0};
        ULONG auxLen = CvmGetAuxServiceName(aux, 260);
        std::ostringstream oss;
        oss << "OK driverInitialized=" << g_initialized
            << " Connected=" << g_ctx.Connected
            << " MemReady=" << g_ctx.MemReady
            << " Version=" << g_ctx.Version
            << " VirtCapability=" << hexU(g_ctx.VirtCapability)
            << " VirtEnabled=" << g_ctx.VirtEnabled
            << " TargetProcessId=" << g_ctx.TargetProcessId
            << "\nauth.State=" << now.State
            << " auth.RemainingSeconds=" << now.RemainingSeconds
            << " auth.BalancePoints=" << now.BalancePoints
            << " auth.Deducted=" << now.Deducted
            << " auth.ExpiresAtUnix=" << now.ExpiresAtUnix
            << " auth.AuthorizedSessions=" << now.AuthorizedSessions
            << "\nauxServiceCount=" << auxLen << " auxService=" << wideToUtf8(aux)
            << "\nattachedPid=" << g_attachedPid
            << " cr3=" << hexU(g_cr3)
            << " gaBase=" << hexU(g_gaBase)
            << " gaSize=" << hexU(g_gaSize)
            << "\nrscatterHex=1\nlastDetail=" << g_lastDetail << "\n";
        return oss.str();
    }
    if (cmd == "init") return initDriverNow();
    if (cmd == "disconnect") {
        if (g_initialized) {
            DWORD r = CvmSdkDisconnect(&g_ctx);
            g_initialized = false;
            std::memset(&g_ctx, 0, sizeof(g_ctx));
            return "OK disconnected session (driver stays resident), result=" + std::to_string(r) + "\n";
        }
        return "OK not initialized\n";
    }
    if (cmd == "shutdown_driver") {
        std::string r;
        if (g_initialized) {
            DWORD code = CvmSdkUnloadAndCleanup(&g_ctx, nullptr);
            g_initialized = false;
            std::memset(&g_ctx, 0, sizeof(g_ctx));
            r = "OK driver unload+cleanup issued, result=" + std::to_string(code) + "\n";
        } else {
            r = "OK host was not holding an initialized session\n";
        }
        quitHost = true;
        keepDriverOnExit = false;
        return r;
    }
    if (cmd == "exit_keep_driver") {
        quitHost = true;
        keepDriverOnExit = true;
        return "OK host exiting and keeping kernel driver resident\n";
    }
    if (!g_initialized) return "ERR driver not initialized; run init first (see status)\n";

    if (cmd == "procs") {
        std::string filter = args.size() > 1 ? args[1] : "jkchess";
        std::vector<CVM_PROCESS_ENTRY> entries(1024);
        ULONG count = 0;
        CVM_STATUS st = CvmProcEnumerate(&g_ctx, entries.data(), static_cast<ULONG>(entries.size()), &count);
        if (st != CVM_SUCCESS) return "ERR CvmProcEnumerate " + stStr(st) + "\n";
        if (count > entries.size()) count = static_cast<ULONG>(entries.size());
        std::ostringstream oss;
        oss << "OK matched processes (filter=" << filter << "):\n";
        for (ULONG i = 0; i < count; ++i) {
            std::string nm = ansiToUtf8(entries[i].ImageName);
            if (filter == "all" || nm.find(filter) != std::string::npos || _stricmp(nm.c_str(), "jkchess_hd.exe") == 0) {
                oss << entries[i].ProcessId << " " << nm << " parent=" << entries[i].ParentProcessId << "\n";
            }
        }
        return oss.str();
    }
    if (cmd == "pinfo") {
        if (args.size() < 2) return "ERR usage: pinfo <pid>\n";
        uint32_t pid = static_cast<uint32_t>(parseU64(args[1], 0));
        if (pid == 0) return "ERR usage: pinfo <pid>\n";
        if (g_ctx.TargetProcessId != pid || g_attachedPid != pid) {
            CVM_STATUS st = CvmMemSetProcess(&g_ctx, pid);
            if (st != CVM_SUCCESS) {
                return "ERR pinfo CvmMemSetProcess failed pid=" + std::to_string(pid) + " st=" + stStr(st) + "\n";
            }
        }
        g_attachedPid = pid;
        CVM_PROCESS_INFO pi{};
        if (CvmProcGetInfo(&g_ctx, &pi) != CVM_SUCCESS || pi.Cr3 == 0) {
            return "ERR pinfo ProcGetInfo failed pid=" + std::to_string(pid) + "\n";
        }
        g_cr3 = pi.Cr3;
        g_peb = pi.Peb;
        refreshModuleCacheForTarget(pi);
        std::ostringstream oss;
        oss << "OK pinfo pid=" << pid << " cr3=" << hexU(g_cr3) << " peb=" << hexU(g_peb)
            << " mainBase=" << hexU(g_mainBase) << " mainSize=" << hexU(g_mainSize)
            << " gaBase=" << hexU(g_gaBase) << " gaSize=" << hexU(g_gaSize) << "\n";
        return oss.str();
    }
    if (cmd == "attach") {
        uint32_t pid = args.size() > 1 ? static_cast<uint32_t>(parseU64(args[1], 0)) : 0;
        return attachGamePid(pid);
    }
    if (cmd == "read") {
        if (args.size() < 4) return "ERR usage: read <va> <size> <outFile>\n";
        uint64_t va = parseU64(args[1]);
        size_t size = static_cast<size_t>(parseU64(args[2], 0));
        if (size == 0 || size > 512u * 1024u * 1024u) return "ERR size out of range\n";
        size_t failedPages = 0;
        size_t failedRanges = readPatchedToFile(va, size, args[3], failedPages);
        std::ostringstream oss;
        oss << "OK dumped va=" << hexU(va) << " size=" << size << " to " << args[3]
            << " failedPages=" << failedPages << " failedRanges=" << failedRanges << "\n";
        return oss.str();
    }

    if (cmd == "scatter") {
        if (args.size() < 4) return "ERR usage: scatter <pairsFile> <outBin> <okFile>\n";
        if (!ensureTarget()) return "ERR target not bound; run attach first\n";
        std::ifstream pf(args[1], std::ios::binary);
        if (!pf) return "ERR cannot open pairsFile: " + args[1] + "\n";
        std::vector<uint64_t> addrs, sizes;
        std::string line;
        while (std::getline(pf, line)) {
            std::vector<std::string> parts = splitArgs(line);
            if (parts.size() < 2) continue;
            uint64_t va = parseU64(parts[0], 0);
            uint64_t sz = parseU64(parts[1], 0);
            if (sz == 0 || sz > 65536) return "ERR scatter item size out of range: " + parts[1] + "\n";
            addrs.push_back(va);
            sizes.push_back(sz);
            if (addrs.size() > 200000) return "ERR scatter item count > 200000\n";
        }
        std::vector<std::vector<uint8_t>> outs;
        std::vector<bool> oks;
        batchRead(addrs, sizes, outs, oks);
        std::vector<uint8_t> blob, okb(addrs.size(), 0);
        size_t okCount = 0;
        for (size_t i = 0; i < addrs.size(); ++i) {
            size_t sz = static_cast<size_t>(sizes[i]);
            if (oks[i] && outs[i].size() == sz) {
                blob.insert(blob.end(), outs[i].begin(), outs[i].end());
                okb[i] = 1;
                ++okCount;
            } else {
                blob.resize(blob.size() + sz, 0);
            }
        }
        if (!writeFile(args[2], blob.data(), blob.size())) return "ERR write outBin failed\n";
        if (!writeFile(args[3], okb.data(), okb.size())) return "ERR write okFile failed\n";
        std::ostringstream oss;
        oss << "OK scatter n=" << addrs.size() << " ok=" << okCount << " bytes=" << blob.size() << "\n";
        return oss.str();
    }

    if (cmd == "rscatter_hex") {
        // Inline small/medium batch path: pairs in command args, fixed-stride hex blob + '0'/'1' flags
        // in the single atomically-committed .rsp. No .pairs/.bin/.ok scratch files are created.
        if (args.size() < 3 || ((args.size() - 3) % 2) != 0) {
            return "ERR usage: rscatter_hex <pid> <expectedCr3Hex> [<va> <size>]...\n";
        }
        uint32_t pid = static_cast<uint32_t>(parseU64(args[1], 0));
        uint64_t expectedCr3 = parseU64(args[2], 0);
        const size_t nItems = (args.size() - 3) / 2;
        if (pid == 0) return "ERR rscatter_hex invalid pid\n";
        if (nItems > 4096) return "ERR rscatter_hex item count > 4096\n";

        std::vector<uint64_t> addrs, sizes;
        addrs.reserve(nItems);
        sizes.reserve(nItems);
        uint64_t totalBytes = 0;
        for (size_t i = 0; i < nItems; ++i) {
            uint64_t va = parseU64(args[3 + i * 2], 0);
            uint64_t sz = parseU64(args[4 + i * 2], 0);
            if (sz < 1 || sz > 65536) {
                return "ERR rscatter_hex item size out of range: " + args[4 + i * 2] + "\n";
            }
            totalBytes += sz;
            if (totalBytes > 32ULL * 1024ULL * 1024ULL) {
                return "ERR rscatter_hex total bytes exceeds limit\n";
            }
            addrs.push_back(va);
            sizes.push_back(sz);
        }

        if (g_ctx.TargetProcessId != pid || g_attachedPid != pid) {
            CVM_STATUS st = CvmMemSetProcess(&g_ctx, pid);
            if (st != CVM_SUCCESS) {
                return "ERR rscatter_hex CvmMemSetProcess failed pid=" + std::to_string(pid) + " st=" + stStr(st) + "\n";
            }
        }
        g_attachedPid = pid;
        CVM_PROCESS_INFO piPre{};
        if (CvmProcGetInfo(&g_ctx, &piPre) != CVM_SUCCESS || piPre.Cr3 == 0) {
            return "ERR rscatter_hex pre ProcGetInfo failed\n";
        }
        if (expectedCr3 != 0 && piPre.Cr3 != expectedCr3) {
            return "ERR rscatter_hex cr3_mismatch pid=" + std::to_string(pid) +
                   " expected=" + hexU(expectedCr3) + " actual=" + hexU(piPre.Cr3) + "\n";
        }
        g_cr3 = piPre.Cr3;
        g_peb = piPre.Peb;
        refreshModuleCacheForTarget(piPre);

        std::vector<std::vector<uint8_t>> outs;
        std::vector<bool> oks;
        batchRead(addrs, sizes, outs, oks);

        CVM_PROCESS_INFO piPost{};
        bool postOk = (CvmProcGetInfo(&g_ctx, &piPost) == CVM_SUCCESS);
        if (!postOk || piPost.Cr3 != piPre.Cr3) {
            return "ERR rscatter_hex post_cr3_changed pid=" + std::to_string(pid) + "\n";
        }

        std::vector<uint8_t> blob;
        blob.reserve(static_cast<size_t>(totalBytes));
        std::string okLine(nItems, '0');
        size_t okCount = 0;
        for (size_t i = 0; i < nItems; ++i) {
            const size_t sz = static_cast<size_t>(sizes[i]);
            if (oks[i] && outs[i].size() == sz) {
                okLine[i] = '1';
                blob.insert(blob.end(), outs[i].begin(), outs[i].end());
                ++okCount;
            } else {
                blob.resize(blob.size() + sz, 0);
            }
        }

        static const char kHex[] = "0123456789abcdef";
        std::string rsp;
        rsp.reserve(160 + okLine.size() + blob.size() * 2);
        std::ostringstream oss;
        oss << "OK rscatter_hex pid=" << pid << " cr3=" << hexU(piPre.Cr3)
            << " n=" << nItems << " ok=" << okCount << " bytes=" << blob.size() << "\n";
        rsp = oss.str();
        rsp += okLine;
        rsp.push_back('\n');
        const size_t hexStart = rsp.size();
        rsp.resize(hexStart + blob.size() * 2);
        for (size_t i = 0; i < blob.size(); ++i) {
            const uint8_t b = blob[i];
            rsp[hexStart + i * 2] = kHex[(b >> 4) & 0xF];
            rsp[hexStart + i * 2 + 1] = kHex[b & 0xF];
        }
        rsp.push_back('\n');
        return rsp;
    }

    if (cmd == "rscatter") {
        if (args.size() < 6) return "ERR usage: rscatter <pid> <expectedCr3Hex> <pairsFile> <outBin> <okFile>\n";
        uint32_t pid = static_cast<uint32_t>(parseU64(args[1], 0));
        uint64_t expectedCr3 = parseU64(args[2], 0);
        const std::string pairsPath = args[3], outBin = args[4], okFile = args[5];
        if (pid == 0) return "ERR rscatter invalid pid\n";

        std::vector<uint64_t> addrs, sizes;
        uint64_t totalBytes = 0;
        std::ifstream pf(pairsPath, std::ios::binary);
        if (!pf) return "ERR rscatter cannot open pairsFile: " + pairsPath + "\n";
        std::string line;
        while (std::getline(pf, line)) {
            if (trim(line).empty()) continue;
            std::vector<std::string> parts = splitArgs(line);
            if (parts.size() < 2) {
                pf.close();
                std::error_code rec;
                fs::remove(pairsPath, rec);
                return "ERR rscatter bad pairs line\n";
            }
            uint64_t va = parseU64(parts[0], 0);
            uint64_t sz = parseU64(parts[1], 0);
            if (sz < 1 || sz > 65536) {
                pf.close();
                std::error_code rec;
                fs::remove(pairsPath, rec);
                return "ERR rscatter item size out of range: " + parts[1] + "\n";
            }
            totalBytes += sz;
            if (totalBytes > 64ULL * 1024ULL * 1024ULL) {
                pf.close();
                std::error_code rec;
                fs::remove(pairsPath, rec);
                return "ERR rscatter total bytes exceeds limit\n";
            }
            addrs.push_back(va);
            sizes.push_back(sz);
            if (addrs.size() > 200000) {
                pf.close();
                std::error_code rec;
                fs::remove(pairsPath, rec);
                return "ERR rscatter item count > 200000\n";
            }
        }
        pf.close();
        {
            std::error_code rec;
            fs::remove(pairsPath, rec);
        }

        if (g_ctx.TargetProcessId != pid || g_attachedPid != pid) {
            CVM_STATUS st = CvmMemSetProcess(&g_ctx, pid);
            if (st != CVM_SUCCESS) {
                return "ERR rscatter CvmMemSetProcess failed pid=" + std::to_string(pid) + " st=" + stStr(st) + "\n";
            }
        }
        g_attachedPid = pid;
        CVM_PROCESS_INFO piPre{};
        if (CvmProcGetInfo(&g_ctx, &piPre) != CVM_SUCCESS || piPre.Cr3 == 0) {
            return "ERR rscatter pre ProcGetInfo failed\n";
        }
        if (expectedCr3 != 0 && piPre.Cr3 != expectedCr3) {
            return "ERR rscatter cr3_mismatch pid=" + std::to_string(pid) +
                   " expected=" + hexU(expectedCr3) + " actual=" + hexU(piPre.Cr3) + "\n";
        }
        g_cr3 = piPre.Cr3;
        g_peb = piPre.Peb;
        refreshModuleCacheForTarget(piPre);

        std::vector<std::vector<uint8_t>> outs;
        std::vector<bool> oks;
        batchRead(addrs, sizes, outs, oks);

        CVM_PROCESS_INFO piPost{};
        bool postOk = (CvmProcGetInfo(&g_ctx, &piPost) == CVM_SUCCESS);
        if (!postOk || piPost.Cr3 != piPre.Cr3) {
            return "ERR rscatter post_cr3_changed pid=" + std::to_string(pid) + "\n";
        }

        std::vector<uint8_t> blob;
        blob.reserve(static_cast<size_t>(totalBytes));
        std::vector<uint8_t> okb(addrs.size(), 0);
        size_t okCount = 0;
        for (size_t i = 0; i < addrs.size(); ++i) {
            size_t sz = static_cast<size_t>(sizes[i]);
            if (oks[i] && outs[i].size() == sz) {
                blob.insert(blob.end(), outs[i].begin(), outs[i].end());
                okb[i] = 1;
                ++okCount;
            } else {
                blob.resize(blob.size() + sz, 0);
            }
        }
        if (!writeFileAtomic(outBin, blob.data(), blob.size()) || !writeFileAtomic(okFile, okb.data(), okb.size())) {
            return "ERR rscatter write output failed\n";
        }
        std::ostringstream oss;
        oss << "OK rscatter pid=" << pid << " cr3=" << hexU(piPre.Cr3)
            << " preCr3=" << hexU(piPre.Cr3) << " postCr3=" << hexU(piPost.Cr3)
            << " n=" << addrs.size() << " ok=" << okCount << " bytes=" << blob.size() << "\n";
        return oss.str();
    }

    if (cmd == "snapshot") {
        logMsg("[snapshot] DEPRECATED derived CSV/BFS walker: raw research artifact only; use tools/dump_live_snapshot.py for live dumps and C++ GameReader for production reads.");
        std::string attachRes = attachGamePid(0);
        if (attachRes.rfind("OK", 0) != 0) return attachRes;
        std::string outDir = args.size() > 1 ? args[1] : (g_baseDir + "\\snapshots\\latest");
        uint32_t maxObjects = args.size() > 2 ? static_cast<uint32_t>(parseU64(args[2], 10000)) : 10000;
        uint32_t maxProbes = args.size() > 3 ? static_cast<uint32_t>(parseU64(args[3], 120000)) : 120000;
        std::error_code ec;
        fs::create_directories(outDir, ec);
        writeText(outDir + "\\README_DERIVED_CSV_DEPRECATED.txt",
                  "DEPRECATED DERIVED CSV / BFS WALKER OUTPUT\r\n"
                  "The objects.bin and derived CSV files produced by built-in `snapshot` are historical raw research artifacts and may contain incomplete or mis-walked rows.\r\n"
                  "For full live snapshots use tools/dump_live_snapshot.py.\r\n"
                  "For production read-only binding use the C++ GameReader on IReadBackend.\r\n");

        logMsg("[snapshot] enumerating modules...");
        std::vector<ModuleRow> mods;
        if (!enumModules(mods)) return "ERR enumModules failed: " + g_lastDetail + "\n";
        std::string modCsv = "base,size,name\n";
        for (auto& m : mods) modCsv += hexU(m.base) + "," + std::to_string(m.size) + "," + csvField(m.name) + "\n";
        writeText(outDir + "\\modules.csv", modCsv);

        auto t0 = std::chrono::steady_clock::now();
        auto elapsed = [&]() {
            return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        };

        // PE headers + .data + .rdata
        std::vector<uint8_t> hdr(0x1000, 0);
        if (!readExact(g_gaBase, hdr.data(), hdr.size())) return "ERR cannot read GameAssembly PE header\n";
        writeFile(outDir + "\\ga_pe_headers.bin", hdr.data(), hdr.size());
        uint32_t peOff = 0;
        std::memcpy(&peOff, hdr.data() + 0x3C, 4);
        if (peOff + 0x200 > hdr.size()) return "ERR invalid PE e_lfanew\n";
        uint16_t secCount = 0, optSize = 0;
        std::memcpy(&secCount, hdr.data() + peOff + 6, 2);
        std::memcpy(&optSize, hdr.data() + peOff + 20, 2);
        size_t secTable = peOff + 24 + optSize;
        for (int i = 0; i < secCount; ++i) {
            size_t so = secTable + i * 40;
            if (so + 40 > hdr.size()) break;
            char sname[9] = {0};
            std::memcpy(sname, hdr.data() + so, 8);
            uint32_t vsize = 0, vaOff = 0;
            std::memcpy(&vsize, hdr.data() + so + 8, 4);
            std::memcpy(&vaOff, hdr.data() + so + 12, 4);
            std::string sn(sname);
            if (sn == ".data" || sn == ".rdata") {
                size_t dsize = std::min<size_t>(vsize, 64u * 1024u * 1024u);
                size_t failedPages = 0;
                std::string path = outDir + (sn == ".data" ? "\\ga_data.bin" : "\\ga_rdata.bin");
                readPatchedToFile(g_gaBase + vaOff, dsize, path, failedPages);
                logMsg("[snapshot] dumped " + path + " size=" + std::to_string(dsize) +
                       " failedPages=" + std::to_string(failedPages) + " t=" + std::to_string(static_cast<int>(elapsed())) + "s");
            }
        }

        // Runtime metadata snapshot
        uint64_t metaPtr = 0, clsCache = 0;
        readVal(g_gaBase + 0xB0C99E8, metaPtr);
        readVal(g_gaBase + 0xB0C97E8, clsCache);
        std::vector<uint8_t> mhdr(0x100, 0);
        if (metaPtr && readExact(metaPtr, mhdr.data(), mhdr.size())) {
            writeFile(outDir + "\\runtime_meta_header.bin", mhdr.data(), mhdr.size());
            uint32_t magic = 0, ver = 0;
            std::memcpy(&magic, mhdr.data(), 4);
            std::memcpy(&ver, mhdr.data() + 4, 4);
            logMsg("[snapshot] runtime metadata magic=" + hexU(magic) + " ver=" + std::to_string(ver));
            if (magic == 0xFAB11BAF) {
                uint64_t metaSize = 0;
                for (int i = 4; i < 31; ++i) {
                    uint32_t o = 0, s = 0;
                    std::memcpy(&o, mhdr.data() + 8 + i * 8, 4);
                    std::memcpy(&s, mhdr.data() + 8 + i * 8 + 4, 4);
                    uint64_t end = static_cast<uint64_t>(o) + s;
                    if (end > metaSize && end < 256ULL * 1024ULL * 1024ULL) metaSize = end;
                }
                if (metaSize > 0) {
                    size_t failedPages = 0;
                    readPatchedToFile(metaPtr, static_cast<size_t>(metaSize), outDir + "\\runtime_metadata.bin", failedPages);
                    logMsg("[snapshot] dumped runtime_metadata.bin size=" + std::to_string(metaSize) +
                           " failedPages=" + std::to_string(failedPages) + " t=" + std::to_string(static_cast<int>(elapsed())) + "s");
                }
            }
        }

        // Assemblies / images
        uint64_t asmBegin = 0, asmEnd = 0;
        readVal(g_gaBase + 0xB0C8A28, asmBegin);
        readVal(g_gaBase + 0xB0C8A30, asmEnd);
        struct ImageRec { uint64_t imageAddr; uint32_t typeCount, typeStart; std::string name; };
        std::vector<ImageRec> images;
        std::unordered_map<uint64_t, std::string> imageNameByAddr;
        if (asmBegin && asmEnd >= asmBegin && (asmEnd - asmBegin) % 8 == 0 && (asmEnd - asmBegin) / 8 <= 4096) {
            size_t cnt = (asmEnd - asmBegin) / 8;
            std::vector<uint8_t> ptrBuf;
            if (readBlock(asmBegin, cnt * 8, ptrBuf)) {
                std::vector<uint64_t> asmAddrs, asmSz;
                for (size_t i = 0; i < cnt; ++i) {
                    uint64_t a = 0; std::memcpy(&a, ptrBuf.data() + i * 8, 8);
                    if (isUserPtr(a)) { asmAddrs.push_back(a); asmSz.push_back(32); }
                }
                std::vector<std::vector<uint8_t>> ah;
                std::vector<bool> aok;
                batchRead(asmAddrs, asmSz, ah, aok);
                std::vector<uint64_t> imAddrs, imSz;
                for (size_t i = 0; i < asmAddrs.size(); ++i) {
                    if (!aok[i] || ah[i].size() < 32) continue;
                    uint64_t im = 0; std::memcpy(&im, ah[i].data(), 8);
                    if (isUserPtr(im)) { imAddrs.push_back(im); imSz.push_back(0x30); }
                }
                std::vector<std::vector<uint8_t>> ih;
                std::vector<bool> iok;
                batchRead(imAddrs, imSz, ih, iok);
                std::vector<uint64_t> np, nsz;
                for (size_t i = 0; i < imAddrs.size(); ++i) {
                    uint64_t p = 0;
                    if (iok[i] && ih[i].size() >= 8) std::memcpy(&p, ih[i].data(), 8);
                    np.push_back(isUserPtr(p) ? p : g_gaBase);
                    nsz.push_back(isUserPtr(p) ? 96 : 1);
                }
                std::vector<std::vector<uint8_t>> nbufs;
                std::vector<bool> noks;
                batchRead(np, nsz, nbufs, noks);
                std::string csv = "imageAddr,name,typeCount,typeStart\n";
                for (size_t i = 0; i < imAddrs.size(); ++i) {
                    if (!iok[i] || !noks[i]) continue;
                    ImageRec r{};
                    r.imageAddr = imAddrs[i];
                    std::memcpy(&r.typeCount, ih[i].data() + 0x18, 4);
                    size_t l = 0; while (l < 96 && nbufs[i][l]) ++l;
                    r.name.assign(reinterpret_cast<char*>(nbufs[i].data()), l);
                    r.typeStart = 0;
                    uint64_t tip = 0; std::memcpy(&tip, ih[i].data() + 0x28, 8);
                    if (isUserPtr(tip)) { uint32_t ts = 0; if (readVal(tip, ts)) r.typeStart = ts; }
                    images.push_back(r);
                    imageNameByAddr[r.imageAddr] = r.name;
                    csv += hexU(r.imageAddr) + "," + csvField(r.name) + "," + std::to_string(r.typeCount) + "," + std::to_string(r.typeStart) + "\n";
                }
                writeText(outDir + "\\assemblies.csv", csv);
            }
        }
        logMsg("[snapshot] enumerated images=" + std::to_string(images.size()) + " classCache=" + hexU(clsCache) +
               " t=" + std::to_string(static_cast<int>(elapsed())) + "s");

        // Cached classes via classCache array
        std::vector<ClassRec> allClasses;
        if (clsCache) {
            uint32_t totalTypes = 0;
            if (mhdr.size() >= 0xA8) {
                uint32_t tdSize = 0; std::memcpy(&tdSize, mhdr.data() + 0xA4, 4);
                totalTypes = tdSize / 0x58;
            }
            uint32_t maxImageType = 0;
            for (auto& im : images) if (im.typeStart + im.typeCount > maxImageType) maxImageType = im.typeStart + im.typeCount;
            uint32_t slotCount = std::max(totalTypes, maxImageType);
            if (slotCount == 0 || slotCount > 500000) slotCount = 100000;
            std::vector<uint64_t> slots(slotCount, 0);
            const size_t chunkSlots = 0x20000;
            for (size_t base = 0; base < slotCount; base += chunkSlots) {
                size_t n = std::min<size_t>(chunkSlots, slotCount - base);
                if (!readExact(clsCache + base * 8, slots.data() + base, n * 8)) {
                    for (size_t p = base; p < base + n; p += 512) {
                        size_t pn = std::min<size_t>(512, slotCount - p);
                        std::vector<uint64_t> tmp(pn, 0);
                        if (readExact(clsCache + p * 8, tmp.data(), pn * 8)) std::memcpy(slots.data() + p, tmp.data(), pn * 8);
                    }
                }
            }
            std::vector<uint64_t> nonNull, hdrAddrs, hdrSz;
            for (uint32_t i = 0; i < slotCount && nonNull.size() < 80000; ++i) {
                if (isUserPtr(slots[i])) nonNull.push_back(slots[i]);
            }
            for (uint64_t k : nonNull) { hdrAddrs.push_back(k); hdrSz.push_back(0x140); }
            std::vector<std::vector<uint8_t>> chdrs;
            std::vector<bool> choks;
            batchRead(hdrAddrs, hdrSz, chdrs, choks);
            std::vector<uint64_t> np, nsz;
            std::vector<ClassRec> cand;
            for (size_t i = 0; i < nonNull.size(); ++i) {
                if (!choks[i] || chdrs[i].size() < 0x140) continue;
                ClassRec c{};
                c.klass = nonNull[i];
                std::memcpy(&c.image, chdrs[i].data() + 0x00, 8);
                std::memcpy(&c.namePtr, chdrs[i].data() + 0x10, 8);
                std::memcpy(&c.fields, chdrs[i].data() + 0x80, 8);
                std::memcpy(&c.staticFields, chdrs[i].data() + 0xB8, 8);
                std::memcpy(&c.instanceSize, chdrs[i].data() + 0xF8, 4);
                std::memcpy(&c.dataSize, chdrs[i].data() + 0x10C, 4);
                std::memcpy(&c.fieldCount, chdrs[i].data() + 0x124, 2);
                c.initByte = chdrs[i].data()[0x136];
                if (!isUserPtr(c.namePtr)) continue;
                np.push_back(c.namePtr); nsz.push_back(64);
                cand.push_back(c);
            }
            std::vector<std::vector<uint8_t>> nameBufs;
            std::vector<bool> nameOks;
            batchRead(np, nsz, nameBufs, nameOks);
            std::string allCsv = "klass,imageName,name,fieldCount,instanceSize,staticFields\n";
            for (size_t i = 0; i < cand.size(); ++i) {
                if (!nameOks[i]) continue;
                size_t l = 0; while (l < 64 && nameBufs[i][l]) ++l;
                if (l == 0 || l >= 64) continue;
                cand[i].name.assign(reinterpret_cast<char*>(nameBufs[i].data()), l);
                cand[i].imageName = imageNameByAddr.count(cand[i].image) ? imageNameByAddr[cand[i].image] : "";
                allCsv += hexU(cand[i].klass) + "," + csvField(cand[i].imageName) + "," + csvField(cand[i].name) + "," +
                          std::to_string(cand[i].fieldCount) + "," + std::to_string(cand[i].instanceSize) + "," + hexU(cand[i].staticFields) + "\n";
                allClasses.push_back(std::move(cand[i]));
            }
            writeText(outDir + "\\all_classes.csv", allCsv);
            logMsg("[snapshot] named cached classes=" + std::to_string(allClasses.size()) + " t=" + std::to_string(static_cast<int>(elapsed())) + "s");
        }

        // Dump fields of selected classes
        auto isInteresting = [](const ClassRec& c) {
            if (c.fieldCount == 0 || !(c.initByte & 1) || !isUserPtr(c.fields)) return false;
            const std::string& n = c.name;
            const std::string& s = c.imageName;
            if (s.find("Chess") != std::string::npos || s.find("AllTarget") != std::string::npos) return true;
            const char* keys[] = {"Shop","Store","BuyHero","CSoGame","CPlayer","PlayerModel","CTAC_","TAC_Buy","TAC_Hero","Chess","Draft","Augment"};
            for (auto k : keys) if (n.find(k) != std::string::npos) return true;
            return false;
        };
        std::vector<size_t> sel;
        for (size_t i = 0; i < allClasses.size(); ++i) if (isInteresting(allClasses[i])) sel.push_back(i);
        std::vector<uint64_t> fAddrs, fSz;
        for (size_t idx : sel) {
            uint32_t fc = std::min<uint32_t>(allClasses[idx].fieldCount, 2048);
            fAddrs.push_back(allClasses[idx].fields); fSz.push_back(fc * 0x20);
        }
        std::vector<std::vector<uint8_t>> fBufs;
        std::vector<bool> fOks;
        batchRead(fAddrs, fSz, fBufs, fOks);

        struct FRef { size_t clsPos; uint32_t fieldPos, off; uint64_t namePtr, typePtr; };
        std::vector<FRef> frefs;
        std::string clsCsv = "klass,className,instanceSize,dataSize,fieldCount,staticFields\n";
        for (size_t s = 0; s < sel.size(); ++s) {
            auto& c = allClasses[sel[s]];
            clsCsv += hexU(c.klass) + "," + csvField(c.name) + "," + std::to_string(c.instanceSize) + "," +
                      std::to_string(c.dataSize) + "," + std::to_string(c.fieldCount) + "," + hexU(c.staticFields) + "\n";
            if (!fOks[s]) continue;
            uint32_t fc = static_cast<uint32_t>(std::min<size_t>(c.fieldCount, fBufs[s].size() / 0x20));
            for (uint32_t fi = 0; fi < fc; ++fi) {
                size_t bo = fi * 0x20;
                FRef r{}; r.clsPos = sel[s]; r.fieldPos = fi;
                std::memcpy(&r.namePtr, fBufs[s].data() + bo, 8);
                std::memcpy(&r.typePtr, fBufs[s].data() + bo + 8, 8);
                std::memcpy(&r.off, fBufs[s].data() + bo + 0x18, 4);
                frefs.push_back(r);
            }
        }
        std::vector<uint64_t> fnp, fnsz, ftp, ftsz;
        for (auto& r : frefs) {
            bool aok = isUserPtr(r.namePtr), bok = isUserPtr(r.typePtr);
            fnp.push_back(aok ? r.namePtr : g_gaBase); fnsz.push_back(aok ? 64 : 1);
            ftp.push_back(bok ? r.typePtr + 8 : g_gaBase); ftsz.push_back(bok ? 4 : 1);
        }
        std::vector<std::vector<uint8_t>> fnBufs, ftBufs;
        std::vector<bool> fnOks, ftOks;
        batchRead(fnp, fnsz, fnBufs, fnOks);
        batchRead(ftp, ftsz, ftBufs, ftOks);
        std::string fieldsCsv = "klass,className,fieldName,offset,isStatic,typeFlags\n";
        struct StaticSlot { uint64_t valueAddr; std::string label; };
        std::vector<StaticSlot> staticSlots;
        for (size_t i = 0; i < frefs.size(); ++i) {
            auto& r = frefs[i];
            auto& c = allClasses[r.clsPos];
            std::string fn = "field_" + std::to_string(r.fieldPos);
            if (fnOks[i] && fnsz[i] == 64) {
                size_t l = 0; while (l < 64 && fnBufs[i][l]) ++l;
                if (l > 0 && l < 64) fn.assign(reinterpret_cast<char*>(fnBufs[i].data()), l);
            }
            uint32_t tinfo = 0;
            if (ftOks[i] && ftBufs[i].size() >= 4) std::memcpy(&tinfo, ftBufs[i].data(), 4);
            uint16_t attrs = static_cast<uint16_t>(tinfo & 0xFFFFu);
            uint8_t typeEnum = static_cast<uint8_t>((tinfo >> 16) & 0xFFu);
            (void)typeEnum;
            int32_t off = static_cast<int32_t>(r.off);
            bool isStatic = (attrs & 0x50) != 0;
            fieldsCsv += hexU(c.klass) + "," + csvField(c.name) + "," + csvField(fn) + "," +
                         std::to_string(off) + "," + (isStatic ? "1" : "0") + "," + std::to_string(attrs) + "\n";
            if (isStatic && isUserPtr(c.staticFields) && off >= 0 && off < 0x100000) {
                staticSlots.push_back({c.staticFields + static_cast<uint32_t>(off), c.name + "." + fn});
            }
        }
        writeText(outDir + "\\fields.csv", fieldsCsv);
        writeText(outDir + "\\target_classes.csv", clsCsv);
        logMsg("[snapshot] fields=" + std::to_string(frefs.size()) + " staticSlots=" + std::to_string(staticSlots.size()) +
               " t=" + std::to_string(static_cast<int>(elapsed())) + "s");

        // Read static field values
        std::vector<uint64_t> svA, svS;
        for (auto& s : staticSlots) { svA.push_back(s.valueAddr); svS.push_back(8); }
        std::vector<std::vector<uint8_t>> svB;
        std::vector<bool> svO;
        batchRead(svA, svS, svB, svO);
        std::unordered_map<uint64_t, std::string> rootLabel;
        std::vector<uint64_t> rootCands;
        for (size_t i = 0; i < staticSlots.size(); ++i) {
            if (!svO[i] || svB[i].size() < 8) continue;
            uint64_t v = 0; std::memcpy(&v, svB[i].data(), 8);
            if (isUserPtr(v) && (v & 7ULL) == 0) {
                if (!rootLabel.count(v)) rootCands.push_back(v);
                if (rootLabel.count(v) < 1) rootLabel[v] = staticSlots[i].label;
            }
        }
        std::unordered_map<uint64_t, std::string> klassNameCache;
        auto resolveName = [&](uint64_t kv) -> std::string {
            if (!isUserPtr(kv)) return {};
            auto c = klassNameCache.find(kv);
            if (c != klassNameCache.end()) return c->second;
            uint8_t hb[0x140];
            if (!readExact(kv, hb, sizeof(hb))) { klassNameCache[kv] = "?badhdr"; return "?badhdr"; }
            uint64_t namePtr = 0;
            std::memcpy(&namePtr, hb + 0x10, 8);
            int32_t isz = 0; uint16_t fc = 0;
            std::memcpy(&isz, hb + 0xF8, 4);
            std::memcpy(&fc, hb + 0x124, 2);
            if (!isUserPtr(namePtr) || isz < 16 || isz > 65536 || fc > 2048) { klassNameCache[kv] = "?notklass"; return "?notklass"; }
            std::string nm = readCString(namePtr, 64);
            if (nm.empty()) nm = "?noname";
            klassNameCache[kv] = nm;
            return nm;
        };
        auto junkName = [](const std::string& nm) {
            if (nm.empty() || nm[0] == '?') return true;
            static const char* skip[] = {"GameObject","Transform","RectTransform","CanvasRenderer","Material","Shader","Mesh",
                "Texture2D","Texture","Sprite","Animator","Animation","Camera","Light","AudioClip","AudioSource","Object","Component",
                "Behaviour","MonoScript","ScriptableObject"};
            for (auto s : skip) if (nm == s) return true;
            return false;
        };

        struct ObjItem { uint64_t addr, klass, parent; uint32_t depth; std::string clsName, via; };
        std::deque<ObjItem> q;
        std::unordered_set<uint64_t> seen;
        uint32_t probesUsed = 0, objectsDumped = 0;
        uint64_t bytesWritten = 0;
        for (size_t base = 0; base < rootCands.size() && probesUsed < maxProbes; base += 256) {
            size_t end = std::min(rootCands.size(), base + 256);
            std::vector<uint64_t> a, sz;
            for (size_t i = base; i < end; ++i) { a.push_back(rootCands[i]); sz.push_back(8); }
            std::vector<std::vector<uint8_t>> kb;
            std::vector<bool> kok;
            batchRead(a, sz, kb, kok);
            probesUsed += static_cast<uint32_t>(a.size());
            for (size_t i = 0; i < a.size(); ++i) {
                if (!kok[i]) continue;
                uint64_t kv = 0; std::memcpy(&kv, kb[i].data(), 8);
                std::string cn = resolveName(kv);
                if (junkName(cn)) continue;
                uint64_t objAddr = rootCands[i];
                if (seen.insert(objAddr).second) {
                    ObjItem o{objAddr, kv, 0, 0, cn, rootLabel[objAddr]};
                    bool pri = (cn.find("CSoGame") != std::string::npos || cn.find("Player") != std::string::npos ||
                                cn.find("Shop") != std::string::npos || cn.find("Store") != std::string::npos ||
                                cn.find("Battle") != std::string::npos || o.via.find("Instance") != std::string::npos);
                    if (pri) q.push_front(o); else q.push_back(o);
                }
            }
        }
        logMsg("[snapshot] BFS seeded objects queue=" + std::to_string(q.size()) + " t=" + std::to_string(static_cast<int>(elapsed())) + "s");

        std::ofstream ob(outDir + "\\objects.bin", std::ios::binary | std::ios::trunc);
        std::ofstream oi(outDir + "\\objects_index.csv", std::ios::out | std::ios::trunc);
        oi << "objAddr,klassAddr,className,offsetInBin,byteCount,depth,parentAddr,via\n";

        while (!q.empty() && objectsDumped < maxObjects && probesUsed < maxProbes) {
            size_t bn = std::min<size_t>(q.size(), 128);
            std::vector<ObjItem> bch;
            for (size_t i = 0; i < bn; ++i) { bch.push_back(q.front()); q.pop_front(); }
            std::vector<uint64_t> oa, osz;
            for (auto& o : bch) { oa.push_back(o.addr); osz.push_back(0x800); }
            std::vector<std::vector<uint8_t>> obuf;
            std::vector<bool> ook;
            batchRead(oa, osz, obuf, ook);
            probesUsed += static_cast<uint32_t>(bch.size());
            std::vector<uint64_t> childCands;
            std::vector<std::string> childVia;
            std::vector<uint64_t> childParent;
            uint32_t childDepth = 0;
            for (size_t i = 0; i < bch.size(); ++i) {
                if (!ook[i]) continue;
                auto& o = bch[i];
                std::vector<uint8_t> data = obuf[i];
                if (o.clsName == "String" && data.size() >= 0x14) {
                    int32_t slen = 0; std::memcpy(&slen, data.data() + 0x10, 4);
                    if (slen >= 0 && slen <= 2048) {
                        size_t need = 0x14 + static_cast<size_t>(slen) * 2;
                        if (need > data.size()) {
                            std::vector<uint8_t> more(need);
                            if (readExact(o.addr, more.data(), need)) data.swap(more);
                        }
                    }
                }
                uint64_t off = static_cast<uint64_t>(ob.tellp());
                ob.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
                bytesWritten += data.size();
                ++objectsDumped;
                oi << hexU(o.addr) << "," << hexU(o.klass) << "," << csvField(o.clsName) << ","
                   << off << "," << data.size() << "," << o.depth << "," << hexU(o.parent) << "," << csvField(o.via) << "\n";
                if (o.depth >= 4 || objectsDumped >= maxObjects) continue;
                for (size_t b = 0x10; b + 8 <= data.size() && childCands.size() < 4000; b += 8) {
                    uint64_t v = 0; std::memcpy(&v, data.data() + b, 8);
                    if (isUserPtr(v) && (v & 7ULL) == 0 && !seen.count(v)) {
                        childCands.push_back(v);
                        char offb[24]; std::snprintf(offb, sizeof(offb), "+0x%llX", static_cast<unsigned long long>(b));
                        childVia.push_back(o.clsName + offb);
                        childParent.push_back(o.addr);
                        childDepth = o.depth + 1;
                    }
                }
            }
            // Probe children in chunks with uniform parent/depth metadata tracked separately
            for (size_t base = 0; base < childCands.size() && objectsDumped + q.size() < maxObjects && probesUsed < maxProbes; base += 256) {
                size_t end = std::min(childCands.size(), base + 256);
                std::vector<uint64_t> a, sz;
                for (size_t i = base; i < end; ++i) { a.push_back(childCands[i]); sz.push_back(8); }
                std::vector<std::vector<uint8_t>> kb;
                std::vector<bool> kok;
                batchRead(a, sz, kb, kok);
                probesUsed += static_cast<uint32_t>(a.size());
                for (size_t i = base; i < end; ++i) {
                    if (!kok[i]) continue;
                    uint64_t kv = 0; std::memcpy(&kv, kb[i].data(), 8);
                    std::string cn = resolveName(kv);
                    if (junkName(cn) || cn == "String") continue;
                    uint64_t addr = childCands[i];
                    if (seen.insert(addr).second) {
                        uint32_t d = 1;
                        // depth from via string parent; find exact depth by queue safety (bounded anyway)
                        d = childDepth > 0 ? childDepth : 1;
                        q.push_back(ObjItem{addr, kv, childParent[i], d, cn, childVia[i]});
                        if (objectsDumped + q.size() >= maxObjects) break;
                    }
                }
            }
            if (objectsDumped % 1000 < 128) {
                ob.flush(); oi.flush();
                logMsg("[snapshot] objects=" + std::to_string(objectsDumped) + " q=" + std::to_string(q.size()) +
                       " probes=" + std::to_string(probesUsed) + " t=" + std::to_string(static_cast<int>(elapsed())) + "s");
            }
        }
        ob.close(); oi.close();
        std::ostringstream sum;
        sum << "OK snapshot saved to " << outDir
            << " images=" << images.size()
            << " cachedClasses=" << allClasses.size()
            << " fields=" << frefs.size()
            << " objectsDumped=" << objectsDumped
            << " bytesInObjectsBin=" << bytesWritten
            << " probesUsed=" << probesUsed
            << " elapsedSec=" << std::fixed << std::setprecision(1) << elapsed() << "\n";
        writeText(outDir + "\\summary.txt", sum.str());
        logMsg("[snapshot] DONE: " + sum.str());
        return sum.str() + "NOTE DEPRECATED derived CSV/objects.bin walker output; see README_DERIVED_CSV_DEPRECATED.txt (use tools/dump_live_snapshot.py or C++ GameReader)\n";
    }

    return "ERR unknown command: " + cmd + "\n";
}

static LONG WINAPI hostUnhandledExceptionFilter(EXCEPTION_POINTERS* info) {
    DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0;
    unsigned long long addr = (info && info->ExceptionRecord)
        ? static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress)) : 0ULL;
    const std::string path = g_baseDir + "\\crash_report.txt";
    FILE* f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") == 0 && f) {
        std::fprintf(f, "exceptionCode=0x%08lX exceptionAddress=0x%llX\n", code, addr);
        std::fflush(f);
        std::fclose(f);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

int main(int argc, char** argv) {
    SetUnhandledExceptionFilter(hostUnhandledExceptionFilter);
    SetConsoleCtrlHandler(nullptr, TRUE);
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        std::printf("usage: jcc_drv_host serve [baseDir] | send <cmd> [timeoutSec] | once <cmd>\n");
        return 2;
    }
    std::string mode = argv[1];
    if (mode == "serve") {
        if (argc > 2) g_baseDir = argv[2];
        std::string inbox = g_baseDir + "\\inbox";
        std::string work = g_baseDir + "\\work";
        std::error_code ec;
        fs::create_directories(inbox, ec);
        fs::create_directories(work, ec);
        writeText(g_baseDir + "\\status.txt", "LOADING\n");
        std::string r = initDriverNow();
        writeText(g_baseDir + "\\init_result.txt", r);
        writeText(g_baseDir + "\\status.txt", (r.rfind("OK", 0) == 0 ? "READY\n" : std::string("FAILED\n") + r));
        logMsg("[drv_host] serve loop started, inbox=" + inbox);
        bool quitHost = false;
        bool keepDriverOnExit = true;
        HANDLE hWake = CreateEventW(nullptr, TRUE, FALSE, L"Local\\JccDrvHostInboxEvent");
        uint64_t loopTicks = 0, lastBeatMs = 0;
        std::string lastCmdStem;
        while (!quitHost) {
            if (hWake) {
                WaitForSingleObject(hWake, 50);
                ResetEvent(hWake);
            } else {
                Sleep(20);
            }
            std::vector<fs::path> cmds;
            try {
                std::error_code iterEc;
                fs::directory_iterator it(inbox, iterEc), end;
                while (!iterEc && it != end) {
                    std::error_code fileEc;
                    if (it->is_regular_file(fileEc) && it->path().extension() == ".cmd") {
                        cmds.push_back(it->path());
                    }
                    it.increment(iterEc);
                }
            } catch (...) {
                cmds.clear();
            }
            std::sort(cmds.begin(), cmds.end());
            for (auto& p : cmds) {
                std::string stem = p.stem().string();
                std::ifstream in(p, std::ios::binary);
                std::stringstream ss; ss << in.rdbuf(); in.close();
                std::string cmdText = trim(ss.str());
                lastCmdStem = stem;
                if (cmdText == "snapshot" || cmdText.rfind("snapshot ", 0) == 0 ||
                    cmdText.rfind("snapshot\t", 0) == 0) {
                    g_progressPath = work + "\\" + stem + ".progress";
                    std::ofstream(g_progressPath, std::ios::trunc).close();
                } else {
                    g_progressPath.clear();
                }
                logMsg("[drv_host] CMD " + stem + ": " + cmdText);
                bool q = false, keep = true;
                std::string resp;
                try {
                    resp = executeCommand(cmdText, q, keep);
                } catch (const std::exception& e) {
                    resp = std::string("ERR exception: ") + e.what() + "\n";
                } catch (...) {
                    resp = "ERR unknown exception\n";
                }
                g_progressPath.clear();
                writeTextAtomic(work + "\\" + stem + ".rsp", resp);
                fs::remove(p, ec);
                logMsg("[drv_host] CMD " + stem + " finished: " + resp.substr(0, std::min<size_t>(resp.size(), 240)));
                if (q) { quitHost = true; keepDriverOnExit = keep; break; }
            }
            uint64_t nowMs = GetTickCount64();
            if (nowMs - lastBeatMs >= 1000) {
                lastBeatMs = nowMs;
                std::ostringstream hb;
                hb << "tick=" << ++loopTicks << " nowMs=" << nowMs << " lastCmd=" << lastCmdStem << "\n";
                writeText(g_baseDir + "\\heartbeat.txt", hb.str());
            }
        }
        if (hWake) CloseHandle(hWake);
        if (keepDriverOnExit && g_initialized) CvmSdkDisconnect(&g_ctx);
        writeText(g_baseDir + "\\status.txt", "EXITED\n");
        return 0;
    }
    if (mode == "send") {
        if (argc < 3) { std::printf("send needs command text\n"); return 2; }
        uint32_t timeoutSec = argc > 3 ? static_cast<uint32_t>(std::strtoul(argv[3], nullptr, 10)) : 180;
        std::string inbox = g_baseDir + "\\inbox";
        std::string work = g_baseDir + "\\work";
        std::error_code ec;
        fs::create_directories(inbox, ec);
        fs::create_directories(work, ec);
        uint64_t id = static_cast<uint64_t>(GetTickCount64()) * 1000ULL + (GetCurrentProcessId() % 1000ULL);
        std::string stem = std::to_string(id);
        std::string cmdPath = inbox + "\\" + stem + ".cmd";
        std::string tmpPath = inbox + "\\" + stem + ".tmp";
        std::string rspPath = work + "\\" + stem + ".rsp";
        std::string progPath = work + "\\" + stem + ".progress";
        writeText(tmpPath, argv[2]);
        fs::rename(tmpPath, cmdPath, ec);
        if (ec) { std::printf("failed to enqueue command\n"); return 2; }
        HANDLE hWakeCli = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\JccDrvHostInboxEvent");
        if (hWakeCli) { SetEvent(hWakeCli); CloseHandle(hWakeCli); }
        auto start = std::chrono::steady_clock::now();
        uint64_t progRead = 0;
        while (true) {
            std::ifstream pf(progPath, std::ios::binary);
            if (pf) {
                pf.seekg(static_cast<std::streamoff>(progRead));
                std::string tail((std::istreambuf_iterator<char>(pf)), std::istreambuf_iterator<char>());
                if (!tail.empty()) { std::printf("%s", tail.c_str()); std::fflush(stdout); progRead += tail.size(); }
            }
            std::ifstream rf(rspPath, std::ios::binary);
            if (rf) {
                std::stringstream ss; ss << rf.rdbuf();
                std::string content = ss.str();
                rf.close();
                fs::remove(rspPath, ec);
                fs::remove(progPath, ec);
                std::printf("%s", content.c_str());
                return content.rfind("OK", 0) == 0 ? 0 : 1;
            }
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (elapsed > timeoutSec) {
                std::printf("TIMEOUT waiting for response after %u seconds\n", timeoutSec);
                return 3;
            }
            Sleep(5);
        }
    }
    if (mode == "once") {
        bool q = false, keep = false;
        std::string r = executeCommand(argc > 2 ? argv[2] : "status", q, keep);
        std::printf("%s", r.c_str());
        return r.rfind("OK", 0) == 0 ? 0 : 1;
    }
    std::printf("unknown mode %s\n", mode.c_str());
    return 2;
}
