// jcc: formal read-only Observe / Advise CLI (ADR-001/013, docs/00, docs/04).
// Pure observation + advice text. No input modules, no target-process memory modification,
// no synthetic clicks/keys, no SDK linkage. Live reads go only through the resident host
// file-queue read client (drv::createHostClientReadBackend).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "app/runtime_controller.h"
#include "auto/picker.h"
#include "common/json.h"
#include "common/sha256.h"
#include "counter/id_catalog.h"
#include "counter/pool.h"
#include "drv/read_backend.h"
#include "game/counter_adapter.h"
#include "game/game_reader.h"
#include "game/snapshot_types.h"

namespace {

std::atomic<bool> g_ctrlStop{false};

BOOL WINAPI onConsoleCtrl(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_ctrlStop.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}

struct ConsoleCtrlGuard {
    bool installed = false;
    ConsoleCtrlGuard() {
        g_ctrlStop.store(false, std::memory_order_release);
        installed = ::SetConsoleCtrlHandler(onConsoleCtrl, TRUE) != 0;
    }
    ~ConsoleCtrlGuard() {
        if (installed) ::SetConsoleCtrlHandler(onConsoleCtrl, FALSE);
    }
    ConsoleCtrlGuard(const ConsoleCtrlGuard&) = delete;
    ConsoleCtrlGuard& operator=(const ConsoleCtrlGuard&) = delete;
};

void sleepInterruptible(uint64_t ms) {
    uint64_t done = 0;
    while (done < ms && !g_ctrlStop.load(std::memory_order_acquire)) {
        const uint64_t step = std::min<uint64_t>(50, ms - done);
        ::Sleep(static_cast<DWORD>(step));
        done += step;
    }
}

std::string u8(const wchar_t* w) {
    if (!w) return {};
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return {};
    std::string out(static_cast<size_t>(len), '\0');
    const int written = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
    if (written <= 0) return {};
    out.resize(static_cast<size_t>(written - 1));
    return out;
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string normalizeSlashes(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

std::string parentPath(const std::string& p) {
    const std::string n = normalizeSlashes(p);
    const size_t pos = n.find_last_of('/');
    if (pos == std::string::npos) return {};
    if (pos == 0) return n.size() > 1 ? n.substr(0, 1) : n;
    if (pos == 2 && n.size() >= 3 && n[1] == ':') return n.substr(0, 3);
    return n.substr(0, pos);
}

bool fileReadable(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return in.good();
}

std::string currentDirU8() {
    wchar_t buf[4096];
    const DWORD n = ::GetCurrentDirectoryW(4096, buf);
    if (n == 0 || n >= 4096) return {};
    return normalizeSlashes(u8(buf));
}

std::string exeDirU8() {
    wchar_t buf[4096];
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, 4096);
    if (n == 0 || n >= 4096) return {};
    return parentPath(normalizeSlashes(u8(buf)));
}

bool isRepoRoot(const std::string& dir) {
    if (dir.empty()) return false;
    return fileReadable(dir + "/data/sets/S20/19.19.3/manifest.json");
}

std::string findRepoRoot() {
    for (const std::string& start : {currentDirU8(), exeDirU8()}) {
        std::string cur = normalizeSlashes(start);
        for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
            if (isRepoRoot(cur)) return cur;
            const std::string next = parentPath(cur);
            if (next.empty() || next == cur) break;
            cur = next;
        }
    }
    return "D:/jcc";
}

std::string joinPath(const std::string& dir, const std::string& name) {
    std::string d = dir;
    while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
    return d + "/" + name;
}

bool ensureDirRecursive(const std::string& dirU8) {
    std::wstring w = widen(dirU8);
    if (w.empty()) return false;
    std::replace(w.begin(), w.end(), L'/', L'\\');
    while (w.size() > 3 && w.back() == L'\\') w.pop_back();

    std::wstring cur;
    for (size_t i = 0; i <= w.size(); ++i) {
        const bool atEnd = (i == w.size());
        const wchar_t c = atEnd ? L'\0' : w[i];
        if (atEnd || c == L'\\') {
            const std::wstring target = cur;
            const bool isDriveRoot = (target.size() == 2 && target[1] == L':');
            if (!target.empty() && !isDriveRoot) {
                if (::CreateDirectoryW(target.c_str(), nullptr) == 0) {
                    const DWORD err = ::GetLastError();
                    if (err != ERROR_ALREADY_EXISTS) return false;
                }
                const DWORD attr = ::GetFileAttributesW(target.c_str());
                if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;
            }
            if (!atEnd) cur.push_back(L'\\');
        } else {
            cur.push_back(c);
        }
    }
    return !w.empty();
}

bool writeTextFileUtf8(const std::string& path, const std::string& content) {
    const size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos && slash > 0) {
        if (!ensureDirRecursive(path.substr(0, slash))) return false;
    }
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out.good()) return false;
    }
    return true;
}

bool readTextFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    if (out.size() >= 3 && static_cast<unsigned char>(out[0]) == 0xEF &&
        static_cast<unsigned char>(out[1]) == 0xBB && static_cast<unsigned char>(out[2]) == 0xBF) {
        out.erase(0, 3);
    }
    return true;
}

std::string trimCopy(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string hexU64(uint64_t v) {
    static const char* kHex = "0123456789ABCDEF";
    char buf[16];
    for (int i = 15; i >= 0; --i) {
        buf[i] = kHex[v & 0xFULL];
        v >>= 4;
    }
    size_t first = 0;
    while (first < 15 && buf[first] == '0') ++first;
    return std::string(buf + first, 16 - first);
}

std::string optIntOrUnknown(const std::optional<int>& v) {
    return v.has_value() ? std::to_string(*v) : std::string("未知");
}

jcc::json::Value jnum(int64_t v) { return jcc::json::Value::num(v); }
jcc::json::Value jnumu(uint64_t v) { return jcc::json::Value::numU(v); }

bool parseUnsignedStrict(const std::wstring& s, uint64_t maxVal, uint64_t& out) {
    if (s.empty()) return false;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
    }
    wchar_t* end = nullptr;
    const unsigned long long v = std::wcstoull(s.c_str(), &end, 10);
    if (end != s.c_str() + s.size() || v > maxVal) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

bool parseSignedStrict(const std::wstring& s, int64_t minV, int64_t maxV, int64_t& out) {
    if (s.empty()) return false;
    size_t i = 0;
    if (s[0] == L'-') i = 1;
    if (i >= s.size()) return false;
    for (; i < s.size(); ++i) {
        if (s[i] < L'0' || s[i] > L'9') return false;
    }
    wchar_t* end = nullptr;
    const long long v = std::wcstoll(s.c_str(), &end, 10);
    if (end != s.c_str() + s.size() || v < minV || v > maxV) return false;
    out = static_cast<int64_t>(v);
    return true;
}

bool parseWishlistList(const std::string& csv, std::vector<int32_t>& out, std::string& err) {
    out.clear();
    size_t pos = 0;
    while (true) {
        const size_t comma = csv.find(',', pos);
        const std::string token = trimCopy(csv.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        if (token.empty()) {
            err = "wishlist 含空项: " + csv;
            return false;
        }
        uint64_t v = 0;
        bool digitsOnly = true;
        for (char c : token) {
            if (c < '0' || c > '9') { digitsOnly = false; break; }
        }
        if (!digitsOnly) {
            err = "wishlist 项非正整数: " + token;
            return false;
        }
        v = std::strtoull(token.c_str(), nullptr, 10);
        if (v == 0 || v > 2147483647ULL) {
            err = "wishlist poolKey 超出 1..2147483647: " + token;
            return false;
        }
        out.push_back(static_cast<int32_t>(v));
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return !out.empty();
}

struct CliArgs {
    bool help = false;
    bool selfCheck = false;
    bool once = false;
    bool watch = false;
    bool replay = false;
    bool observeBuy = false;

    bool bad = false;
    std::string badMsg;

    std::string replayPath;
    std::string jsonPath;
    std::string rulesetDir;
    std::string outDir;
    std::wstring imageNameW = L"jkchess_hd.exe";

    uint32_t pid = 0;
    bool pidSet = false;
    int intervalMs = 200;
    int count = 0;
    int durationSec = 0;
    int timeoutSec = 180;

    std::vector<int32_t> wishlist;
    bool wishlistSet = false;
    int goldFloor = 0;
    bool goldFloorSet = false;
    int targetStar = 3;
    bool targetStarSet = false;
    int expectGold = 0;
    bool expectGoldSet = false;
};

CliArgs parseArgs(int argc, wchar_t** argv) {
    CliArgs a;
    auto fail = [&](const std::string& msg) {
        if (!a.bad) {
            a.bad = true;
            a.badMsg = msg;
        }
    };
    auto needValue = [&](int& i, const std::wstring& inlineVal, bool hasInline, const wchar_t* optName) -> std::wstring {
        if (hasInline) return inlineVal;
        if (i + 1 >= argc) {
            fail("选项缺少参数值: " + u8(optName));
            return {};
        }
        ++i;
        return argv[i];
    };

    for (int i = 1; i < argc; ++i) {
        std::wstring tok = argv[i];
        std::wstring name = tok;
        std::wstring inlineVal;
        bool hasInline = false;
        if (tok.rfind(L"--", 0) == 0) {
            const size_t eq = tok.find(L'=');
            if (eq != std::wstring::npos) {
                name = tok.substr(0, eq);
                inlineVal = tok.substr(eq + 1);
                hasInline = true;
            }
        }

        if (name == L"--help" || name == L"-h") {
            a.help = true;
        } else if (name == L"--self-check") {
            a.selfCheck = true;
        } else if (name == L"--once") {
            a.once = true;
        } else if (name == L"--watch") {
            a.watch = true;
        } else if (name == L"--observe-buy") {
            a.observeBuy = true;
        } else if (name == L"--replay") {
            a.replay = true;
            a.replayPath = u8(needValue(i, inlineVal, hasInline, L"--replay").c_str());
            if (a.replayPath.empty() && !hasInline && a.bad) return a;
            if (a.replayPath.empty()) fail("--replay 路径不能为空");
        } else if (name == L"--json") {
            a.jsonPath = u8(needValue(i, inlineVal, hasInline, L"--json").c_str());
            if (a.jsonPath.empty()) fail("--json 路径不能为空");
        } else if (name == L"--ruleset-dir") {
            a.rulesetDir = normalizeSlashes(u8(needValue(i, inlineVal, hasInline, L"--ruleset-dir").c_str()));
            if (a.rulesetDir.empty()) fail("--ruleset-dir 不能为空");
        } else if (name == L"--out-dir") {
            a.outDir = u8(needValue(i, inlineVal, hasInline, L"--out-dir").c_str());
            if (a.outDir.empty()) fail("--out-dir 不能为空");
        } else if (name == L"--name") {
            a.imageNameW = needValue(i, inlineVal, hasInline, L"--name");
            if (a.imageNameW.empty()) fail("--name 不能为空");
        } else if (name == L"--pid") {
            uint64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--pid");
            if (!a.bad && (!parseUnsignedStrict(val, 0xFFFFFFFFULL, v) || v == 0)) {
                fail("--pid 必须是 1..4294967295 的整数");
            }
            if (!a.bad) { a.pid = static_cast<uint32_t>(v); a.pidSet = true; }
        } else if (name == L"--interval-ms") {
            uint64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--interval-ms");
            if (!a.bad && (!parseUnsignedStrict(val, 1000000ULL, v) || v < 50 || v > 5000)) {
                fail("--interval-ms 合法范围为 50..5000");
            }
            if (!a.bad) a.intervalMs = static_cast<int>(v);
        } else if (name == L"--count") {
            uint64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--count");
            if (!a.bad && (!parseUnsignedStrict(val, 10000000ULL, v))) {
                fail("--count 必须是 >=0 的整数（0 表示不限）");
            }
            if (!a.bad) a.count = static_cast<int>(v);
        } else if (name == L"--duration-sec") {
            uint64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--duration-sec");
            if (!a.bad && (!parseUnsignedStrict(val, 86400ULL, v))) {
                fail("--duration-sec 必须是 0..86400 的整数（0 表示不限）");
            }
            if (!a.bad) a.durationSec = static_cast<int>(v);
        } else if (name == L"--timeout-sec") {
            uint64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--timeout-sec");
            if (!a.bad && (!parseUnsignedStrict(val, 100000ULL, v) || v < 5 || v > 900)) {
                fail("--timeout-sec 合法范围为 5..900");
            }
            if (!a.bad) a.timeoutSec = static_cast<int>(v);
        } else if (name == L"--gold-floor") {
            int64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--gold-floor");
            if (!a.bad && (!parseSignedStrict(val, 0, 1000000, v))) {
                fail("--gold-floor 必须是 0..1000000 的整数");
            }
            if (!a.bad) { a.goldFloor = static_cast<int>(v); a.goldFloorSet = true; }
        } else if (name == L"--target-star") {
            int64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--target-star");
            if (!a.bad && (!parseSignedStrict(val, 1, 4, v))) {
                fail("--target-star 合法范围为 1..4");
            }
            if (!a.bad) { a.targetStar = static_cast<int>(v); a.targetStarSet = true; }
        } else if (name == L"--expect-gold") {
            int64_t v = 0;
            const std::wstring val = needValue(i, inlineVal, hasInline, L"--expect-gold");
            if (!a.bad && (!parseSignedStrict(val, 0, 100000000, v))) {
                fail("--expect-gold 必须是 >=0 的整数");
            }
            if (!a.bad) { a.expectGold = static_cast<int>(v); a.expectGoldSet = true; }
        } else if (name == L"--wishlist") {
            const std::string val = u8(needValue(i, inlineVal, hasInline, L"--wishlist").c_str());
            std::string err;
            if (!val.empty()) {
                if (!parseWishlistList(val, a.wishlist, err)) {
                    fail(err);
                } else {
                    a.wishlistSet = true;
                }
            } else if (!a.bad) {
                fail("--wishlist 不能为空");
            }
        } else {
            fail("未知参数: " + u8(tok.c_str()));
        }
    }
    return a;
}

void printUsage() {
    std::cout <<
R"(jcc — 纯只读 Observe / Advise 建议层命令行工具
边界声明（ADR-001/013）：本工具只读取常驻宿主提供的只读内存视图并给出文字建议；
绝不向游戏写内存，绝不注入，绝不模拟点击/按键/刷新/购买/解锁。
本工具通过常驻宿主（jcc_drv_host）读取：请先运行 python tools/start_driver_host.py。
驱动鉴权材料（JCC_DRIVER_KEY / driver_key.txt）由宿主侧启动时自行读取使用；
jcc 客户端不读取、不打印任何卡密值，也不直接打开目标进程句柄。

用法与模式（每次运行选一种模式，未指定模式时仅打印本帮助，不会连驱动）：
  jcc --help | -h
  jcc --self-check [--ruleset-dir DIR]
      纯离线自检：IdCatalog 规则集 bundle 校验 + Pool 加载/概率 + Picker 购买评估。不连宿主/驱动。
  jcc --once [--pid PID | --name IMAGE] [--ruleset-dir DIR] [--json PATH]
             [--wishlist k1,k2,...] [--gold-floor N] [--target-star S] [--expect-gold N]
      单次只读快照与中文对局报告（含金币解密/镜像/UI 文本、逐槽商店、卡池 m_iCount 平面、
      玩家/镜像隔离统计、warnings/conflicts）。可选 --json 导出快照 JSON。
      可选 --wishlist/--gold-floor 触发纯文字买牌建议（标注不自动操作）。
      若指定 --expect-gold N：要求逻辑金币==N、镜像一致、cryptoRemaindersOk，且 UI 金币可用时 UI 值==N。
  jcc --watch [--interval-ms 200] [--count N] [--duration-sec S] [--pid PID | --name IMAGE]
      只读循环观察。--interval-ms 范围 50..5000（默认 200）。默认最多 20 轮（防止自动化挂死）；
      指定 --count N 跑 N 轮（0 表示不限轮数，此时若也无 --duration-sec 则默认 20 轮），
      指定 --duration-sec S 限制最长秒数。支持 Ctrl+C 干净退出。
  jcc --replay FILE [--wishlist k1,k2,...] [--gold-floor N] [--target-star S] [--json PATH]
      完全离线回放（绝不打开宿主/驱动连接）。支持三种格式：
        1) JSON 数组 [ {...}, {...} ]
        2) 单个 JSON 对象 {...}，或含 "snapshots": [...] 数组的对象
        3) JSON Lines（每行一个快照 JSON 对象）
      未传 --wishlist 时默认取第一张有效快照首个 poolKey>0 的商店槽作为演示 wishlist 并打印说明。
      内部对同一序列执行两次 RuntimeController::replayAdvice 并断言结果完全一致（确定性自检）。
  jcc --observe-buy [--timeout-sec 180] [--expect-gold N] [--out-dir DIR] [--pid PID]
      P1 手动买牌前后闭环观察器：【你手动在游戏里点买 1 张牌，工具只读观察，绝不替你点击或刷新】。
      --timeout-sec 范围 5..900（默认 180），--expect-gold 用于复核基线金币（不符则 fail-closed）。
      证据输出到 --out-dir（默认 <repo>/data/dumps/live/buy-observe-<YYYYMMDD-HHMMSS>）：
        before.json, after.json, summary.json, sha256_manifest.json。
      核验项：池节点 m_iCount 按星级扣减、金币精确扣减且镜像/余数校验通过、商店原 offer 消失或 token 更换、
      sceneEpoch/processEpoch 未跨代际；UI 金币第二平面可用时必须一致；iLeftCount 仅作镜像观察记录。

公共选项：
  --pid PID            指定目标 PID（默认按进程名查找）
  --name IMAGE         目标进程映像名（默认 jkchess_hd.exe）
  --ruleset-dir DIR    规则集目录（默认自动定位 <repo>/data/sets/S20/19.19.3）
  --wishlist k1,k2     逗号分隔 poolKey 优先级列表（越靠前优先级越高）
  --gold-floor N       购买后最低保留金币底线
  --target-star S      目标星级（默认 3）
  --json PATH          将快照 JSON（--once）或回放结果 JSON（--replay）写入指定文件

退出码约定：
  0 = 成功闭环 / 正常完成（--help、--self-check、--replay 确定性通过、--once 校验通过、观察闭环 ok）
  1 = 校验失败 / 快照无效未进对局 / fail-closed 跨代际 / 证据写入失败（含 --observe-buy 基线或 epoch 失败）
  2 = 参数错误、宿主后端 open 失败或目标进程未找到（--replay 文件解析失败/0 个快照也返回 2）
  3 = --observe-buy 观察超时（预算内未捕获干净单次买牌，工具未做任何自动重试或点击）
)";
}

class NullReadBackend final : public jcc::drv::IReadBackend {
public:
    bool open() override { return false; }
    void close() override {}
    bool isOpen() const override { return false; }
    uint32_t findProcess(const wchar_t*) override { return 0; }
    std::vector<jcc::drv::ProcessInfoEntry> listProcesses() override { return {}; }
    bool attach(uint32_t, uint64_t) override { return false; }
    uint32_t attachedPid() const override { return 0; }
    bool processIdentity(jcc::drv::ProcessIdentity&) override { return false; }
    bool moduleBase(const wchar_t*, jcc::drv::ReadModuleInfo&) override { return false; }
    bool read(uint64_t, void*, size_t) override { return false; }
    bool readScatter(std::vector<jcc::drv::ScatterEntry>&) override { return false; }
};

class NullSnapshotSource final : public jcc::game::ISnapshotSource {
public:
    bool bindProcess(uint32_t, uint64_t) override { return false; }
    void unbind() override {}
    bool isBound() const override { return false; }
    uint32_t pid() const override { return 0; }
    jcc::game::GameSnapshot poll() override {
        jcc::game::GameSnapshot s;
        s.validForRead = false;
        s.stale = true;
        s.staleReason = "NullSnapshotSource offline replay stub";
        return s;
    }
    uint64_t sceneEpoch() const override { return 0; }
    uint64_t processEpoch() const override { return 0; }
    const std::string& lastError() const override {
        static const std::string kErr = "offline null snapshot source";
        return kErr;
    }
};

std::string resolvedRulesetDir(const CliArgs& args) {
    if (!args.rulesetDir.empty()) return normalizeSlashes(args.rulesetDir);
    return findRepoRoot() + "/data/sets/S20/19.19.3";
}

bool openLiveBackendAndFindPid(const CliArgs& args,
                               std::unique_ptr<jcc::drv::IReadBackend>& be,
                               uint32_t& pidOut,
                               int& errCode) {
    be = jcc::drv::createHostClientReadBackend();
    if (!be || !be->open()) {
        std::cout << "[FAIL] 无法连接常驻只读宿主后端: " << (be ? be->lastError() : std::string("create failed")) << "\n"
                  << "请先启动常驻宿主：python tools/start_driver_host.py\n";
        errCode = 2;
        return false;
    }
    uint32_t pid = args.pidSet ? args.pid : be->findProcess(args.imageNameW.c_str());
    if (pid == 0) {
        std::cout << "未找到目标进程（jkchess_hd.exe 当前未运行？大厅/对局需游戏已启动）"
                  << (args.imageNameW != L"jkchess_hd.exe" ? (" 查找名=" + u8(args.imageNameW.c_str())) : "")
                  << "\n";
        errCode = 2;
        return false;
    }
    pidOut = pid;
    return true;
}

jcc::game::GameReaderConfig makeReaderConfig(const CliArgs& args, uint64_t pollMs = 200) {
    jcc::game::GameReaderConfig rcfg;
    const std::string rs = resolvedRulesetDir(args);
    rcfg.rulesetDir = rs;
    rcfg.layoutBaselinePath = joinPath(rs, "layout_baseline.json");
    rcfg.pollIntervalMs = pollMs;
    rcfg.poolRefreshMs = 1000;
    rcfg.enableAutoEligibility = false; // Advise/Observe mode: never arm
    rcfg.enableUiCrossCheck = true;
    return rcfg;
}

int runSelfCheck(const CliArgs& args) {
    const std::string dir = resolvedRulesetDir(args);
    std::cout << "[self-check] rulesetDir=" << dir << " (纯离线，不连接宿主/驱动)\n";

    jcc::counter::IdCatalog cat;
    std::string err;
    if (!cat.loadBundleDir(dir, &err)) {
        std::cout << "[FAIL] IdCatalog loadBundleDir 失败: " << err << "\n";
        return 1;
    }

    auto checkStep = [](bool ok, const std::string& label) {
        if (!ok) std::cout << "[FAIL] " << label << "\n";
        return ok;
    };

    const int64_t expectedInit[5] = {30, 25, 18, 10, 9};
    for (int tier = 1; tier <= 5; ++tier) {
        const auto v = cat.poolInitialCopies(tier);
        if (!checkStep(v.has_value() && *v == expectedInit[tier - 1],
                       "poolInitialCopies(" + std::to_string(tier) + ") != " + std::to_string(expectedInit[tier - 1]))) {
            return 1;
        }
    }

    const auto w4 = cat.levelWeightsPercent(4);
    if (!checkStep(w4.has_value() && w4->size() == 5, "levelWeightsPercent(4) 存在且长度为 5")) return 1;
    const double expW4[5] = {55.0, 30.0, 15.0, 0.0, 0.0};
    for (size_t i = 0; i < 5; ++i) {
        if (!checkStep(std::fabs((*w4)[i] - expW4[i]) < 1e-9,
                       "levelWeightsPercent(4)[" + std::to_string(i) + "] 值不符")) {
            return 1;
        }
    }
    if (!checkStep(!cat.levelWeightsPercent(11).has_value(), "levelWeightsPercent(11) 应为 nullopt")) return 1;

    const int64_t expConsumed[3] = {1, 3, 9};
    for (int star = 1; star <= 3; ++star) {
        const auto c = cat.poolCopiesConsumed(star);
        if (!checkStep(c.has_value() && *c == expConsumed[star - 1],
                       "poolCopiesConsumed(" + std::to_string(star) + ") 不符")) {
            return 1;
        }
    }
    if (!checkStep(!cat.poolCopiesConsumed(4).has_value(), "poolCopiesConsumed(4) 应为 nullopt")) return 1;
    if (!checkStep(cat.costTierCount() == 5, "costTierCount() == 5")) return 1;
    if (!checkStep(cat.shopSlots() == 5, "shopSlots() == 5")) return 1;

    jcc::counter::Pool pool;
    std::string perr;
    if (!checkStep(pool.loadFromCatalog(cat, &perr), "Pool::loadFromCatalog: " + perr)) return 1;
    std::cout << "[self-check] Pool champions=" << pool.champions().size()
              << " hasOdds(4)=" << pool.hasOdds(4) << " hasOdds(11)=" << pool.hasOdds(11) << "\n";
    if (!checkStep(!pool.champions().empty(), "pool.champions() 非空")) return 1;
    if (!checkStep(pool.hasOdds(4), "pool.hasOdds(4)")) return 1;
    if (!checkStep(!pool.hasOdds(11), "!pool.hasOdds(11)")) return 1;

    pool.setLevel(4);
    if (!checkStep(pool.oddsStatus() == jcc::counter::EstimateStatus::Ok,
                   "pool.setLevel(4) 后 oddsStatus()==EstimateStatus::Ok")) {
        return 1;
    }

    jcc::counter::Snapshot emptySnap;
    emptySnap.capturedAtMs = 1000;
    pool.recount(emptySnap, 1000);
    if (!checkStep(pool.consistent(), "空占用 recount 后 pool.consistent()")) return 1;

    const auto& firstChamp = pool.champions().front();
    const int64_t poolKey = firstChamp.id;
    const int shopCost = (firstChamp.shopPrice.has_value() && *firstChamp.shopPrice > 0)
                             ? *firstChamp.shopPrice
                             : 1;

    jcc::pick::Picker picker(pool);
    jcc::pick::Config pc;
    pc.wishlist = {static_cast<int32_t>(poolKey)};
    pc.goldFloor = 0;
    pc.targetStar = 3;
    pc.maxAgeMs = 500;
    if (!checkStep(picker.setConfig(pc), "picker.setConfig")) return 1;

    jcc::pick::PickContext ctx;
    jcc::pick::PickShopSlot slot;
    slot.slotIndex = 0;
    slot.definitionId = static_cast<int32_t>(poolKey <= 0x7FFFFFFFLL ? poolKey : 1);
    slot.poolKey = poolKey;
    slot.star = 1;
    slot.shopCost = shopCost;
    slot.availability = jcc::pick::SlotAvailability::Available;
    slot.offerToken = 0x5E1F0001ULL;
    ctx.shopSlots.push_back(slot);
    ctx.gold = std::max(20, shopCost + 10);
    ctx.benchFree = 5;
    ctx.benchCapacity = 9;
    ctx.capturedAtMs = 1000;
    ctx.nowMonoMs = 1000;
    ctx.snapshotSeq = 1;

    const jcc::pick::BuyDecision bd = picker.evaluate(ctx);
    if (!checkStep(bd.buy && bd.expectedCost == shopCost && bd.slotIndex == 0,
                   "Picker::evaluate 应给出 buy=true 且 expectedCost/槽位正确 (detail=" + bd.detailCode + ")")) {
        return 1;
    }

    std::cout << "[ OK ] self-check passed (ruleset + Pool + Picker, offline)\n";
    return 0;
}

std::string formatPoolWeights(const std::vector<int>& w) {
    std::ostringstream ss;
    for (size_t i = 0; i < w.size(); ++i) {
        if (i) ss << "/";
        ss << w[i];
    }
    return ss.str();
}

void printOnceReport(const jcc::game::GameSnapshot& snap, const std::string& rulesetDir) {
    const uint64_t wallMs = jcc::drv::steadyNowMs();
    std::cout << "================ jcc --once 只读快照报告 ================\n";
    std::cout << "[摘要] wallSteadyMs=" << wallMs
              << " captureDurationMs=" << snap.captureDurationMs
              << " pid=" << snap.pid
              << " cr3=0x" << hexU64(snap.cr3)
              << " cso=0x" << hexU64(snap.csoAddr)
              << " csoClass=" << snap.csoClassName
              << " mySeat=" << snap.mySeatId
              << " turnState=" << snap.turnState
              << " phase=" << static_cast<int>(snap.phase)
              << " sceneEpoch=" << snap.sceneEpoch
              << " processEpoch=" << snap.processEpoch
              << " localSeq=" << snap.localSeq
              << " shopRevision=" << snap.shopRevision
              << " validForRead=" << (snap.validForRead ? 1 : 0)
              << " validForAuto=" << (snap.validForAuto ? 1 : 0)
              << " layoutVerified=" << (snap.layoutVerified ? 1 : 0) << "\n";

    std::cout << "[金币/属性] gold(解密)=" << snap.gold
              << " goldMirror(镜像)=" << snap.goldMirror
              << " M=0x" << hexU64(snap.cryptoM)
              << " X=0x" << hexU64(snap.cryptoX)
              << " level=" << snap.level
              << " exp=" << snap.exp
              << " hp=" << snap.hp
              << " refreshCost=" << optIntOrUnknown(snap.refreshCost) << "\n";
    std::cout << "[锁店/校验] shopLockKnown=" << (snap.shopLockKnown ? 1 : 0)
              << " shopLocked=" << (snap.shopLocked ? 1 : 0)
              << " cryptoRemaindersOk=" << (snap.cryptoRemaindersOk ? 1 : 0)
              << " goldMirrorMatch=" << (snap.goldMirrorMatch ? 1 : 0)
              << " expMirrorMatch=" << (snap.expMirrorMatch ? 1 : 0)
              << " lifeMirrorMatch=" << (snap.lifeMirrorMatch ? 1 : 0) << "\n";

    std::cout << "[UI金币平面] uiGoldAvailable=" << (snap.uiGoldAvailable ? 1 : 0)
              << " uiGoldText='" << snap.uiGoldText << "'"
              << " uiGoldValue=" << snap.uiGoldValue
              << " uiGoldMatches=" << (snap.uiGoldMatches ? 1 : 0) << "\n";
    std::cout << "[金币目测对照] 逻辑解密金币=" << snap.gold << "（镜像=" << snap.goldMirror
              << "），UI Il2CppString 文本='" << snap.uiGoldText
              << "'。请直接看游戏画面金币数字：一致可带 --expect-gold <数字> 复核闭环。\n";

    std::cout << "[商店逐槽] 槽数=" << snap.shop.size() << " shopListSize=" << snap.shopListSize
              << " uiShopSlotsMatched=" << snap.uiShopSlotsMatched << "/" << snap.uiShopSlotsChecked << "\n";
    for (const auto& s : snap.shop) {
        std::cout << "槽" << (s.iPos + 1) << "(iPos=" << s.iPos << ")"
                  << ": name=" << s.name
                  << " uiName='" << s.uiNameText << "'"
                  << " conf=" << s.definitionId
                  << " poolKey=" << s.poolKey
                  << " star=" << s.star
                  << " cost=" << s.cost
                  << " left(iLeftCount)=" << s.leftCount
                  << " poolM_iCount=" << s.poolNodeCount
                  << " uiMoney='" << s.uiMoneyText << "'"
                  << " uiSlotMatched=" << (s.uiSlotMatched ? 1 : 0)
                  << " offerToken=0x" << hexU64(s.offerToken) << "\n";
    }

    std::cout << "[卡池平面] poolNodes.size()=" << snap.poolNodes.size() << "\n";
    jcc::counter::IdCatalog cat;
    std::string catErr;
    const bool catOk = cat.loadBundleDir(rulesetDir, &catErr);
    for (const auto& kv : snap.poolSummaryByQuality) {
        const int q = kv.first;
        const auto& sum = kv.second;
        int64_t perKind = 0;
        bool perKindKnown = false;
        if (catOk) {
            const auto v = cat.poolInitialCopies(q);
            if (v.has_value()) { perKind = *v; perKindKnown = true; }
        } else if (q >= 1 && q <= 5) {
            static const int64_t kFallbackInit[5] = {30, 25, 18, 10, 9};
            perKind = kFallbackInit[q - 1];
            perKindKnown = true;
        }
        const int64_t expectedSum = static_cast<int64_t>(sum.kinds) * perKind;
        const bool initMatches = perKindKnown && (sum.sumInit == expectedSum);
        std::cout << "  quality=" << q << " [kinds=" << sum.kinds
                  << ", sumCount=" << sum.sumCount
                  << ", sumInit=" << sum.sumInit << "]"
                  << " expectedInit(" << sum.kinds << "x" << perKind << ")=" << expectedSum
                  << " sumInitMatchesExpected=" << (initMatches ? 1 : 0) << "\n";
    }
    std::set<int64_t> poolKeys;
    for (const auto& pn : snap.poolNodes) {
        poolKeys.insert(pn.poolKey > 0 ? pn.poolKey : pn.confID);
    }
    std::cout << "  localLevelWeightsPercent="
              << (snap.localLevelWeightsPercent.empty() ? std::string("未知")
                                                         : formatPoolWeights(snap.localLevelWeightsPercent))
              << " 池键总数=" << poolKeys.size()
              << " lastPoolReadAtMs=" << snap.lastPoolReadAtMs << "\n";

    std::cout << "[玩家/镜像隔离] mVecPlayerCount=" << snap.mVecPlayerCount
              << " mirrorPlayerCount=" << snap.mirrorPlayerCount
              << " players.size()=" << snap.players.size()
              << "（说明：players 只取 m_vecPlayer 数 " << snap.players.size()
              << "，m_mirroPlayer 镜像表已隔离不计入）\n  座位 chairId: ";
    for (size_t i = 0; i < snap.players.size(); ++i) {
        if (i) std::cout << " ";
        const auto& p = snap.players[i];
        std::cout << p.chairId << ((p.isLocal || p.chairId == snap.mySeatId) ? "*" : "");
    }
    std::cout << "\n";

    int localBoard = 0, localBench = 0, nonPoolUnits = 0;
    for (const auto& u : snap.units) {
        if (!u.poolEligible) ++nonPoolUnits;
        if (!u.isMirror && u.ownerChairId == snap.mySeatId) {
            if (u.onBench) ++localBench;
            else ++localBoard;
        }
    }
    std::cout << "  本机棋盘单位数=" << localBoard << " 本机备战席单位数=" << localBench
              << " 非池/召唤物(!poolEligible)单位数=" << nonPoolUnits
              << " units 总数=" << snap.units.size() << "\n";

    std::cout << "[warnings] count=" << snap.warnings.size() << "\n";
    for (size_t i = 0; i < snap.warnings.size() && i < 12; ++i) {
        std::cout << "  - " << snap.warnings[i] << "\n";
    }
    if (snap.warnings.size() > 12) std::cout << "  ... 其余 " << (snap.warnings.size() - 12) << " 条省略\n";

    std::cout << "[conflicts] count=" << snap.conflicts.size() << "\n";
    for (size_t i = 0; i < snap.conflicts.size() && i < 12; ++i) {
        std::cout << "  - " << snap.conflicts[i] << "\n";
    }
    if (snap.conflicts.size() > 12) std::cout << "  ... 其余 " << (snap.conflicts.size() - 12) << " 条省略\n";
}

void printLiveAdviceOnce(const jcc::game::GameSnapshot& snap, const std::string& rulesetDir, const CliArgs& args) {
    jcc::counter::IdCatalog cat;
    std::string err;
    if (!cat.loadBundleDir(rulesetDir, &err)) {
        std::cout << "[Advise] 规则集加载失败，跳过建议计算: " << err << "\n";
        return;
    }
    jcc::counter::Pool pool;
    if (!pool.loadFromCatalog(cat, &err)) {
        std::cout << "[Advise] Pool 加载失败，跳过建议计算: " << err << "\n";
        return;
    }
    jcc::game::applySnapshotToPoolCounts(snap, pool);
    pool.recount(jcc::game::toCounterSnapshot(snap, cat, true), static_cast<int64_t>(snap.capturedAtMs));

    jcc::pick::Picker picker(pool);
    jcc::pick::Config pc;
    pc.wishlist = args.wishlist;
    pc.goldFloor = args.goldFloorSet ? args.goldFloor : 0;
    pc.targetStar = args.targetStarSet ? args.targetStar : 3;
    pc.maxAgeMs = static_cast<int64_t>(snap.ttlMs != 0 ? snap.ttlMs : 500ULL);
    picker.setConfig(pc);

    jcc::pick::PickContext ctx = jcc::app::RuntimeController::makePickContext(
        snap, static_cast<int64_t>(snap.capturedAtMs));
    const jcc::pick::BuyDecision bd = picker.evaluate(ctx);
    std::cout << "[Advise 建议，不自动操作] buy=" << (bd.buy ? 1 : 0)
              << " slot=" << bd.slotIndex
              << " detail=" << bd.detailCode
              << " cost=" << bd.expectedCost
              << " offerToken=0x" << hexU64(bd.offerToken)
              << " rationale=" << bd.rationale << "\n";
}

int runOnce(const CliArgs& args) {
    std::unique_ptr<jcc::drv::IReadBackend> be;
    uint32_t pid = 0;
    int errCode = 2;
    if (!openLiveBackendAndFindPid(args, be, pid, errCode)) return errCode;

    jcc::game::GameReaderConfig rcfg = makeReaderConfig(args, 200);
    jcc::game::GameReader gr(*be, rcfg);
    if (!gr.bindProcess(pid, 0)) {
        std::cout << "[FAIL] bindProcess(" << pid << ") 失败: " << gr.lastError() << "\n";
        return 1;
    }

    gr.discoverRoots(false);
    jcc::game::GameSnapshot snap = gr.poll();
    for (int attempt = 0; attempt < 2 && !snap.validForRead; ++attempt) {
        ::Sleep(300);
        snap = gr.poll();
    }

    if (!snap.validForRead) {
        std::cout << "[FAIL] --once 未获得 validForRead 快照（已重试）\n"
                  << "  staleReason=" << snap.staleReason << "\n"
                  << "  lastError=" << gr.lastError() << "\n"
                  << "  inMatch=" << (snap.inMatch ? 1 : 0)
                  << " cso=0x" << hexU64(snap.csoAddr)
                  << " csoClass=" << snap.csoClassName
                  << " turnState=" << snap.turnState
                  << " sceneEpoch=" << snap.sceneEpoch
                  << " processEpoch=" << snap.processEpoch << "\n"
                  << "说明：若当前在大厅/尚未进入对局，没有 CSoGame 对局根属于正常状态，但 --once 无法给出对局快照；"
                     "请进入对局后再运行。\n";
        for (size_t i = 0; i < snap.warnings.size() && i < 8; ++i) {
            std::cout << "  warning: " << snap.warnings[i] << "\n";
        }
        return 1;
    }

    const std::string rulesetDir = resolvedRulesetDir(args);
    printOnceReport(snap, rulesetDir);

    if (!args.wishlist.empty() || args.goldFloorSet) {
        printLiveAdviceOnce(snap, rulesetDir, args);
    }

    if (!args.jsonPath.empty()) {
        if (!writeTextFileUtf8(args.jsonPath, jcc::game::snapshotToJson(snap, 2))) {
            std::cout << "[FAIL] 写入 --json 文件失败: " << args.jsonPath << "\n";
            return 1;
        }
        std::cout << "[json] 已写出快照 JSON: " << args.jsonPath << "\n";
    }

    if (args.expectGoldSet) {
        bool ok = (args.expectGold == snap.gold) && snap.cryptoRemaindersOk && snap.goldMirrorMatch;
        if (snap.uiGoldAvailable) ok = ok && (args.expectGold == snap.uiGoldValue);
        if (ok) {
            std::cout << "[PASS] 用户目测金币与逻辑解密/镜像/UI 文本一致：" << args.expectGold << "\n";
            return 0;
        }
        std::cout << "[FAIL] 金币不一致: expect=" << args.expectGold
                  << " gold=" << snap.gold
                  << " goldMirror=" << snap.goldMirror
                  << " cryptoRemaindersOk=" << (snap.cryptoRemaindersOk ? 1 : 0)
                  << " goldMirrorMatch=" << (snap.goldMirrorMatch ? 1 : 0)
                  << " uiGoldAvailable=" << (snap.uiGoldAvailable ? 1 : 0)
                  << " uiGoldValue=" << snap.uiGoldValue << "\n";
        return 1;
    }

    return snap.validForRead ? 0 : 1;
}

int runWatch(const CliArgs& args) {
    std::unique_ptr<jcc::drv::IReadBackend> be;
    uint32_t pid = 0;
    int errCode = 2;
    if (!openLiveBackendAndFindPid(args, be, pid, errCode)) return errCode;

    jcc::game::GameReaderConfig rcfg = makeReaderConfig(args, static_cast<uint64_t>(args.intervalMs));
    rcfg.poolRefreshMs = 1000;
    jcc::game::GameReader gr(*be, rcfg);
    if (!gr.bindProcess(pid, 0)) {
        std::cout << "[FAIL] bindProcess(" << pid << ") 失败: " << gr.lastError() << "\n";
        return 1;
    }

    ConsoleCtrlGuard ctrlGuard;
    const int maxRounds = args.count > 0 ? args.count : 20;
    const uint64_t startMs = jcc::drv::steadyNowMs();
    int okCount = 0;
    int failStreak = 0;

    for (int round = 0; round < maxRounds; ++round) {
        if (g_ctrlStop.load(std::memory_order_acquire)) break;
        if (args.durationSec > 0 && (jcc::drv::steadyNowMs() - startMs) >= static_cast<uint64_t>(args.durationSec) * 1000ULL) {
            break;
        }

        const jcc::game::GameSnapshot s = gr.poll();
        if (s.validForRead) {
            ++okCount;
            failStreak = 0;
            std::ostringstream confs;
            for (size_t i = 0; i < s.shop.size(); ++i) {
                if (i) confs << ",";
                confs << s.shop[i].definitionId;
            }
            std::ostringstream poolSample;
            for (size_t i = 0; i < s.poolNodes.size() && i < 3; ++i) {
                if (i) poolSample << ",";
                poolSample << s.poolNodes[i].confID << ":" << s.poolNodes[i].count;
            }
            std::cout << "[watch #" << (round + 1) << "] cost=" << s.captureDurationMs << "ms"
                      << " turnState=" << s.turnState
                      << " gold=" << s.gold;
            if (s.uiGoldAvailable) std::cout << "(uiGold=" << s.uiGoldValue << ")";
            std::cout << " level=" << s.level
                      << " shopConf=[" << confs.str() << "]"
                      << " poolSample(conf:m_iCount)=[" << poolSample.str() << "]"
                      << " sceneEpoch=" << s.sceneEpoch
                      << " processEpoch=" << s.processEpoch
                      << " shopRevision=" << s.shopRevision
                      << " validForRead=" << (s.validForRead ? 1 : 0)
                      << " validForAuto=" << (s.validForAuto ? 1 : 0) << "\n";
            std::cout.flush();
            sleepInterruptible(static_cast<uint64_t>(args.intervalMs));
        } else {
            ++failStreak;
            std::cout << "[watch #" << (round + 1) << "] 无效/陈旧帧 validForRead=0 stale=" << (s.stale ? 1 : 0)
                      << " reason=" << (s.staleReason.empty() ? gr.lastError() : s.staleReason)
                      << " failStreak=" << failStreak << "\n";
            std::cout.flush();
            uint64_t backoff = static_cast<uint64_t>(args.intervalMs);
            const int shift = std::min(failStreak, 4);
            for (int k = 0; k < shift; ++k) backoff *= 2ULL;
            backoff = std::min<uint64_t>(5000ULL, backoff);
            sleepInterruptible(backoff);
        }
    }

    std::cout << "[watch] 结束 okRounds=" << okCount << " ctrlStop=" << (g_ctrlStop.load() ? 1 : 0) << "\n";
    if (g_ctrlStop.load(std::memory_order_acquire)) return 0;
    return okCount > 0 ? 0 : 1;
}

std::optional<jcc::game::GameSnapshot> parseSnapshotValue(const jcc::json::Value& v,
                                                          const std::string& where,
                                                          std::string& errOut) {
    jcc::game::GameSnapshot s;
    std::string e;
    if (!jcc::game::gameSnapshotFromJson(v, s, &e)) {
        errOut = where + " 解析失败: " + e;
        return std::nullopt;
    }
    return s;
}

bool parseReplaySnapshots(const std::string& rawText, std::vector<jcc::game::GameSnapshot>& out, std::string& err) {
    out.clear();
    std::string text = trimCopy(rawText);
    if (text.empty()) {
        err = "回放文件为空";
        return false;
    }

    auto parseJsonLines = [&](std::string& lerr) -> bool {
        std::vector<jcc::game::GameSnapshot> linesOut;
        std::istringstream iss(rawText);
        std::string line;
        size_t lineNo = 0;
        while (std::getline(iss, line)) {
            ++lineNo;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const std::string trimmed = trimCopy(line);
            if (trimmed.empty()) continue;
            jcc::game::GameSnapshot s;
            std::string e;
            if (!jcc::game::gameSnapshotFromJsonText(trimmed, s, &e)) {
                lerr = "第 " + std::to_string(lineNo) + " 行 JSON Lines 解析失败: " + e;
                return false;
            }
            linesOut.push_back(std::move(s));
        }
        if (linesOut.empty()) {
            lerr = "JSON Lines 未解析出任何快照";
            return false;
        }
        out = std::move(linesOut);
        return true;
    };

    if (text[0] == '[') {
        std::string perr;
        auto v = jcc::json::Value::parse(rawText, &perr);
        if (!v.has_value() || !v->isArray()) {
            err = "JSON 数组解析失败: " + (perr.empty() ? std::string("顶层非数组") : perr);
            return false;
        }
        const auto& items = v->items();
        for (size_t i = 0; i < items.size(); ++i) {
            auto s = parseSnapshotValue(items[i], "数组元素[" + std::to_string(i) + "]", err);
            if (!s.has_value()) return false;
            out.push_back(std::move(*s));
        }
        return true;
    }

    if (text[0] == '{') {
        std::string perr;
        auto v = jcc::json::Value::parse(rawText, &perr);
        if (v.has_value() && v->isObject()) {
            if (v->contains("snapshots") && (*v)["snapshots"].isArray()) {
                const auto& items = (*v)["snapshots"].items();
                for (size_t i = 0; i < items.size(); ++i) {
                    auto s = parseSnapshotValue(items[i], "snapshots[" + std::to_string(i) + "]", err);
                    if (!s.has_value()) return false;
                    out.push_back(std::move(*s));
                }
                return true;
            }
            auto s = parseSnapshotValue(*v, "单个 JSON 对象", err);
            if (!s.has_value()) return false;
            out.push_back(std::move(*s));
            return true;
        }
        // JSON Lines files also start with '{'; if whole-file JSON parse fails, try JSON Lines.
        std::string lerr;
        if (parseJsonLines(lerr)) return true;
        err = "JSON 解析失败: " + (perr.empty() ? std::string("顶层非对象") : perr) + "；JSON Lines 回退也失败: " + lerr;
        return false;
    }

    std::string lerr;
    if (!parseJsonLines(lerr)) {
        err = lerr;
        return false;
    }
    if (out.empty()) {
        err = "JSON Lines 未解析出任何快照";
        return false;
    }
    return true;
}

bool decisionsIdentical(const std::optional<jcc::pick::BuyDecision>& a,
                        const std::optional<jcc::pick::BuyDecision>& b) {
    if (a.has_value() != b.has_value()) return false;
    if (!a.has_value()) return true;
    return a->buy == b->buy &&
           a->slotIndex == b->slotIndex &&
           a->offerToken == b->offerToken &&
           a->expectedCost == b->expectedCost &&
           a->notBeforeMonoMs == b->notBeforeMonoMs &&
           a->detailCode == b->detailCode;
}

int runReplay(const CliArgs& args) {
    std::string raw;
    if (!readTextFile(args.replayPath, raw)) {
        std::cout << "[FAIL] 无法读取回放文件: " << args.replayPath << "\n";
        return 2;
    }

    std::vector<jcc::game::GameSnapshot> snaps;
    std::string err;
    if (!parseReplaySnapshots(raw, snaps, err)) {
        std::cout << "[FAIL] --replay 解析失败: " << err << "\n";
        return 2;
    }
    if (snaps.empty()) {
        std::cout << "[FAIL] --replay 解析出 0 个快照\n";
        return 2;
    }

    const std::string rs = resolvedRulesetDir(args);
    jcc::counter::IdCatalog cat;
    if (!cat.loadBundleDir(rs, &err)) {
        std::cout << "[FAIL] 规则集加载失败 (" << rs << "): " << err << "\n";
        return 1;
    }
    jcc::counter::Pool pool;
    if (!pool.loadFromCatalog(cat, &err)) {
        std::cout << "[FAIL] Pool 加载失败: " << err << "\n";
        return 1;
    }

    std::vector<int32_t> wishlist = args.wishlist;
    bool demoWishlist = false;
    if (!args.wishlistSet || wishlist.empty()) {
        wishlist.clear();
        for (const auto& s : snaps) {
            if (!s.validForRead || s.stale) continue;
            for (const auto& sl : s.shop) {
                if (sl.poolKey > 0 && sl.poolKey <= 2147483647LL) {
                    wishlist.push_back(static_cast<int32_t>(sl.poolKey));
                    break;
                }
            }
            if (!wishlist.empty()) break;
        }
        demoWishlist = !wishlist.empty();
    }

    std::cout << "[replay] 离线回放文件=" << args.replayPath << " 帧数=" << snaps.size()
              << "（不打开宿主/驱动连接）\n";
    if (demoWishlist) {
        std::cout << "[演示默认 wishlist=" << wishlist.front() << "]";
        for (size_t i = 1; i < wishlist.size(); ++i) std::cout << "," << wishlist[i];
        std::cout << "（未指定 --wishlist，自动取首张有效快照首个 poolKey>0 槽位）\n";
    }

    jcc::app::AppConfig acfg;
    acfg.pool = pool;
    acfg.wishlist = wishlist;
    acfg.goldFloor = args.goldFloorSet ? args.goldFloor : 0;
    acfg.targetStar = args.targetStarSet ? args.targetStar : 3;
    acfg.enableAdvise = true;

    NullSnapshotSource nsrc;
    NullReadBackend nbe;
    jcc::app::RuntimeController ctrl(nsrc, nbe, acfg);
    ctrl.setPoolModel(pool);
    ctrl.setWishlist(wishlist, acfg.goldFloor, acfg.targetStar);

    const auto r1 = ctrl.replayAdvice(snaps);
    const auto r2 = ctrl.replayAdvice(snaps);

    bool deterministic = (r1.size() == r2.size()) && (r1.size() == snaps.size());
    if (deterministic) {
        for (size_t i = 0; i < r1.size(); ++i) {
            if (!decisionsIdentical(r1[i], r2[i])) {
                deterministic = false;
                break;
            }
        }
    }

    jcc::json::Value root = jcc::json::Value::object();
    root.set("schema", jnum(1));
    root.set("deterministic", jcc::json::Value::boolean(deterministic));
    root.set("defaultWishlistUsed", jcc::json::Value::boolean(demoWishlist));
    root.set("count", jnum(static_cast<int64_t>(snaps.size())));
    jcc::json::Value wishArr = jcc::json::Value::array();
    for (int32_t w : wishlist) wishArr.push(jnum(static_cast<int64_t>(w)));
    root.set("wishlist", std::move(wishArr));
    jcc::json::Value steps = jcc::json::Value::array();

    for (size_t i = 0; i < snaps.size(); ++i) {
        const auto& s = snaps[i];
        const bool valid = s.validForRead && !s.stale;
        std::cout << "step " << i
                  << ": localSeq=" << s.localSeq
                  << " sceneEpoch=" << s.sceneEpoch
                  << " valid=" << (valid ? 1 : 0)
                  << " gold=" << s.gold
                  << " lv=" << s.level;

        jcc::json::Value row = jcc::json::Value::object();
        row.set("index", jnum(static_cast<int64_t>(i)));
        row.set("localSeq", jnumu(s.localSeq));
        row.set("sceneEpoch", jnumu(s.sceneEpoch));
        row.set("valid", jcc::json::Value::boolean(valid));
        row.set("gold", jnum(static_cast<int64_t>(s.gold)));
        row.set("level", jnum(static_cast<int64_t>(s.level)));

        if (i < r1.size() && r1[i].has_value()) {
            const auto& d = *r1[i];
            std::cout << " -> buy=" << (d.buy ? 1 : 0)
                      << " slot=" << d.slotIndex
                      << " detail=" << d.detailCode
                      << " cost=" << d.expectedCost
                      << " offerToken=0x" << hexU64(d.offerToken) << "\n";
            row.set("hasDecision", jcc::json::Value::boolean(true));
            row.set("buy", jcc::json::Value::boolean(d.buy));
            row.set("slotIndex", jnum(static_cast<int64_t>(d.slotIndex)));
            row.set("detailCode", jcc::json::Value::str(d.detailCode));
            row.set("expectedCost", jnum(static_cast<int64_t>(d.expectedCost)));
            row.set("offerToken", jnumu(d.offerToken));
            row.set("offerTokenHex", jcc::json::Value::str("0x" + hexU64(d.offerToken)));
            row.set("notBeforeMonoMs", jnum(d.notBeforeMonoMs));
        } else {
            std::cout << " -> buy=0 slot=-1 detail=InvalidSnapshot cost=0 offerToken=0x0\n";
            row.set("hasDecision", jcc::json::Value::boolean(false));
            row.set("buy", jcc::json::Value::boolean(false));
            row.set("slotIndex", jnum(-1));
            row.set("detailCode", jcc::json::Value::str("InvalidSnapshot"));
            row.set("expectedCost", jnum(0));
            row.set("offerToken", jnumu(0));
            row.set("offerTokenHex", jcc::json::Value::str("0x0"));
            row.set("notBeforeMonoMs", jnum(0));
        }
        steps.push(std::move(row));
    }

    std::cout << "[replay] 确定性自检 deterministic=" << (deterministic ? 1 : 0) << "\n";
    root.set("steps", std::move(steps));

    if (!args.jsonPath.empty()) {
        if (!writeTextFileUtf8(args.jsonPath, root.dump(2))) {
            std::cout << "[FAIL] 写入 --json 文件失败: " << args.jsonPath << "\n";
            return 1;
        }
        std::cout << "[replay] 已写出回放结果 JSON: " << args.jsonPath << "\n";
    }

    return deterministic ? 0 : 1;
}

uint64_t shopSlotIdentityKey(const jcc::game::ShopSlot& s) {
    if (s.bhAddr != 0) return s.bhAddr;
    return 0x8000000000000000ULL | static_cast<uint64_t>(static_cast<uint32_t>(s.entityId));
}

bool isCleanSingleBuy(const jcc::game::GameSnapshot& base,
                      const jcc::game::GameSnapshot& s,
                      const jcc::game::ShopSlot*& outMissing) {
    outMissing = nullptr;
    if (!s.validForRead || s.stale) return false;
    if (s.turnState != 3) return false;
    if (s.sceneEpoch != base.sceneEpoch || s.processEpoch != base.processEpoch) return false;

    std::map<uint64_t, const jcc::game::ShopSlot*> afterByKey;
    for (const auto& sl : s.shop) afterByKey[shopSlotIdentityKey(sl)] = &sl;

    std::vector<const jcc::game::ShopSlot*> missing;
    size_t commonPosStable = 0;
    size_t commonTotal = 0;
    for (const auto& bs : base.shop) {
        const auto it = afterByKey.find(shopSlotIdentityKey(bs));
        if (it == afterByKey.end()) {
            missing.push_back(&bs);
        } else {
            ++commonTotal;
            const int basePos = bs.iPos >= 0 ? bs.iPos : bs.index;
            const int curPos = it->second->iPos >= 0 ? it->second->iPos : it->second->index;
            if (basePos == curPos) ++commonPosStable;
        }
    }

    if (missing.size() != 1) return false;
    const jcc::game::ShopSlot* m = missing.front();

    // Exclude full-shop refresh (roll): remaining legacy offers must not be wholesale replaced.
    size_t sameIPosDifferentConf = 0;
    for (const auto& cur : s.shop) {
        for (const auto& old : base.shop) {
            const int cPos = cur.iPos >= 0 ? cur.iPos : cur.index;
            const int oPos = old.iPos >= 0 ? old.iPos : old.index;
            if (cPos == oPos && shopSlotIdentityKey(cur) != shopSlotIdentityKey(old) &&
                cur.definitionId != old.definitionId) {
                ++sameIPosDifferentConf;
            }
        }
    }
    if (commonTotal > 0 && sameIPosDifferentConf >= 2) return false;

    const bool sizeOrPosOk =
        (s.shop.size() == base.shop.size() - 1) ||
        (base.shopListSize > 0 && s.shopListSize == base.shopListSize - 1) ||
        (commonTotal > 0 && commonPosStable == commonTotal);
    if (!sizeOrPosOk) return false;

    if (!(s.gold < base.gold)) return false;
    if ((base.gold - s.gold) != static_cast<int64_t>(m->cost)) return false;
    if (m->poolKey <= 0) return false;

    outMissing = m;
    return true;
}

const jcc::game::PoolNodeInfo* findPoolNode(const jcc::game::GameSnapshot& snap,
                                            int64_t poolKey,
                                            int64_t defId) {
    if (poolKey > 0) {
        for (const auto& pn : snap.poolNodes) {
            if (pn.poolKey == poolKey) return &pn;
        }
    }
    if (defId != 0) {
        for (const auto& pn : snap.poolNodes) {
            if (pn.confID == defId || pn.mapKey == defId) return &pn;
        }
    }
    return nullptr;
}

jcc::json::Value poolNodeJson(const jcc::game::PoolNodeInfo* pn) {
    if (!pn) return jcc::json::Value();
    jcc::json::Value v = jcc::json::Value::object();
    v.set("confID", jnum(static_cast<int64_t>(pn->confID)));
    v.set("poolKey", jnum(pn->poolKey));
    v.set("quality", jnum(static_cast<int64_t>(pn->quality)));
    v.set("count", jnum(static_cast<int64_t>(pn->count)));
    v.set("initCount", jnum(static_cast<int64_t>(pn->initCount)));
    return v;
}

int countOwnPoolKeyUnits(const jcc::game::GameSnapshot& snap, int64_t poolKey) {
    int n = 0;
    for (const auto& u : snap.units) {
        if (!u.isMirror && u.ownerChairId == snap.mySeatId && u.poolKey == poolKey && poolKey != 0) ++n;
    }
    return n;
}

std::string timestampCompact() {
    const std::time_t now = std::time(nullptr);
    std::tm tmv{};
    localtime_s(&tmv, &now);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmv);
    return std::string(buf);
}

bool writeManifest(const std::string& dir, const std::vector<std::string>& names) {
    jcc::json::Value m = jcc::json::Value::object();
    for (const auto& name : names) {
        const auto h = jcc::crypto::sha256FileHex(joinPath(dir, name));
        if (!h.has_value()) return false;
        m.set(name, jcc::json::Value::str(*h));
    }
    return writeTextFileUtf8(joinPath(dir, "sha256_manifest.json"), m.dump(2));
}

int writeFailureSummaryAndReturn(const std::string& outDir,
                                 const std::string& reason,
                                 const jcc::game::GameSnapshot* before,
                                 const jcc::game::GameSnapshot* lastSeen,
                                 int ambiguousFollowUp,
                                 int exitCode) {
    jcc::json::Value s = jcc::json::Value::object();
    s.set("schema", jnum(1));
    s.set("ok", jcc::json::Value::boolean(false));
    s.set("reason", jcc::json::Value::str(reason));
    s.set("ambiguousFollowUp", jnum(static_cast<int64_t>(ambiguousFollowUp)));
    if (before) {
        s.set("sceneEpochBefore", jnumu(before->sceneEpoch));
        s.set("processEpochBefore", jnumu(before->processEpoch));
        s.set("goldBefore", jnum(static_cast<int64_t>(before->gold)));
    }
    if (lastSeen) {
        s.set("sceneEpochLastSeen", jnumu(lastSeen->sceneEpoch));
        s.set("processEpochLastSeen", jnumu(lastSeen->processEpoch));
        s.set("turnStateLastSeen", jnum(static_cast<int64_t>(lastSeen->turnState)));
        s.set("goldLastSeen", jnum(static_cast<int64_t>(lastSeen->gold)));
        jcc::json::Value shopArr = jcc::json::Value::array();
        for (const auto& sl : lastSeen->shop) {
            jcc::json::Value j = jcc::json::Value::object();
            j.set("iPos", jnum(static_cast<int64_t>(sl.iPos)));
            j.set("definitionId", jnum(sl.definitionId));
            j.set("poolKey", jnum(sl.poolKey));
            j.set("cost", jnum(static_cast<int64_t>(sl.cost)));
            j.set("leftCount", jnum(static_cast<int64_t>(sl.leftCount)));
            shopArr.push(std::move(j));
        }
        s.set("lastShopSummary", std::move(shopArr));
    }
    std::vector<std::string> files;
    if (before && writeTextFileUtf8(joinPath(outDir, "before.json"), jcc::game::snapshotToJson(*before, 2))) {
        files.push_back("before.json");
    }
    if (writeTextFileUtf8(joinPath(outDir, "summary.json"), s.dump(2))) {
        files.push_back("summary.json");
    }
    if (files.size() >= 1) {
        writeManifest(outDir, files);
    }
    return exitCode;
}

int runObserveBuy(const CliArgs& args) {
    const std::string repo = findRepoRoot();
    std::string outDir = args.outDir;
    if (outDir.empty()) {
        outDir = joinPath(repo, "data/dumps/live/buy-observe-" + timestampCompact());
    }
    std::unique_ptr<jcc::drv::IReadBackend> be;
    uint32_t pid = 0;
    int errCode = 2;
    if (!openLiveBackendAndFindPid(args, be, pid, errCode)) return errCode;

    if (!ensureDirRecursive(outDir)) {
        std::cout << "[FAIL] 无法创建证据目录: " << outDir << "\n";
        return 1;
    }

    jcc::game::GameReaderConfig rcfg = makeReaderConfig(args, 120);
    rcfg.poolRefreshMs = 60000; // 检测轮询轻量读主平面；before/after 用 captureOnce(true) 强制刷池树
    rcfg.stabilizeGapMs = 30;
    jcc::game::GameReader gr(*be, rcfg);

    jcc::counter::IdCatalog cat;
    std::string catErr;
    const bool catLoaded = cat.loadBundleDir(resolvedRulesetDir(args), &catErr);
    if (!catLoaded) {
        std::cout << "[observe-buy] 提示：静态规则集目录加载失败（1 星扣减规则仍按 1 执行）: " << catErr << "\n";
    }

    if (!gr.bindProcess(pid, 0)) {
        std::cout << "[FAIL] bindProcess(" << pid << ") 失败: " << gr.lastError() << "\n";
        return 1;
    }
    gr.discoverRoots(false);

    ConsoleCtrlGuard ctrlGuard;
    const uint64_t t0 = jcc::drv::steadyNowMs();
    const uint64_t budgetMs = static_cast<uint64_t>(args.timeoutSec) * 1000ULL;
    const uint64_t deadline = t0 + budgetMs;

    std::cout << "[observe-buy] 只读观察模式启动：工具绝不点击/刷新/写内存。证据目录=" << outDir << "\n";

    jcc::game::GameSnapshot before;
    bool gotBaseline = false;
    jcc::game::GameSnapshot lastPoll;

    for (int attempt = 0; attempt < 3 && !gotBaseline; ++attempt) {
        while (!g_ctrlStop.load(std::memory_order_acquire) && jcc::drv::steadyNowMs() < deadline) {
            lastPoll = gr.poll();
            if (lastPoll.validForRead && !lastPoll.stale &&
                lastPoll.phase == jcc::game::Phase::Planning &&
                lastPoll.turnState == 3 && !lastPoll.shop.empty()) {
                jcc::game::GameSnapshot cand = gr.captureOnce(true);
                if (cand.validForRead && !cand.stale && cand.turnState == 3 &&
                    cand.sceneEpoch == lastPoll.sceneEpoch && !cand.shop.empty()) {
                    before = std::move(cand);
                    gotBaseline = true;
                    break;
                }
            }
            sleepInterruptible(150);
        }
        if (gotBaseline || g_ctrlStop.load(std::memory_order_acquire)) break;
    }

    if (!gotBaseline) {
        std::cout << "在预算内未等到备战期（turnState=3）可用商店基线\n";
        if (!gr.hasCachedRoots() || lastPoll.csoAddr == 0 || !lastPoll.inMatch) {
            std::cout << "请先进入一局对局并等到备战环节再运行（当前未确认对局根 CSoGame / 不在对局内）。\n";
        }
        return writeFailureSummaryAndReturn(outDir, "no_planning_baseline_in_budget",
                                            nullptr, &lastPoll, 0, 1);
    }

    if (args.expectGoldSet && before.gold != args.expectGold) {
        std::cout << "[FAIL] 基线金币(" << before.gold << ")与 --expect-gold(" << args.expectGold
                  << ") 不符，fail-closed 退出\n";
        return writeFailureSummaryAndReturn(outDir, "baseline_gold_mismatch_expect_gold",
                                            &before, &before, 0, 1);
    }

    if (!writeTextFileUtf8(joinPath(outDir, "before.json"), jcc::game::snapshotToJson(before, 2))) {
        std::cout << "[FAIL] 写入 before.json 失败\n";
        return 1;
    }

    std::cout << "[基线锁定] gold=" << before.gold
              << " uiGoldAvailable=" << (before.uiGoldAvailable ? 1 : 0)
              << " uiGoldValue=" << before.uiGoldValue
              << " turnState=" << before.turnState
              << " level=" << before.level
              << " sceneEpoch=" << before.sceneEpoch
              << " processEpoch=" << before.processEpoch
              << " shopRevision=" << before.shopRevision << "\n";
    std::cout << "基线商店列表：\n";
    for (const auto& s : before.shop) {
        std::cout << "  槽(iPos=" << s.iPos << ") confID=" << s.definitionId
                  << " name=" << s.name
                  << " cost=" << s.cost
                  << " leftCount(iLeftCount)=" << s.leftCount
                  << " bhAddr=0x" << hexU64(s.bhAddr) << "\n";
    }
    std::cout << "请现在手动购买商店中的【任意 1 张】牌（只买 1 张，不要刷新、不要买经验升级）。"
                 "本工具只读观察内存，不会替你点击或刷新。\n";
    std::cout << "购买后预期：该槽商品消失/更换、金币扣减等于该槽 cost、对应池节点 m_iCount 减 1\n";
    std::cout.flush();

    int ambiguousFollowUp = 0;
    jcc::game::GameSnapshot after;
    bool gotAfter = false;
    bool epochBroke = false;

    while (!g_ctrlStop.load(std::memory_order_acquire) && jcc::drv::steadyNowMs() < deadline) {
        jcc::game::GameSnapshot s = gr.poll();
        if ((s.sceneEpoch != 0 && s.sceneEpoch != before.sceneEpoch) ||
            (s.processEpoch != 0 && s.processEpoch != before.processEpoch)) {
            std::cout << "观察期间 sceneEpoch/processEpoch 变化（对局结束/重开/进程变化），"
                         "fail-closed 终止，不把跨代际数据拼成一次购买\n";
            epochBroke = true;
            writeFailureSummaryAndReturn(outDir, "epoch_changed_during_observation",
                                         &before, &s, ambiguousFollowUp, 1);
            break;
        }
        if (!s.validForRead || s.stale) {
            sleepInterruptible(120);
            continue;
        }

        const jcc::game::ShopSlot* missing = nullptr;
        if (isCleanSingleBuy(before, s, missing) && missing != nullptr) {
            const jcc::game::ShopSlot boughtCopy = *missing;
            jcc::game::GameSnapshot candAfter = gr.captureOnce(true);
            const jcc::game::ShopSlot* confirmedMissing = nullptr;
            if (isCleanSingleBuy(before, candAfter, confirmedMissing) &&
                confirmedMissing != nullptr &&
                shopSlotIdentityKey(*confirmedMissing) == shopSlotIdentityKey(boughtCopy) &&
                candAfter.turnState == 3) {
                after = std::move(candAfter);
                gotAfter = true;
                break;
            }
            ++ambiguousFollowUp;
            std::cout << "候选变化后复核发现窗口内发生了第二次变化，跳过该次歧义观察并继续等待干净单买（或超时）\n";
        }
        sleepInterruptible(120);
    }

    if (epochBroke) return 1;

    if (!gotAfter) {
        std::cout << "[observe-buy] 超时未观察到干净单次买牌（未做任何自动重试或点击）。ambiguousFollowUp="
                  << ambiguousFollowUp << "\n";
        return writeFailureSummaryAndReturn(outDir, "timeout_no_clean_single_buy_observed",
                                            &before, &before, ambiguousFollowUp, 3);
    }

    const jcc::game::ShopSlot* boughtInBase = nullptr;
    for (const auto& bs : before.shop) {
        bool stillThereSameToken = false;
        for (const auto& as : after.shop) {
            if (shopSlotIdentityKey(as) == shopSlotIdentityKey(bs) && as.offerToken == bs.offerToken) {
                stillThereSameToken = true;
                break;
            }
        }
        if (!stillThereSameToken) {
            // Among candidates, the bought slot is the one whose disappearance matches exact gold deduction.
            if (before.gold - after.gold == static_cast<int64_t>(bs.cost) && bs.poolKey > 0) {
                boughtInBase = &bs;
                break;
            }
        }
    }
    if (!boughtInBase) {
        // Fallback: find via isCleanSingleBuy helper on after.
        const jcc::game::ShopSlot* m = nullptr;
        if (isCleanSingleBuy(before, after, m) && m != nullptr) boughtInBase = m;
    }
    if (!boughtInBase) {
        std::cout << "[FAIL] 内部一致性错误：after 已锁定但无法回溯 boughtSlot\n";
        return 1;
    }
    const jcc::game::ShopSlot bought = *boughtInBase;

    const jcc::game::PoolNodeInfo* nB = findPoolNode(before, bought.poolKey, bought.definitionId);
    const jcc::game::PoolNodeInfo* nA = findPoolNode(after, bought.poolKey, bought.definitionId);
    const bool poolNodeFoundBoth = (nB != nullptr && nA != nullptr);
    const int64_t poolCountBefore = nB ? static_cast<int64_t>(nB->count) : -1;
    const int64_t poolCountAfter = nA ? static_cast<int64_t>(nA->count) : -1;
    const int64_t poolCountDelta = poolNodeFoundBoth ? (poolCountAfter - poolCountBefore) : 0;

    int starForRule = bought.star > 0 ? bought.star : 1;
    int64_t expectedCopies = 1;
    bool copiesRuleKnown = false;
    if (starForRule == 1) {
        expectedCopies = 1;
        copiesRuleKnown = true;
        if (catLoaded) {
            const auto c = cat.poolCopiesConsumed(1);
            if (c.has_value()) expectedCopies = *c;
        }
    } else if (catLoaded) {
        const auto c = cat.poolCopiesConsumed(starForRule);
        if (c.has_value()) {
            expectedCopies = *c;
            copiesRuleKnown = true;
        }
    }

    const int64_t goldDelta = static_cast<int64_t>(before.gold) - static_cast<int64_t>(after.gold);
    const bool uiGoldVerified = before.uiGoldAvailable && after.uiGoldAvailable;
    const int64_t uiGoldDelta = uiGoldVerified
                                    ? (static_cast<int64_t>(before.uiGoldValue) - static_cast<int64_t>(after.uiGoldValue))
                                    : 0;

    bool sameOfferStillThere = false;
    bool slotRemovedOrReplaced = false;
    for (const auto& as : after.shop) {
        if (shopSlotIdentityKey(as) == shopSlotIdentityKey(bought) && as.offerToken == bought.offerToken) {
            sameOfferStillThere = true;
        }
    }
    if (!sameOfferStillThere) {
        slotRemovedOrReplaced = true;
    }

    const int ownBefore = countOwnPoolKeyUnits(before, bought.poolKey);
    const int ownAfter = countOwnPoolKeyUnits(after, bought.poolKey);

    struct CheckRow {
        std::string name;
        bool pass = false;
        bool isMain = true;
        bool verified = true;
        std::string expected;
        std::string actual;
    };
    std::vector<CheckRow> checks;

    CheckRow c1;
    c1.name = "pool_m_iCount_decrement";
    c1.expected = "pool node found both && m_iCount delta == -" +
                  std::to_string(copiesRuleKnown ? expectedCopies : int64_t{0});
    c1.pass = poolNodeFoundBoth && copiesRuleKnown && (poolCountDelta == -expectedCopies);
    c1.actual = "foundBoth=" + std::to_string(poolNodeFoundBoth ? 1 : 0) +
                " countBefore=" + std::to_string(poolCountBefore) +
                " countAfter=" + std::to_string(poolCountAfter) +
                " delta=" + std::to_string(poolCountDelta) +
                (copiesRuleKnown ? "" : " (poolCopiesConsumed 规则未知)");
    checks.push_back(c1);

    CheckRow c2;
    c2.name = "gold_deduction_exact";
    c2.expected = "before.gold - after.gold == " + std::to_string(bought.cost) +
                  " && before/after goldMirrorMatch && after cryptoRemaindersOk";
    c2.pass = (goldDelta == static_cast<int64_t>(bought.cost)) &&
              before.goldMirrorMatch && after.goldMirrorMatch && after.cryptoRemaindersOk;
    c2.actual = "goldBefore=" + std::to_string(before.gold) + " goldAfter=" + std::to_string(after.gold) +
                " delta=" + std::to_string(goldDelta) +
                " beforeMirrorMatch=" + std::to_string(before.goldMirrorMatch ? 1 : 0) +
                " afterMirrorMatch=" + std::to_string(after.goldMirrorMatch ? 1 : 0) +
                " cryptoRemaindersOk=" + std::to_string(after.cryptoRemaindersOk ? 1 : 0);
    checks.push_back(c2);

    CheckRow c3;
    c3.name = "shop_offer_removed_or_token_changed";
    c3.expected = "original bhAddr/offerToken no longer present unchanged in after.shop";
    c3.pass = slotRemovedOrReplaced && !sameOfferStillThere;
    c3.actual = "sameOfferStillThere=" + std::to_string(sameOfferStillThere ? 1 : 0) +
                " slotRemovedOrReplaced=" + std::to_string(slotRemovedOrReplaced ? 1 : 0) +
                " offerTokenBefore=0x" + hexU64(bought.offerToken);
    checks.push_back(c3);

    CheckRow c4;
    c4.name = "same_scene_and_process_epoch";
    c4.expected = "sceneEpoch and processEpoch identical between before and after";
    c4.pass = (before.sceneEpoch == after.sceneEpoch && before.processEpoch == after.processEpoch);
    c4.actual = "sceneEpoch=" + std::to_string(before.sceneEpoch) + "->" + std::to_string(after.sceneEpoch) +
                " processEpoch=" + std::to_string(before.processEpoch) + "->" + std::to_string(after.processEpoch);
    checks.push_back(c4);

    CheckRow c5;
    c5.name = "ui_gold_second_plane";
    c5.isMain = false;
    c5.verified = uiGoldVerified;
    c5.expected = "when UI gold available on both planes: uiGold delta == cost && after.uiGoldMatches";
    c5.pass = uiGoldVerified && (uiGoldDelta == static_cast<int64_t>(bought.cost)) && after.uiGoldMatches;
    c5.actual = "uiVerified=" + std::to_string(uiGoldVerified ? 1 : 0) +
                " uiGoldBefore='" + before.uiGoldText + "'(" + std::to_string(before.uiGoldValue) + ")" +
                " uiGoldAfter='" + after.uiGoldText + "'(" + std::to_string(after.uiGoldValue) + ")" +
                " uiGoldDelta=" + std::to_string(uiGoldDelta);
    checks.push_back(c5);

    const bool uiGoldOk = !uiGoldVerified || c5.pass;
    const bool ok = c1.pass && c2.pass && c3.pass && c4.pass && uiGoldOk;

    jcc::json::Value iLeftObs = jcc::json::Value::array();
    std::cout << "[iLeftCount 镜像观察] iLeftCount 是池 m_iCount 的镜像快照，不应对同英雄每槽重复扣减池\n";
    for (const auto& as : after.shop) {
        if (bought.poolKey == 0 || as.poolKey != bought.poolKey) continue;
        const jcc::game::ShopSlot* bsMatch = nullptr;
        for (const auto& bs : before.shop) {
            if ((bs.iPos >= 0 && bs.iPos == as.iPos) || shopSlotIdentityKey(bs) == shopSlotIdentityKey(as)) {
                bsMatch = &bs;
                break;
            }
        }
        const int iLeftB = bsMatch ? bsMatch->leftCount : -1;
        jcc::json::Value row = jcc::json::Value::object();
        row.set("slotIPos", jnum(static_cast<int64_t>(as.iPos)));
        row.set("iLeftCountBefore", jnum(static_cast<int64_t>(iLeftB)));
        row.set("iLeftCountAfter", jnum(static_cast<int64_t>(as.leftCount)));
        row.set("poolMBefore", jnum(poolCountBefore));
        row.set("poolMAfter", jnum(poolCountAfter));
        row.set("note", jcc::json::Value::str("iLeftCount 是池 m_iCount 的镜像快照，不应对同英雄每槽重复扣减池"));
        iLeftObs.push(std::move(row));
        std::cout << "  同 poolKey 剩余槽 iPos=" << as.iPos
                  << " iLeftCount: " << iLeftB << " -> " << as.leftCount
                  << " ; 池 m_iCount: " << poolCountBefore << " -> " << poolCountAfter << "\n";
    }

    jcc::json::Value summary = jcc::json::Value::object();
    summary.set("schema", jnum(1));
    summary.set("ok", jcc::json::Value::boolean(ok));
    summary.set("ambiguousFollowUp", jnum(static_cast<int64_t>(ambiguousFollowUp)));

    jcc::json::Value bj = jcc::json::Value::object();
    bj.set("index", jnum(static_cast<int64_t>(bought.index)));
    bj.set("iPos", jnum(static_cast<int64_t>(bought.iPos)));
    bj.set("bhAddr", jcc::json::Value::str("0x" + hexU64(bought.bhAddr)));
    bj.set("entityId", jnum(static_cast<int64_t>(bought.entityId)));
    bj.set("definitionId", jnum(bought.definitionId));
    bj.set("poolKey", jnum(bought.poolKey));
    bj.set("star", jnum(static_cast<int64_t>(bought.star)));
    bj.set("cost", jnum(static_cast<int64_t>(bought.cost)));
    bj.set("leftCount", jnum(static_cast<int64_t>(bought.leftCount)));
    bj.set("offerToken", jnumu(bought.offerToken));
    bj.set("offerTokenHex", jcc::json::Value::str("0x" + hexU64(bought.offerToken)));
    bj.set("name", jcc::json::Value::str(bought.name));
    summary.set("boughtSlot", std::move(bj));

    summary.set("goldBefore", jnum(static_cast<int64_t>(before.gold)));
    summary.set("goldAfter", jnum(static_cast<int64_t>(after.gold)));
    summary.set("goldDelta", jnum(goldDelta));
    summary.set("uiGoldBefore", jnum(static_cast<int64_t>(before.uiGoldValue)));
    summary.set("uiGoldAfter", jnum(static_cast<int64_t>(after.uiGoldValue)));
    summary.set("uiGoldDelta", jnum(uiGoldDelta));
    summary.set("poolNodeBefore", poolNodeJson(nB));
    summary.set("poolNodeAfter", poolNodeJson(nA));
    summary.set("poolCountDelta", jnum(poolCountDelta));
    summary.set("ownUnitCountBefore", jnum(static_cast<int64_t>(ownBefore)));
    summary.set("ownUnitCountAfter", jnum(static_cast<int64_t>(ownAfter)));
    summary.set("unitCountDelta", jnum(static_cast<int64_t>(ownAfter - ownBefore)));

    jcc::json::Value checksArr = jcc::json::Value::array();
    for (const auto& c : checks) {
        jcc::json::Value j = jcc::json::Value::object();
        j.set("name", jcc::json::Value::str(c.name));
        j.set("pass", jcc::json::Value::boolean(c.pass));
        j.set("isMainGate", jcc::json::Value::boolean(c.isMain));
        j.set("verified", jcc::json::Value::boolean(c.verified));
        j.set("expected", jcc::json::Value::str(c.expected));
        j.set("actual", jcc::json::Value::str(c.actual));
        checksArr.push(std::move(j));
    }
    summary.set("checks", std::move(checksArr));
    summary.set("iLeftCountObservations", std::move(iLeftObs));
    summary.set("sceneEpochBefore", jnumu(before.sceneEpoch));
    summary.set("sceneEpochAfter", jnumu(after.sceneEpoch));
    summary.set("processEpochBefore", jnumu(before.processEpoch));
    summary.set("processEpochAfter", jnumu(after.processEpoch));
    summary.set("capturedAtMsBefore", jnumu(before.capturedAtMs));
    summary.set("capturedAtMsAfter", jnumu(after.capturedAtMs));
    summary.set("capturedAtMs", jnumu(after.capturedAtMs));

    const bool wAfter = writeTextFileUtf8(joinPath(outDir, "after.json"), jcc::game::snapshotToJson(after, 2));
    const bool wSummary = writeTextFileUtf8(joinPath(outDir, "summary.json"), summary.dump(2));
    bool wManifest = false;
    if (wAfter && wSummary) {
        wManifest = writeManifest(outDir, {"before.json", "after.json", "summary.json"});
    }
    if (!wAfter || !wSummary || !wManifest) {
        std::cout << "[FAIL] 证据文件或 sha256 manifest 写入失败，证据不完整不报成功: " << outDir << "\n";
        return 1;
    }

    std::cout << "================ observe-buy 结果汇总 ================\n";
    std::cout << "购买槽 iPos=" << bought.iPos << " confID=" << bought.definitionId
              << " poolKey=" << bought.poolKey << " star=" << bought.star
              << " cost=" << bought.cost << "\n";
    for (const auto& c : checks) {
        if (!c.isMain && !c.verified) {
            std::cout << "[INFO] " << c.name << " 未就绪（非主判据，不计失败）: " << c.actual << "\n";
        } else {
            std::cout << (c.pass ? "[PASS] " : "[FAIL] ") << c.name
                      << " | " << c.actual << "\n";
        }
    }
    std::cout << "本机该 poolKey 单位数前后: " << ownBefore << " -> " << ownAfter
              << "（提示：合成升星会改变单位数，池 m_iCount 扣减才是购买抽离张数）\n";
    if (uiGoldVerified) {
        std::cout << "[UI 金币前后对照] '" << before.uiGoldText << "'(" << before.uiGoldValue << ") -> '"
                  << after.uiGoldText << "'(" << after.uiGoldValue << ")\n";
    }
    std::cout << "evidence dir: " << outDir << "\n";
    std::cout << (ok ? "[PASS] P1 手动买牌前后只读闭环通过\n" : "[FAIL] P1 闭环存在未通过核验项\n");
    return ok ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);

    const CliArgs args = parseArgs(argc, argv);
    if (args.help) {
        printUsage();
        return 0;
    }
    if (args.bad) {
        std::cout << "[FAIL] 参数错误: " << args.badMsg << "\n（运行 jcc --help 查看完整用法与退出码约定）\n";
        return 2;
    }

    const int modeCount = static_cast<int>(args.selfCheck) + static_cast<int>(args.once) +
                          static_cast<int>(args.watch) + static_cast<int>(args.replay) +
                          static_cast<int>(args.observeBuy);
    if (modeCount > 1) {
        std::cout << "[FAIL] 参数错误：--self-check / --once / --watch / --replay / --observe-buy 每次只能指定一种模式\n";
        return 2;
    }

    if (args.selfCheck) return runSelfCheck(args);
    if (args.once) return runOnce(args);
    if (args.watch) return runWatch(args);
    if (args.replay) return runReplay(args);
    if (args.observeBuy) return runObserveBuy(args);

    printUsage();
    return 0;
}
