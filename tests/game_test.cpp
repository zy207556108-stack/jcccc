// Offline synthetic-memory tests for GameReader and GameSnapshot JSON.
// Uses ONLY in-memory MockReadBackend (wrapped by RecordingBackend when measuring IO).
// Never touches a real host process, driver, disk dumps or network.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "game/game_reader.h"
#include "mock_read_backend.h"

namespace {

using jcc::counter::IdCatalog;
using jcc::counter::UnitDefinition;
using jcc::drv::BackendIoStats;
using jcc::drv::IReadBackend;
using jcc::drv::LeaseStatus;
using jcc::drv::ProcessIdentity;
using jcc::drv::ProcessInfoEntry;
using jcc::drv::ReadModuleInfo;
using jcc::drv::ScatterEntry;
using jcc::game::GameReader;
using jcc::game::GameReaderConfig;
using jcc::game::GameSnapshot;
using jcc::game::Phase;
using jcc::game::PlayerState;
using jcc::game::PoolNodeInfo;
using jcc::game::PoolQualitySummary;
using jcc::game::ShopSlot;
using jcc::game::UnitInstance;
using jcc::game::UnitOccupancyKind;
using jcc::json::Value;
using jcc::test::MockReadBackend;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const std::string& what) {
    if (ok) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", what.c_str());
        std::fflush(stdout);
    }
}

#define REQUIRE_OR_RETURN(cond, msg)                 \
    do {                                             \
        if (!(cond)) {                               \
            check(false, std::string(msg));          \
            return;                                  \
        }                                            \
        check(true, std::string(msg));               \
    } while (0)

void section(const char* name) {
    std::printf("=== %s ===\n", name);
    std::fflush(stdout);
}

bool hasWarning(const GameSnapshot& s, const std::string& sub) {
    for (const auto& w : s.warnings) {
        if (w.find(sub) != std::string::npos) return true;
    }
    return false;
}

bool hasConflict(const GameSnapshot& s, const std::string& sub) {
    for (const auto& c : s.conflicts) {
        if (c.find(sub) != std::string::npos) return true;
    }
    return false;
}

std::string repoPath(const std::string& rel) {
    if (std::filesystem::exists(rel)) return rel;
    const std::string abs = "D:/jcc/" + rel;
    if (std::filesystem::exists(abs)) return abs;
    return rel;
}

const std::vector<int> kW_L1{100, 0, 0, 0, 0};
const std::vector<int> kW_L4{55, 30, 15, 0, 0};
const std::vector<int> kW_L10{5, 10, 20, 40, 25};

struct Arena {
    MockReadBackend& be;
    uint64_t cur = 0x30000000ULL;
    explicit Arena(MockReadBackend& b) : be(b) {}

    uint64_t alloc(size_t size, size_t align = 8) {
        const uint64_t p = (cur + align - 1) & ~(static_cast<uint64_t>(align) - 1ULL);
        const size_t allocSz = std::max<size_t>(size, 16) + 16;
        // Map at least two full pages from page start so 0x400 BFS body scans and 96B string chunk
        // reads are always inside mapped pages regardless of offset within page.
        be.mapPages(p, std::max<size_t>(allocSz, 0x1000));
        cur = p + ((allocSz + 7) & ~size_t(7)) + 8;
        return p;
    }

    uint64_t cstr(const std::string& s, bool unaligned = true) {
        const uint64_t base = alloc(s.size() + 16, 8);
        const uint64_t p = unaligned ? (base + 1) : base;
        be.putCString(p, s);
        return p;
    }
};

struct FieldSpec {
    std::string name;
    int32_t offset = 0;
    uint16_t attrs = 0x0006;
    uint8_t typeEnum = 0x12;
};

struct ClassH {
    uint64_t klass = 0;
    uint64_t fieldsPtr = 0;
    uint64_t staticFields = 0;
    std::map<std::string, uint64_t> fieldRowVa; // runtime field name -> FieldInfo row VA
};

uint64_t makeType(MockReadBackend& be, Arena& arena, uint16_t attrs, uint8_t typeEnum) {
    const uint64_t tp = arena.alloc(0x20);
    be.putU16(tp + 8, attrs);
    be.putU8(tp + 0xA, typeEnum);
    return tp;
}

ClassH makeClass(MockReadBackend& be, Arena& arena, const std::string& name, const std::string& ns,
                 uint64_t parent, const std::vector<FieldSpec>& fields,
                 size_t staticFieldsBytes = 0x200, int32_t instanceSize = 0x100,
                 uint8_t initByte = 1) {
    ClassH h{};
    h.klass = arena.alloc(0x140);
    h.fieldsPtr = fields.empty() ? 0 : arena.alloc(fields.size() * 0x20);
    h.staticFields = staticFieldsBytes ? arena.alloc(staticFieldsBytes) : 0;

    be.putU64(h.klass + 0x00, 0x21000000ULL); // image
    be.putU64(h.klass + 0x10, arena.cstr(name, true));
    be.putU64(h.klass + 0x18, ns.empty() ? 0 : arena.cstr(ns, true));
    be.putU64(h.klass + 0x58, parent);
    be.putU64(h.klass + 0x80, h.fieldsPtr);
    be.putU64(h.klass + 0xB8, h.staticFields);
    be.putI32(h.klass + 0xF8, instanceSize);
    be.putU16(h.klass + 0x124, static_cast<uint16_t>(fields.size()));
    be.putU8(h.klass + 0x136, initByte);

    for (size_t i = 0; i < fields.size(); ++i) {
        const uint64_t e = h.fieldsPtr + i * 0x20;
        const uint64_t np = arena.cstr(fields[i].name, true);
        const uint64_t tp = makeType(be, arena, fields[i].attrs, fields[i].typeEnum);
        be.putU64(e + 0x00, np);
        be.putU64(e + 0x08, tp);
        be.putU64(e + 0x10, h.klass);
        be.putI32(e + 0x18, fields[i].offset);
        h.fieldRowVa[fields[i].name] = e;
    }
    return h;
}

std::vector<FieldSpec> baselineFields(const Value& baseline, const std::string& group,
                                      bool renameStHeroBacking = false) {
    std::vector<FieldSpec> out;
    const Value& obj = baseline["verifiedLiveFieldOffsets"][group];
    for (const auto& [k, v] : obj.members()) {
        if (!v.isNumber()) continue;
        if (k == "m_iTAC_Money_enc") continue; // duplicate alias skipped by GameReader
        std::string name = k;
        if (renameStHeroBacking && k == "stHeroEntity") name = "<stHeroEntity>k__BackingField";
        out.push_back(FieldSpec{name, static_cast<int32_t>(v.asInt64()), 0x06, 0x12});
    }
    return out;
}

uint32_t utf8NextCp(const std::string& s, size_t& i) {
    const unsigned char c0 = static_cast<unsigned char>(s[i++]);
    if (c0 < 0x80u) return c0;
    if ((c0 & 0xE0u) == 0xC0u && i < s.size()) {
        uint32_t cp = (static_cast<uint32_t>(c0 & 0x1Fu) << 6) |
                      (static_cast<uint32_t>(s[i]) & 0x3Fu);
        ++i;
        return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && i + 1 < s.size()) {
        uint32_t cp = (static_cast<uint32_t>(c0 & 0x0Fu) << 12) |
                      (static_cast<uint32_t>(static_cast<unsigned char>(s[i]) & 0x3Fu) << 6) |
                      (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 1]) & 0x3Fu));
        i += 2;
        return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && i + 2 < s.size()) {
        uint32_t cp = (static_cast<uint32_t>(c0 & 0x07u) << 18) |
                      (static_cast<uint32_t>(static_cast<unsigned char>(s[i]) & 0x3Fu) << 12) |
                      (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                      (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 2]) & 0x3Fu));
        i += 3;
        return cp;
    }
    return 0xFFFDu;
}

std::wstring utf8ToWide(const std::string& s) {
    std::wstring out;
    size_t i = 0;
    while (i < s.size()) {
        const uint32_t cp = utf8NextCp(s, i);
        if (cp <= 0xFFFFu) {
            out.push_back(static_cast<wchar_t>(cp));
        } else {
            const uint32_t v = cp - 0x10000u;
            out.push_back(static_cast<wchar_t>(0xD800u + (v >> 10)));
            out.push_back(static_cast<wchar_t>(0xDC00u + (v & 0x3FFu)));
        }
    }
    return out;
}

uint64_t makeListObj(MockReadBackend& be, Arena& arena, uint64_t listKlass, uint64_t arrKlass,
                     const std::vector<uint64_t>& elems, uint64_t ml = 16) {
    if (ml < elems.size()) ml = elems.size() + 8;
    const uint64_t arr = arena.alloc(static_cast<size_t>(0x20 + ml * 8 + 32));
    be.putU64(arr, arrKlass);
    be.putU64(arr + 0x18, ml);
    for (size_t i = 0; i < elems.size(); ++i) be.putU64(arr + 0x20 + i * 8, elems[i]);
    const uint64_t listObj = arena.alloc(0x40);
    be.putU64(listObj, listKlass);
    be.putU64(listObj + 0x10, arr);
    be.putI32(listObj + 0x18, static_cast<int32_t>(elems.size()));
    be.putI32(listObj + 0x1C, 1);
    return listObj;
}

struct MapH {
    uint64_t mapVa = 0;
    uint64_t arrVa = 0;
    uint64_t ml = 0;
    std::vector<int> slotForLogical; // logical index -> physical slot index
};

uint64_t ptrMapEntryAddr(const MapH& m, size_t logicalIdx) {
    return m.arrVa + 0x20 + static_cast<uint64_t>(m.slotForLogical[logicalIdx]) * 0x20ULL;
}

MapH makePtrMap(MockReadBackend& be, Arena& arena, uint64_t mapKlass, uint64_t arrKlass,
                const std::vector<std::pair<int32_t, uint64_t>>& entries, uint64_t ml = 16,
                std::vector<int> physForLogical = {}) {
    if (ml < entries.size() + 2) ml = entries.size() + 8;
    MapH m;
    m.ml = ml;
    m.arrVa = arena.alloc(static_cast<size_t>(0x20 + ml * 0x20 + 32));
    m.mapVa = arena.alloc(0x80);
    be.putU64(m.arrVa, arrKlass);
    be.putU64(m.arrVa + 0x18, ml);
    be.putU64(m.mapVa + 0x00, mapKlass);
    be.putU64(m.mapVa + 0x10, m.arrVa);
    be.putI32(m.mapVa + 0x40, static_cast<int32_t>(entries.size()));
    be.putI32(m.mapVa + 0x50, entries.empty() ? -1 : 0);
    be.putI32(m.mapVa + 0x54, entries.empty() ? -1 : 0);

    const size_t n = entries.size();
    m.slotForLogical.resize(n);
    if (physForLogical.size() == n) {
        m.slotForLogical = std::move(physForLogical);
    } else {
        for (size_t i = 0; i < n; ++i) m.slotForLogical[i] = static_cast<int>(i);
    }
    for (size_t i = 0; i < n; ++i) {
        const int slot = m.slotForLogical[i];
        const int nxt = (i + 1 < n) ? m.slotForLogical[i + 1] : -1;
        const uint64_t e = m.arrVa + 0x20 + static_cast<uint64_t>(slot) * 0x20ULL;
        be.putI32(e + 0x00, entries[i].first);
        be.putI32(e + 0x04, -1);
        be.putI32(e + 0x08, 0);
        be.putI32(e + 0x0C, nxt);
        be.putU64(e + 0x10, entries[i].second);
    }
    if (n > 0) {
        be.putI32(m.mapVa + 0x50, m.slotForLogical[0]);
        be.putI32(m.mapVa + 0x54, m.slotForLogical[n - 1]);
    }
    return m;
}

MapH makeIntMap(MockReadBackend& be, Arena& arena, uint64_t mapKlass, uint64_t arrKlass,
                const std::vector<std::pair<int32_t, int32_t>>& entries, uint64_t ml = 16) {
    if (ml < entries.size() + 2) ml = entries.size() + 8;
    MapH m;
    m.ml = ml;
    m.arrVa = arena.alloc(static_cast<size_t>(0x20 + ml * 0x18 + 32));
    m.mapVa = arena.alloc(0x80);
    be.putU64(m.arrVa, arrKlass);
    be.putU64(m.arrVa + 0x18, ml);
    be.putU64(m.mapVa + 0x00, mapKlass);
    be.putU64(m.mapVa + 0x10, m.arrVa);
    be.putI32(m.mapVa + 0x40, static_cast<int32_t>(entries.size()));
    be.putI32(m.mapVa + 0x50, entries.empty() ? -1 : 0);
    be.putI32(m.mapVa + 0x54, entries.empty() ? -1 : 0);
    m.slotForLogical.resize(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const int nxt = (i + 1 < entries.size()) ? static_cast<int>(i + 1) : -1;
        const uint64_t e = m.arrVa + 0x20 + i * 0x18ULL;
        be.putI32(e + 0x00, -1);
        be.putI32(e + 0x04, -1);
        be.putI32(e + 0x08, 0);
        be.putI32(e + 0x0C, nxt);
        be.putI32(e + 0x10, entries[i].first);
        be.putI32(e + 0x14, entries[i].second);
        m.slotForLogical[i] = static_cast<int>(i);
    }
    return m;
}

// Decorator over MockReadBackend forwarding every IReadBackend call and recording per-item read sizes.
class RecordingBackend final : public IReadBackend {
public:
    explicit RecordingBackend(MockReadBackend& m) : mbe(m) {}

    bool recording = false;
    std::vector<size_t> itemSizes;
    uint64_t itemCountWindow = 0;

    void resetWindow() {
        itemSizes.clear();
        itemCountWindow = 0;
    }

    bool open() override { return mbe.open(); }
    void close() override { mbe.close(); }
    bool isOpen() const override { return mbe.isOpen(); }
    uint32_t findProcess(const wchar_t* name) override { return mbe.findProcess(name); }
    std::vector<ProcessInfoEntry> listProcesses() override { return mbe.listProcesses(); }
    bool attach(uint32_t pid, uint64_t expectedStartTime = 0) override { return mbe.attach(pid, expectedStartTime); }
    uint32_t attachedPid() const override { return mbe.attachedPid(); }
    bool processIdentity(ProcessIdentity& out) override { return mbe.processIdentity(out); }
    bool moduleBase(const wchar_t* name, ReadModuleInfo& out) override { return mbe.moduleBase(name, out); }

    bool read(uint64_t va, void* dst, size_t size) override {
        if (recording) {
            itemSizes.push_back(size);
            ++itemCountWindow;
        }
        return mbe.read(va, dst, size);
    }

    bool readScatter(std::vector<ScatterEntry>& entries) override {
        if (recording) {
            for (const auto& e : entries) {
                itemSizes.push_back(e.size);
                ++itemCountWindow;
            }
        }
        return mbe.readScatter(entries);
    }

    LeaseStatus leaseStatus() override { return mbe.leaseStatus(); }
    BackendIoStats ioStats() const override { return mbe.ioStats(); }
    std::string lastError() const override { return mbe.lastError(); }

private:
    MockReadBackend& mbe;
};

} // namespace

namespace {

GameReaderConfig makeTestConfig(const std::string& baselinePath, const std::string& rulesetDir) {
    GameReaderConfig cfg;
    cfg.layoutBaselinePath = baselinePath;
    cfg.rulesetDir = rulesetDir;
    cfg.stabilizeGapMs = 2;
    cfg.maxStabilizeRetries = 2;
    cfg.maxSnapshotBudgetMs = 5000;
    cfg.snapshotTtlMs = 500;
    cfg.rootRediscoverCooldownMs = 0;
    cfg.rootDiscoveryTimeBudgetMs = 10000;
    cfg.rootDiscoveryMaxObjects = 20000;
    cfg.pollIntervalMs = 50;
    cfg.poolRefreshMs = 100000; // large cadence so poll() only refreshes pool when forced/initial
    return cfg;
}

struct MatchFixture {
    struct Econ { int level = 4, exp = 18, life = 71, gold = 69; };

    MockReadBackend be;
    Arena arena;
    RecordingBackend rbe;

    Value baseline;
    IdCatalog cat;
    std::string baselinePath, rulesetDir;

    uint64_t GA = 0, metaBuf = 0, classCacheArr = 0x28000000ULL, asmBuf = 0;
    uint64_t kd = 0, sf = 0, keyObj = 0, keySlotVa = 0;
    uint32_t curM = 37, curX = 0x1B02EC10u;

    ClassH cSg, cSeg, cCpl, cPm, cBh, cEnt, cNode, cPool, cHg;
    ClassH cText, cList, cArr, cMap;
    ClassH cSvd, cStoreCtrl, cBvBase, cBvIpad, cHr, cCoinView;
    ClassH cMgr, cHero, cCostData, cCmm, cHolder;

    // FieldInfo offsets (from baseline JSON + declared optional fields)
    int32_t oCsoVecBuy = 0, oCsoVecWait = 0, oCsoVecBg = 0, oCsoTurn = 0, oCsoRoom = 0, oCsoBattle = 0;
    int32_t oCsoScene = 0, oCsoSeat = 0, oCsoPm = 0, oCsoGameStart = 0xAC;
    int32_t oPmCso = 0, oPmMvp = 0, oPmMmp = 0;
    int32_t oCplCso = 0, oCplPool = 0, oCplChair = 0, oCplLevel = 0, oCplExp = 0, oCplLife = 0;
    int32_t oCplFakeLife = 0, oCplFakeExp = 0, oCplFakeMoney = 0, oCplMoney = 0, oCplStBuy = 0;
    int32_t oCplFakeLevel = 0x390, oCplStWait = 0x458, oCplRefresh = 0x4E0, oCplRealPid = 0x4F0;
    int32_t oBhSt = 0, oBhCost = 0, oBhPos = 0, oBhLeft = 0;
    int32_t oEntConf = 0, oEntId = 0;
    int32_t oPoolGroup = 0, oPoolW = 0, oPoolPlayer = 0, oHgMap = 0;
    int32_t oNodeConf = 0, oNodeQ = 0, oNodeW = 0, oNodeCnt = 0, oNodeInit = 0;

    const int32_t offBvLock = 0x149, offBvListHr = 0x150, offBvGold = 0x2B8;
    const int32_t offCvGoldText = 0x68, offTextMText = 0xC8;
    const int32_t offHrIdx = 0x168, offHrMoney = 0x68, offHrName = 0x70, offHrBh = 0x1B0;

    uint64_t csoVa = 0, pmVa = 0, cplLocal = 0, cplOpp0 = 0, cplOpp1 = 0, cplMirror = 0;
    uint64_t heroPoolVa = 0, hgVa = 0, mqhkMap = 0, mlwMap = 0;
    uint64_t shopListObj = 0, emptyListObj = 0, costDataObj = 0;
    uint64_t roomStrObj = 0, battleStrObj = 0;

    std::array<int64_t, 5> shopConfs{};
    std::array<int, 5> shopCost{};
    std::array<int, 5> shopLeft{};
    std::array<uint64_t, 5> bhByPos{}, entByPos{}, hrByPos{}, textMoneyByPos{}, textNameByPos{};

    MapH mvpMap, mmpMap;

    // Pool bookkeeping for assertions
    std::map<int64_t, int32_t> poolCountByConf;
    std::map<int64_t, uint64_t> poolNodeVaByConf;
    int expectedPoolNodeCount = 0;
    int64_t extraQ5Conf = 0;
    int64_t variantConf = 0;
    int summonConf = 18101;

    // Unit object tracking
    uint64_t unit21550Va = 0, summonHeroVa = 0, cloneHeroVa = 0, variantHeroVa = 0, mirrorHeroVa = 0;
    std::vector<uint64_t> twoSameConfHeroVas;

    // UI VAs
    uint64_t svdObj = 0, storeCtrlObj = 0, buyHeroViewVa = 0, coinViewObj = 0, textGoldObj = 0, hrListObj = 0;
    uint64_t sActiveSlotVa = 0;

    // Root exposure controls
    uint64_t holderDirectSlotVa = 0, holderMgrSlotVa = 0, cmmInstSlotVa = 0, cmmObj = 0, cmmObjCsoSlotVa = 0;

    Econ eLocal{4, 18, 71, 69};
    Econ eOpp0{5, 10, 55, 42};
    Econ eOpp1{6, 20, 33, 15};
    Econ eMirror{9, 30, 88, 777777};

    MatchFixture(const std::string& baseJsonPath, const std::string& rulesDir)
        : arena(be), rbe(be), baselinePath(baseJsonPath), rulesetDir(rulesDir) {
        be.identity_.pid = 8888;
        be.identity_.startTimeFileTime = 0x01DC000000000001ULL;
        be.identity_.cr3 = 0x2ED5B3000ULL;
        be.identity_.gameAssemblyBase = 0x7FF900000000ULL;
        be.identity_.gameAssemblySize = 0x11030000ULL;
        be.identity_.peb = 0x12345000ULL;
        be.identity_.mainModuleBase = 0x7FF700000000ULL;
        be.identity_.mainModuleSize = 0x200000ULL;
        GA = be.identity_.gameAssemblyBase;

        std::string err;
        auto bp = Value::parseFile(baseJsonPath, &err);
        if (bp.has_value()) baseline = *bp;
        check(bp.has_value() && baseline.isObject(), "fixture: layout_baseline.json parsed");
        const bool catOk = cat.loadBundleDir(rulesetDir, &err);
        check(catOk && cat.loaded(), "fixture: IdCatalog bundle loaded");

        // Offsets from baseline groups
        oCsoVecBuy = bOff("CSoGame", "_vecBuyHero");
        oCsoVecWait = bOff("CSoGame", "_vecWaitHero");
        oCsoVecBg = bOff("CSoGame", "_vecBattleGroundHero");
        oCsoTurn = bOff("CSoGame", "m_CurrTurnState");
        oCsoRoom = bOff("CSoGame", "_roomId");
        oCsoBattle = bOff("CSoGame", "_battleId");
        oCsoScene = bOff("CSoGame", "_sceneId");
        oCsoSeat = bOff("CSoGame", "_mySeatId");
        oCsoPm = bOff("CSoGame", "PlayerMgr");

        oPmCso = bOff("CPlayerMgr", "CSoGame");
        oPmMvp = bOff("CPlayerMgr", "m_vecPlayer");
        oPmMmp = bOff("CPlayerMgr", "m_mirroPlayer");

        oCplCso = bOff("CPlayer", "CSoGame");
        oCplPool = bOff("CPlayer", "_heroPool");
        oCplChair = bOff("CPlayer", "i8ChairId");
        oCplLevel = bOff("CPlayer", "iTAC_Level");
        oCplExp = bOff("CPlayer", "iTAC_Exp");
        oCplLife = bOff("CPlayer", "m_iPlayerLife");
        oCplFakeLife = bOff("CPlayer", "m_iFakeLife");
        oCplFakeExp = bOff("CPlayer", "m_iFakeExp");
        oCplFakeMoney = bOff("CPlayer", "m_iFakeMoney");
        oCplMoney = bOff("CPlayer", "m_iTAC_Money");
        oCplStBuy = bOff("CPlayer", "m_stTACBuyHero");

        oBhSt = bOff("TAC_BuyHero", "stHeroEntity");
        oBhCost = bOff("TAC_BuyHero", "_iCostMoney");
        oBhPos = bOff("TAC_BuyHero", "_iPos");
        oBhLeft = bOff("TAC_BuyHero", "_iLeftCount");
        oEntConf = bOff("TAC_HeroEntity", "_iHeroConfID");
        oEntId = bOff("TAC_HeroEntity", "_iEntityID");
        oPoolGroup = bOff("CTAC_HeroPool", "m_stHeroKuGroup");
        oPoolW = bOff("CTAC_HeroPool", "m_mapLevelWeigth");
        oPoolPlayer = bOff("CTAC_HeroPool", "_player");
        oHgMap = bOff("CTAC_HeroKuGroup", "m_mapQualityHeroKu");
        oNodeConf = bOff("CTAC_HeroKuNode", "m_iHeroConfID");
        oNodeQ = bOff("CTAC_HeroKuNode", "m_iHeroQuality");
        oNodeW = bOff("CTAC_HeroKuNode", "m_iWeight");
        oNodeCnt = bOff("CTAC_HeroKuNode", "m_iCount");
        oNodeInit = bOff("CTAC_HeroKuNode", "m_iInitCount");

        // Classes (FieldInfo offsets live-declared)
        {
            auto fs = baselineFields(baseline, "CSoGame");
            fs.push_back(FieldSpec{"<GameStartTime>k__BackingField", oCsoGameStart, 0x06, 0x08});
            cSg = makeClass(be, arena, "CSoGame", "", 0, fs, 0x200, 0x400);

            cSeg = makeClass(be, arena, "SegmentCSogame", "", cSg.klass,
                             {FieldSpec{"_segTag", 0x200, 0x06, 0x08}}, 0, 0x400);

            auto pf = baselineFields(baseline, "CPlayer");
            pf.push_back(FieldSpec{"m_stTACWaitHero", oCplStWait, 0x06, 0x12});
            pf.push_back(FieldSpec{"m_iFakeLevel", oCplFakeLevel, 0x06, 0x08});
            pf.push_back(FieldSpec{"refreshCost", oCplRefresh, 0x06, 0x12});
            pf.push_back(FieldSpec{"RealPlayerID", oCplRealPid, 0x06, 0x08});
            cCpl = makeClass(be, arena, "CPlayer", "Z_PVE", 0, pf, 0x200, 0x600);

            cPm = makeClass(be, arena, "CPlayerMgr", "", 0, baselineFields(baseline, "CPlayerMgr"), 0x200, 0x100);
            cBh = makeClass(be, arena, "TAC_BuyHero", "", 0, baselineFields(baseline, "TAC_BuyHero", true), 0x100, 0x40);
            cEnt = makeClass(be, arena, "TAC_HeroEntity", "", 0, baselineFields(baseline, "TAC_HeroEntity"), 0x100, 0x40);
            cNode = makeClass(be, arena, "CTAC_HeroKuNode", "", 0, baselineFields(baseline, "CTAC_HeroKuNode"), 0x100, 0x40);
            cPool = makeClass(be, arena, "CTAC_HeroPool", "", 0, baselineFields(baseline, "CTAC_HeroPool"), 0x100, 0x80);
            cHg = makeClass(be, arena, "CTAC_HeroKuGroup", "", 0, baselineFields(baseline, "CTAC_HeroKuGroup"), 0x100, 0x40);
        }

        cText = makeClass(be, arena, "Text", "UnityEngine.UI", 0,
                          {FieldSpec{"m_Text", offTextMText, 0x06, 0x12}}, 0x100, 0x100);
        cList = makeClass(be, arena, "List`1", "System.Collections.Generic", 0,
                          {FieldSpec{"_items", 0x10, 0x06, 0x12}, FieldSpec{"_size", 0x18, 0x06, 0x08},
                           FieldSpec{"_version", 0x1C, 0x06, 0x08}}, 0, 0x40, /*initByte=*/0);
        cArr = makeClass(be, arena, "Object[]", "System", 0, {}, 0, 0x20, 0);
        cMap = makeClass(be, arena, "LinkedHashMapFixture", "", 0, {}, 0, 0x80, 0);

        cSvd = makeClass(be, arena, "StoreViewDynamicLoadCore", "", 0,
                         {FieldSpec{"s_active", 0, 0x10, 0x12}, FieldSpec{"_host", 0x10, 0x06, 0x12}},
                         0x40, 0x40, 1);
        cStoreCtrl = makeClass(be, arena, "StoreViewController", "", 0,
                               {FieldSpec{"_buyHeroViewRef", 0x10, 0x06, 0x12}}, 0, 0x40);
        cBvBase = makeClass(be, arena, "BuyHeroView", "", 0,
                            {FieldSpec{"_bLock", offBvLock, 0x06, 0x02},
                             FieldSpec{"_listHeroRoot", offBvListHr, 0x06, 0x12}}, 0, 0x200);
        cBvIpad = makeClass(be, arena, "BuyHeroView_iPad", "", cBvBase.klass,
                            {FieldSpec{"<GoldInfo>k__BackingField", offBvGold, 0x06, 0x12}}, 0, 0x2D0);
        cHr = makeClass(be, arena, "HeroRoot", "", 0,
                        {FieldSpec{"Index", offHrIdx, 0x06, 0x08},
                         FieldSpec{"<MoneyText>k__BackingField", offHrMoney, 0x06, 0x12},
                         FieldSpec{"<NameText>k__BackingField", offHrName, 0x06, 0x12},
                         FieldSpec{"_tTAC_BuyHero", offHrBh, 0x06, 0x12}}, 0, 0x200);
        cCoinView = makeClass(be, arena, "CoinInfoView", "", 0,
                              {FieldSpec{"<goldCount>k__BackingField", offCvGoldText, 0x06, 0x12}}, 0, 0x80);

        cMgr = makeClass(be, arena, "CTAC_HeroMgr", "", 0,
                         {FieldSpec{"m_mapHeroMgr", 0x20, 0x06, 0x12},
                          FieldSpec{"m_iMaxHeroNum", 0x28, 0x06, 0x08},
                          FieldSpec{"m_iPosType", 0x2C, 0x06, 0x08}}, 0, 0x40);
        cHero = makeClass(be, arena, "CTAC_Hero", "", 0,
                          {FieldSpec{"m_stHeroEntity", 0x10, 0x06, 0x12},
                           FieldSpec{"m_iPosType", 0x18, 0x06, 0x08},
                           FieldSpec{"m_iPos", 0x1C, 0x06, 0x08},
                           FieldSpec{"m_bIsRealHero", 0x28, 0x06, 0x02}}, 0, 0x40);
        cCostData = makeClass(be, arena, "CostData", "", 0,
                              {FieldSpec{"CostValue", 0x18, 0x06, 0x08}}, 0, 0x40);
        cCmm = makeClass(be, arena, "ChessModelManager", "", 0,
                         {FieldSpec{"_Instance", 0, 0x10, 0x12},
                          FieldSpec{"_cso", 0x10, 0x06, 0x12},
                          FieldSpec{"_other", 0x18, 0x06, 0x12}}, 0x200, 0x40, 1);
        cHolder = makeClass(be, arena, "RootHolder", "", 0,
                            {FieldSpec{"s_root", 0, 0x10, 0x12}}, 0x200, 0x40, 1);

        // GA anchors and classCache array
        metaBuf = arena.alloc(0x100);
        be.putU32(metaBuf, 0xFAB11BAFu);
        be.putU32(metaBuf + 4, 31u);
        be.mapPages(classCacheArr, 65536 * 8);
        be.putU16(GA, 0x5A4Du);
        be.putU64(GA + 0xB0C99E8ULL, metaBuf);
        be.putU64(GA + 0xB0C97E8ULL, classCacheArr);
        asmBuf = arena.alloc(107 * 8 + 64);
        be.putU64(GA + 0xB0C8A28ULL, asmBuf);
        be.putU64(GA + 0xB0C8A30ULL, asmBuf + 107 * 8);

        std::vector<uint64_t> ccKlasses = {
            cSg.klass, cSeg.klass, cCpl.klass, cPm.klass, cBh.klass, cEnt.klass, cNode.klass,
            cPool.klass, cHg.klass, cText.klass, cSvd.klass, cStoreCtrl.klass, cBvBase.klass,
            cBvIpad.klass, cHr.klass, cCoinView.klass, cMgr.klass, cHero.klass, cCostData.klass,
            cCmm.klass, cHolder.klass,
        };
        for (size_t i = 0; i < ccKlasses.size(); ++i) {
            be.putU64(classCacheArr + i * 8, ccKlasses[i]);
        }

        // Core object VAs allocated early
        csoVa = arena.alloc(0x800);
        pmVa = arena.alloc(0x100);
        cplLocal = arena.alloc(0x600);
        cplOpp0 = arena.alloc(0x600);
        cplOpp1 = arena.alloc(0x600);
        cplMirror = arena.alloc(0x600);
        for (uint64_t cpl : {cplLocal, cplOpp0, cplOpp1, cplMirror}) be.putU64(cpl, cCpl.klass);
        be.putU64(pmVa, cPm.klass);
        be.putU64(csoVa, cSeg.klass); // live instance is SegmentCSogame subclass

        // Decrypt key object chain: slot -> kd -> static_fields(sf) -> keyObj -> M/X at +0x18/+0x1C
        kd = arena.alloc(0x140);
        sf = arena.alloc(0x40);
        keyObj = arena.alloc(0x40);
        keySlotVa = GA + 0xAD1A5A8ULL;
        be.putU64(keySlotVa, kd);
        be.putU64(kd + 0xB8, sf);
        be.putU64(sf, keyObj);

        // Pool nodes & level weights from real catalog pool-eligible units
        shopConfs = {11560, 12557, 13567, pickCost3Conf(), 11550};
        for (int i = 0; i < 5; ++i) {
            const UnitDefinition* ud = cat.findUnit(shopConfs[i]);
            check(ud != nullptr, "fixture: shop confID present in catalog");
            shopCost[i] = (ud && ud->shopPrice.has_value()) ? *ud->shopPrice : (i % 5 + 1);
        }

        std::vector<int64_t> nodeConfs;
        for (int i = 0; i < 5; ++i) nodeConfs.push_back(shopConfs[i]);
        extraQ5Conf = 0;
        std::unordered_set<int64_t> usedPoolKeys;
        for (int64_t c : nodeConfs) {
            const UnitDefinition* ud = cat.findUnit(c);
            if (ud) usedPoolKeys.insert(ud->poolKey);
        }
        for (const auto& u : cat.units()) {
            if (u.poolEligible && u.star == 1 && u.costTier == 5 &&
                usedPoolKeys.find(u.poolKey) == usedPoolKeys.end()) {
                extraQ5Conf = u.definitionId;
                usedPoolKeys.insert(u.poolKey);
                break;
            }
        }
        if (extraQ5Conf > 0) nodeConfs.push_back(extraQ5Conf);

        std::map<int, std::vector<std::pair<int32_t, uint64_t>>> innerByQ;
        std::vector<uint64_t> allNodeVas;
        for (int64_t nc : nodeConfs) {
            const UnitDefinition* ud = cat.findUnit(nc);
            const int q = ud ? ud->costTier : 1;
            const int initC = static_cast<int>(
                cat.poolInitialCopies(q).value_or(q == 1 ? 30 : q == 2 ? 25 : q == 3 ? 18 : q == 4 ? 10 : 9));
            const int cnt = initC - 3;
            const uint64_t nv = arena.alloc(0x40);
            be.putU64(nv, cNode.klass);
            be.putI32(nv + oNodeConf, static_cast<int32_t>(nc));
            be.putI32(nv + oNodeQ, q);
            be.putI32(nv + oNodeW, 100);
            be.putI32(nv + oNodeCnt, cnt);
            be.putI32(nv + oNodeInit, initC);
            innerByQ[q].emplace_back(static_cast<int32_t>(nc), nv);
            poolCountByConf[nc] = cnt;
            poolNodeVaByConf[nc] = nv;
            allNodeVas.push_back(nv);
            ++expectedPoolNodeCount;
        }

        for (int i = 0; i < 5; ++i) shopLeft[i] = poolCountByConf[shopConfs[i]];

        std::vector<std::pair<int32_t, uint64_t>> outerQEntries;
        for (const auto& [q, entries] : innerByQ) {
            MapH inner = makePtrMap(be, arena, cMap.klass, cArr.klass, entries, 16);
            outerQEntries.emplace_back(q, inner.mapVa);
        }
        MapH outerQMap = makePtrMap(be, arena, cMap.klass, cArr.klass, outerQEntries, 16);
        mqhkMap = outerQMap.mapVa;

        MapH inL1 = makeIntMap(be, arena, cMap.klass, cArr.klass,
                               {{1, 100}, {2, 0}, {3, 0}, {4, 0}, {5, 0}}, 16);
        MapH inL4 = makeIntMap(be, arena, cMap.klass, cArr.klass,
                               {{1, 55}, {2, 30}, {3, 15}, {4, 0}, {5, 0}}, 16);
        MapH inL10 = makeIntMap(be, arena, cMap.klass, cArr.klass,
                                {{1, 5}, {2, 10}, {3, 20}, {4, 40}, {5, 25}}, 16);
        MapH outerWMap = makePtrMap(be, arena, cMap.klass, cArr.klass,
                                    {{1, inL1.mapVa}, {4, inL4.mapVa}, {10, inL10.mapVa}}, 16);
        mlwMap = outerWMap.mapVa;

        hgVa = arena.alloc(0x40);
        be.putU64(hgVa, cHg.klass);
        be.putU64(hgVa + oHgMap, mqhkMap);

        heroPoolVa = arena.alloc(0x80);
        be.putU64(heroPoolVa, cPool.klass);
        be.putU64(heroPoolVa + oPoolGroup, hgVa);
        be.putU64(heroPoolVa + oPoolW, mlwMap);
        be.putU64(heroPoolVa + oPoolPlayer, cplLocal);

        // Shop TAC_BuyHero + TAC_HeroEntity instances
        for (int i = 0; i < 5; ++i) {
            const uint64_t ev = arena.alloc(0x40);
            be.putU64(ev, cEnt.klass);
            be.putI32(ev + oEntId, 7001 + i * 13);
            be.putI32(ev + oEntConf, static_cast<int32_t>(shopConfs[i]));
            entByPos[i] = ev;

            const uint64_t bv = arena.alloc(0x40);
            be.putU64(bv, cBh.klass);
            be.putU64(bv + oBhSt, ev);
            be.putI32(bv + oBhCost, shopCost[i]);
            be.putI32(bv + oBhPos, i);
            be.putI32(bv + oBhLeft, shopLeft[i]);
            bhByPos[i] = bv;
        }
        // Deliberately reversed list order vs _iPos to verify sort by iPos and original index retention.
        shopListObj = makeListObj(be, arena, cList.klass, cArr.klass,
                                  {bhByPos[4], bhByPos[3], bhByPos[2], bhByPos[1], bhByPos[0]}, 16);
        emptyListObj = makeListObj(be, arena, cList.klass, cArr.klass, {}, 16);

        // CPlayer bodies
        struct CplInit { uint64_t va; int seat; };
        for (const auto& ci : {CplInit{cplLocal, 6}, CplInit{cplOpp0, 0}, CplInit{cplOpp1, 1}, CplInit{cplMirror, 0}}) {
            be.putI16(ci.va + oCplChair, static_cast<int16_t>(ci.seat));
            be.putI32(ci.va + oCplRealPid, 1000 + ci.seat + (ci.va == cplMirror ? 900 : 0));
            be.putU64(ci.va + oCplCso, csoVa);
            be.putU64(ci.va + oCplPool, ci.va == cplLocal ? heroPoolVa : 0);
        }
        costDataObj = arena.alloc(0x40);
        be.putU64(costDataObj, cCostData.klass);
        be.putI32(costDataObj + 0x18, 2);
        be.putU64(cplLocal + oCplRefresh, costDataObj);
        applyEconomies();

        // m_vecPlayer (3 entries; physical slots scrambled relative to linked chain) and m_mirroPlayer (1 entry)
        mvpMap = makePtrMap(be, arena, cMap.klass, cArr.klass,
                            {{0, cplOpp0}, {1, cplOpp1}, {6, cplLocal}}, 16, {1, 2, 0});
        mmpMap = makePtrMap(be, arena, cMap.klass, cArr.klass, {{9999, cplMirror}}, 16);
        be.putU64(pmVa + oPmCso, csoVa);
        be.putU64(pmVa + oPmMvp, mvpMap.mapVa);
        be.putU64(pmVa + oPmMmp, mmpMap.mapVa);

        // Units (board m_stTACBuyHero / bench m_stTACWaitHero)
        int64_t variantPoolKey = 0;
        variantConf = 0;
        for (const auto& u : cat.units()) {
            if (u.poolEligible && u.star == 1 && u.poolKey > 0 && usedPoolKeys.find(u.poolKey) == usedPoolKeys.end()) {
                variantConf = u.definitionId;
                variantPoolKey = u.poolKey;
                break;
            }
        }
        (void)variantPoolKey;
        check(variantConf != 0, "fixture: found pool-eligible variant confID outside live pool subset");

        std::vector<uint64_t> localBoard, localBench, opp0Board, opp0Bench, opp1Board, mirrorBoard;
        unit21550Va = makeHero(21550, 3, true, localBoard);
        summonHeroVa = makeHero(summonConf, 0, true, localBoard);
        cloneHeroVa = makeHero(11560, 5, false, localBoard); // m_bIsRealHero = false -> Clone
        const uint64_t dupA = makeHero(11550, 1, true, localBoard);
        const uint64_t dupB = makeHero(11550, 2, true, localBoard);
        twoSameConfHeroVas = {dupA, dupB};
        variantHeroVa = makeHero(variantConf, 6, true, localBoard);
        makeHero(shopConfs[1], 0, true, localBench);

        makeHero(11560, 4, true, opp0Board);
        makeHero(11550, 1, true, opp0Bench);
        makeHero(12557, 2, true, opp1Board);
        mirrorHeroVa = makeHero(13567, 0, true, mirrorBoard);

        const uint64_t mgrLBoard = makeHeroMgr(localBoard, 7, 1);
        const uint64_t mgrLBench = makeHeroMgr(localBench, 9, 2);
        const uint64_t mgr0Board = makeHeroMgr(opp0Board, 7, 1);
        const uint64_t mgr0Bench = makeHeroMgr(opp0Bench, 9, 2);
        const uint64_t mgr1Board = makeHeroMgr(opp1Board, 7, 1);
        const uint64_t mgrMirrorBoard = makeHeroMgr(mirrorBoard, 7, 1);

        be.putU64(cplLocal + oCplStBuy, mgrLBoard);
        be.putU64(cplLocal + oCplStWait, mgrLBench);
        be.putU64(cplOpp0 + oCplStBuy, mgr0Board);
        be.putU64(cplOpp0 + oCplStWait, mgr0Bench);
        be.putU64(cplOpp1 + oCplStBuy, mgr1Board);
        be.putU64(cplMirror + oCplStBuy, mgrMirrorBoard);

        // UI PC chain objects
        svdObj = arena.alloc(0x40);
        be.putU64(svdObj, cSvd.klass);
        storeCtrlObj = arena.alloc(0x40);
        be.putU64(storeCtrlObj, cStoreCtrl.klass);
        buyHeroViewVa = arena.alloc(0x2D0);
        be.putU64(buyHeroViewVa, cBvIpad.klass);

        be.putU64(svdObj + 0x10, storeCtrlObj);
        be.putU64(storeCtrlObj + 0x10, buyHeroViewVa);
        sActiveSlotVa = cSvd.staticFields; // s_active FieldInfo offset == 0
        be.putU64(sActiveSlotVa, svdObj);

        be.putU8(buyHeroViewVa + offBvLock, 0);

        coinViewObj = arena.alloc(0x80);
        be.putU64(coinViewObj, cCoinView.klass);
        textGoldObj = arena.alloc(0x100);
        be.putU64(textGoldObj, cText.klass);
        be.putU64(buyHeroViewVa + offBvGold, coinViewObj);
        be.putU64(coinViewObj + offCvGoldText, textGoldObj);
        setTextStr(textGoldObj, L"69");

        for (int p = 0; p < 5; ++p) {
            const uint64_t tm = arena.alloc(0x100);
            be.putU64(tm, cText.klass);
            textMoneyByPos[p] = tm;
            setTextStr(tm, std::to_wstring(shopCost[p]));

            const UnitDefinition* ud = cat.findUnit(shopConfs[p]);
            const uint64_t tn = arena.alloc(0x100);
            be.putU64(tn, cText.klass);
            textNameByPos[p] = tn;
            setTextStr(tn, utf8ToWide(ud ? ud->name : std::string()));

            const uint64_t hr = arena.alloc(0x200);
            be.putU64(hr, cHr.klass);
            be.putI32(hr + offHrIdx, p);
            be.putU64(hr + offHrMoney, tm);
            be.putU64(hr + offHrName, tn);
            be.putU64(hr + offHrBh, bhByPos[p]);
            hrByPos[p] = hr;
        }
        hrListObj = makeListObj(be, arena, cList.klass, cArr.klass,
                                {hrByPos[0], hrByPos[1], hrByPos[2], hrByPos[3], hrByPos[4]}, 16);
        be.putU64(buyHeroViewVa + offBvListHr, hrListObj);

        // CSoGame fields
        be.putU64(csoVa + oCsoVecBuy, shopListObj);
        be.putU64(csoVa + oCsoVecWait, emptyListObj);
        be.putU64(csoVa + oCsoVecBg, emptyListObj);
        be.putI32(csoVa + oCsoGameStart, 1700000123);
        be.putI32(csoVa + oCsoTurn, 3);
        roomStrObj = newString(L"ROOM-12345");
        battleStrObj = newString(L"BATTLE-AAA-001");
        be.putU64(csoVa + oCsoRoom, roomStrObj);
        be.putU64(csoVa + oCsoBattle, battleStrObj);
        be.putI32(csoVa + oCsoScene, 101);
        be.putI32(csoVa + oCsoSeat, 6);
        be.putU64(csoVa + oCsoPm, pmVa);

        // Static roots for BFS: holder staticFields direct slot + ChessModelManager singleton _Instance.
        cmmObj = arena.alloc(0x40);
        be.putU64(cmmObj, cCmm.klass);
        holderDirectSlotVa = cHolder.staticFields;      // raw static slot offset 0
        holderMgrSlotVa = cHolder.staticFields + 8;     // raw static slot offset 8
        cmmInstSlotVa = cCmm.staticFields;              // _Instance static field at offset 0
        cmmObjCsoSlotVa = cmmObj + 0x10;
        setRootMode(0);
    }

    GameReaderConfig config() const { return makeTestConfig(baselinePath, rulesetDir); }

    int32_t bOff(const char* group, const char* key) const {
        return static_cast<int32_t>(baseline["verifiedLiveFieldOffsets"][group][key].asInt64(-1));
    }

    uint64_t newString(const std::wstring& w) {
        const uint64_t p = arena.alloc(0x20 + w.size() * 2 + 16);
        be.putIl2CppString(p, w);
        return p;
    }

    void setTextStr(uint64_t textObj, const std::wstring& w) {
        be.putU64(textObj + offTextMText, newString(w));
    }

    static uint32_t encPlain(int plain, uint32_t M, uint32_t X) {
        const uint32_t prod = static_cast<uint32_t>(static_cast<int64_t>(plain + 1) *
                                                    static_cast<int64_t>(static_cast<int32_t>(M)));
        return prod ^ X;
    }

    void writeEconCpl(uint64_t cpl, const Econ& e, uint32_t m, uint32_t x) {
        be.putU32(cpl + oCplLevel, encPlain(e.level, m, x));
        be.putU32(cpl + oCplExp, encPlain(e.exp, m, x));
        be.putU32(cpl + oCplLife, encPlain(e.life, m, x));
        be.putU32(cpl + oCplMoney, encPlain(e.gold, m, x));
        be.putI32(cpl + oCplFakeExp, e.exp);
        be.putI32(cpl + oCplFakeLife, e.life);
        be.putI32(cpl + oCplFakeMoney, e.gold);
        be.putI32(cpl + oCplFakeLevel, e.level);
    }

    void applyEconomies() {
        be.putU32(keyObj + 0x18, curM);
        be.putU32(keyObj + 0x1C, curX);
        writeEconCpl(cplLocal, eLocal, curM, curX);
        writeEconCpl(cplOpp0, eOpp0, curM, curX);
        writeEconCpl(cplOpp1, eOpp1, curM, curX);
        writeEconCpl(cplMirror, eMirror, curM, curX);
    }

    void setKeys(uint32_t m, uint32_t x) {
        curM = m;
        curX = x;
        applyEconomies();
    }

    void setLocalGold(int g) {
        eLocal.gold = g;
        writeEconCpl(cplLocal, eLocal, curM, curX);
    }

    void setTurnState(int ts) { be.putI32(csoVa + oCsoTurn, ts); }

    void setRootMode(int mode) {
        // Zero all custom holder static slots and cmmObj instance fields first
        for (uint64_t sfBase : {cHolder.staticFields, cCmm.staticFields}) {
            for (uint64_t off = 0; off < 0x40; off += 8) be.putU64(sfBase + off, 0);
        }
        be.putU64(cmmObj + 0x10, 0);
        be.putU64(cmmObj + 0x18, 0);

        if (mode == 0) { // both direct static CSoGame and manager chain
            be.putU64(holderDirectSlotVa, csoVa);
            be.putU64(cmmInstSlotVa, cmmObj);
            be.putU64(cmmObjCsoSlotVa, csoVa);
        } else if (mode == 1) { // direct static slot only
            be.putU64(holderDirectSlotVa, csoVa);
        } else if (mode == 2) { // 2-hop manager object chain only
            be.putU64(cmmInstSlotVa, cmmObj);
            be.putU64(holderMgrSlotVa, cmmObj);
            be.putU64(cmmObjCsoSlotVa, csoVa);
        }
        // mode 3 leaves static roots pointing only to StoreViewDynamicLoadCore UI graph -> lobby/no CSoGame root.
    }

    uint64_t ptrMapEntryForKey(const MapH& m, int32_t key) const {
        const int32_t cnt = be.get<int32_t>(m.mapVa + 0x40);
        for (int32_t i = 0; i < cnt && i < 64; ++i) {
            for (uint64_t s = 0; s < m.ml; ++s) {
                const uint64_t e = m.arrVa + 0x20 + s * 0x20ULL;
                if (be.get<int32_t>(e) == key) return e;
            }
        }
        return 0;
    }

private:
    int pickCost3Conf() const {
        for (const auto& u : cat.units()) {
            if (u.poolEligible && u.star == 1 && u.costTier == 3) return u.definitionId;
        }
        return 11550;
    }

    uint64_t makeHero(int64_t confID, int pos, bool isReal, std::vector<uint64_t>& outList) {
        static thread_local int32_t nextEntId = 90001;
        const uint64_t ev = arena.alloc(0x40);
        be.putU64(ev, cEnt.klass);
        be.putI32(ev + oEntId, nextEntId++);
        be.putI32(ev + oEntConf, static_cast<int32_t>(confID));

        const uint64_t h = arena.alloc(0x40);
        be.putU64(h, cHero.klass);
        be.putU64(h + 0x10, ev);
        be.putI32(h + 0x18, isReal ? 1 : 0);
        be.putI32(h + 0x1C, pos);
        be.putU8(h + 0x28, isReal ? 1 : 0);
        outList.push_back(h);
        return h;
    }

    uint64_t makeHeroMgr(const std::vector<uint64_t>& heroes, int maxNum, int posType) {
        std::vector<std::pair<int32_t, uint64_t>> entries;
        for (size_t i = 0; i < heroes.size(); ++i) {
            entries.emplace_back(static_cast<int32_t>(i), heroes[i]);
        }
        MapH m = makePtrMap(be, arena, cMap.klass, cArr.klass, entries, 16);
        const uint64_t mgr = arena.alloc(0x40);
        be.putU64(mgr, cMgr.klass);
        be.putU64(mgr + 0x20, m.mapVa);
        be.putI32(mgr + 0x28, maxNum);
        be.putI32(mgr + 0x2C, posType);
        return mgr;
    }
};

} // namespace

namespace {

void testBindLifecycleAndBaseline() {
    section("bindProcess / lifecycle / layout baseline contract");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    check(!GameReaderConfig{}.enableAutoEligibility, "GameReaderConfig.enableAutoEligibility defaults to false (Observe/Advise)");

    MatchFixture fx(bp, rd);
    fx.setRootMode(3); // lobby: no reachable CSoGame root
    GameReaderConfig cfg = fx.config();
    GameReader r(fx.rbe, cfg);
    check(!r.isBound(), "initially not bound");
    check(r.pid() == 0, "initial pid() is 0");
    check(r.sceneEpoch() == 0 && r.processEpoch() == 0 && r.localSeq() == 0, "initial epochs and localSeq are 0");
    check(r.bindProcess(8888), "bindProcess succeeds in lobby (no CSoGame yet)");
    check(r.isBound() && r.pid() == 8888, "bound and pid()==8888 after bindProcess");
    check(r.processEpoch() == 1, "first successful bindProcess sets processEpoch to 1");
    check(!r.hasCachedRoots(), "hasCachedRoots false in lobby after bindProcess");
    check(r.catalogLoaded() && r.catalog().loaded(), "IdCatalog auto-loaded from rulesetDir");
    check(r.loadLayoutBaseline("", nullptr), "loadLayoutBaseline(empty path) returns true");

    std::string lerr;
    check(!r.loadLayoutBaseline("D:/jcc/build/work_game/no_such_layout_baseline_98765.json", &lerr) &&
          !lerr.empty() && !r.lastError().empty(),
          "loadLayoutBaseline(missing file) returns false and fills error + lastError");

    std::filesystem::path workDir = std::filesystem::current_path() / "build" / "work_game";
    std::error_code ec;
    std::filesystem::create_directories(workDir, ec);
    const std::string badPath = (workDir / "game_test_invalid_layout_tmp.json").string();
    {
        std::ofstream out(badPath, std::ios::binary | std::ios::trunc);
        out << "{ not valid json ";
    }
    lerr.clear();
    check(!r.loadLayoutBaseline(badPath, &lerr) && !lerr.empty(), "loadLayoutBaseline(invalid JSON) returns false");
    std::filesystem::remove(badPath, ec);
    check(!std::filesystem::exists(badPath), "temporary invalid baseline file removed");

    check(r.loadLayoutBaseline(bp, &lerr) && lerr.empty(), "loadLayoutBaseline(real baseline) succeeds and clears error");

    // Redundant same-identity bind does not bump processEpoch; unbind -> pid()==0; rebind bumps processEpoch.
    const uint64_t pe0 = r.processEpoch();
    check(r.bindProcess(8888) && r.processEpoch() == pe0, "same-identity repeat bindProcess keeps processEpoch");
    r.unbind();
    check(!r.isBound() && r.pid() == 0 && !r.hasCachedRoots(), "unbind clears bound state, roots and pid()");
    check(r.bindProcess(8888) && r.processEpoch() == pe0 + 1, "bindProcess after unbind increments processEpoch");

    // Wrong PID and expectedStartTime mismatch fail closed.
    GameReader rBad(fx.be, fx.config());
    check(!rBad.bindProcess(9999) && !rBad.isBound() && !rBad.lastError().empty(), "bindProcess wrong PID rejected");
    check(!rBad.bindProcess(8888, 0xDEADBEEFULL) && !rBad.isBound(), "bindProcess mismatched expectedStartTime rejected");

    // Missing required class fails closed with clear error.
    {
        MatchFixture fxMissing(bp, rd);
        fxMissing.be.putU16(fxMissing.cBh.klass + 0x124, 1); // TAC_BuyHero fieldCount below minFieldCount
        GameReader rMiss(fxMissing.be, fxMissing.config());
        check(!rMiss.bindProcess(8888) && !rMiss.isBound() && !rMiss.lastError().empty(),
              "bindProcess fails when required class TAC_BuyHero lookup fails");
        check(rMiss.pid() == 0, "pid() 0 after failed bindProcess");
    }

    // Missing layoutBaselinePath file: bind continues with live FieldInfo, layoutVerified reflects live
    // FieldInfo and snapshot warnings retain the baseline warning on every snapshot.
    {
        MatchFixture fxLive(bp, rd);
        GameReaderConfig c2 = fxLive.config();
        c2.layoutBaselinePath = "D:/jcc/no_such_layout_baseline_file_abc.json";
        GameReader rl(fxLive.rbe, c2);
        check(rl.bindProcess(8888), "bindProcess continues with live FieldInfo when baseline file missing");
        GameSnapshot s = rl.poll();
        check(s.validForRead && s.layoutVerified, "snapshot valid with layoutVerified=true from live FieldInfo");
        check(hasWarning(s, "layout baseline not applied"), "snapshot warnings carry persistent layout baseline warning");
        GameSnapshot s2 = rl.poll();
        check(hasWarning(s2, "layout baseline not applied"), "layout baseline warning persists across snapshots");
    }

    // External loadLayoutBaseline + custom decryptSlotRva hex string override honored.
    {
        MatchFixture fxKey(bp, rd);
        const uint64_t customRva = 0x2222000ULL;
        fxKey.be.putU64(fxKey.GA + customRva, fxKey.kd);
        fxKey.be.putU64(fxKey.keySlotVa, 0); // original default slot zeroed -> only custom slot works

        Value custom = fxKey.baseline;
        custom.members()["gaRva"].set("decryptSlotRva", Value::str("0x2222000"));
        const std::string customPath = (workDir / "game_test_custom_layout_tmp.json").string();
        {
            std::ofstream out(customPath, std::ios::binary | std::ios::trunc);
            out << custom.dump(2);
        }
        GameReaderConfig c3 = fxKey.config();
        c3.layoutBaselinePath = customPath;
        GameReader rk(fxKey.rbe, c3);
        check(rk.bindProcess(8888), "bindProcess with custom baseline decryptSlotRva succeeds");
        GameSnapshot s = rk.poll();
        check(s.validForRead && s.gold == 69 && s.cryptoM == 37, "custom gaRva.decryptSlotRva applied from hex string");

        // Explicit loadLayoutBaseline(path) outside bindProcess also takes effect immediately for subsequent capture.
        GameReader rExt(fxKey.rbe, c3);
        lerr.clear();
        check(rExt.loadLayoutBaseline(customPath, &lerr), "explicit loadLayoutBaseline(customPath) returned true");
        check(rExt.bindProcess(8888), "explicit loadLayoutBaseline before/around bind works");
        GameSnapshot se = rExt.poll();
        check(se.validForRead && se.gold == 69, "explicit loadLayoutBaseline persisted in reader config");
        std::filesystem::remove(customPath, ec);
        check(!std::filesystem::exists(customPath), "temporary custom baseline file removed");
    }

    // rulesetDir empty + setCatalog injection.
    {
        MatchFixture fxCat(bp, rd);
        GameReaderConfig cc = fxCat.config();
        cc.rulesetDir.clear();
        GameReader rCat(fxCat.rbe, cc);
        check(rCat.bindProcess(8888) && !rCat.catalogLoaded(), "empty rulesetDir leaves catalog unloaded until setCatalog");
        rCat.setCatalog(fxCat.cat);
        check(rCat.catalogLoaded() && rCat.catalog().findUnit(11550) != nullptr, "setCatalog injects loaded catalog");
        GameSnapshot s = rCat.captureOnce(true);
        if (!(s.validForRead && s.shop.size() == 5 && !s.shop.empty() && !s.shop[0].name.empty())) {
            std::printf("[DIAG] rCat snapshot: valid=%d shopSize=%zu stale=%s\n",
                        static_cast<int>(s.validForRead), s.shop.size(), s.staleReason.c_str());
            for (const auto& w : s.warnings) std::printf("[DIAG][rCat warn] %s\n", w.c_str());
            std::fflush(stdout);
        }
        check(s.validForRead && s.shop.size() == 5 && !s.shop[0].name.empty(), "injected catalog maps shop names without file load");
    }
}

void testRootDiscoveryModes() {
    section("discoverRoots static/2-hop modes and cache fast validation");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");

    // Mode 1: CSoGame directly in initialized class staticFields.
    {
        MatchFixture fx(bp, rd);
        fx.setRootMode(1);
        GameReader r(fx.rbe, fx.config());
        check(r.bindProcess(8888) && !r.hasCachedRoots(), "mode 1 bind ok, roots not yet cached");
        check(r.discoverRoots(false), "discoverRoots(false) finds direct static CSoGame root");
        check(r.hasCachedRoots(), "hasCachedRoots true after discoverRoots");
        GameSnapshot s = r.captureOnce(true);
        check(s.validForRead && s.csoAddr == fx.csoVa && s.playerMgrAddr == fx.pmVa && s.localPlayerAddr == fx.cplLocal,
              "discovered roots yield verified snapshot with exact CSoGame/PlayerMgr/localPlayer VAs");
        check(s.csoClassName == "SegmentCSogame", "csoClassName is SegmentCSogame (subclass instance)");
        const uint64_t ep = r.sceneEpoch();
        check(r.discoverRoots(true) && r.sceneEpoch() == ep, "force discoverRoots(true) validates cached roots without epoch churn");
    }

    // Mode 2: only reachable via static holder -> manager object -> CSoGame field (2-hop BFS).
    {
        MatchFixture fx(bp, rd);
        fx.setRootMode(2);
        GameReader r(fx.rbe, fx.config());
        check(r.bindProcess(8888), "mode 2 bind ok");
        GameSnapshot s = r.captureOnce(true); // auto-discover inside captureOnce when uncached
        check(s.validForRead && r.hasCachedRoots() && s.csoAddr == fx.csoVa,
              "mode 2 2-hop BFS discovery finds CSoGame and captureOnce auto-discovers");
    }

    // Lobby hidden roots: bounded BFS returns false without crashing, poll stale and cooldown does zero IO.
    {
        MatchFixture fx(bp, rd);
        fx.setRootMode(3);
        GameReaderConfig c = fx.config();
        c.rootRediscoverCooldownMs = 60000;
        GameReader r(fx.rbe, c);
        check(r.bindProcess(8888), "lobby bind ok");
        const BackendIoStats io0 = fx.be.ioStats();
        check(!r.discoverRoots(false), "lobby discoverRoots(false) returns false without verified CSoGame");
        const BackendIoStats io1 = fx.be.ioStats();
        check(io1.bytesRequested > io0.bytesRequested, "first root discovery performed bounded reads");

        check(!r.discoverRoots(false), "second discoverRoots within cooldown returns false");
        const BackendIoStats io2 = fx.be.ioStats();
        check(io2.bytesRequested == io1.bytesRequested && io2.readCalls == io1.readCalls &&
              io2.scatterCalls == io1.scatterCalls,
              "second discoverRoots inside cooldown window performs ZERO memory IO");
        const BackendIoStats ioBeforeForce = fx.be.ioStats();
        r.discoverRoots(true); // force=true must bypass cooldown and do real bounded discovery IO
        const BackendIoStats ioAfterForce = fx.be.ioStats();
        check(ioAfterForce.bytesRequested > ioBeforeForce.bytesRequested,
              "force discoverRoots(true) bypasses cooldown and performs discovery reads");
        GameSnapshot s = r.poll();
        check(!s.validForRead && s.stale && !s.inMatch && s.gold == -1, "lobby poll returns stale inMatch=false snapshot");
    }
}

void testFastStaticRootChains() {
    section("O(1) static singleton fast root chains (inherited ms_instance) and BFS fallback");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");

    MatchFixture fx(bp, rd);
    fx.setRootMode(3); // classic BFS static roots cannot reach CSoGame in this mode
    auto cRel = makeClass(fx.be, fx.arena, "ReleaseSingletonFixture", "", 0,
                          {FieldSpec{"ms_instance", 0, 0x10, 0x12}}, 0x40, 0x40, 1);
    auto cAd = makeClass(fx.be, fx.arena, "LockStepCoroutineAdapter", "", cRel.klass,
                         {FieldSpec{"_World", 0x10, 0x06, 0x12}}, 0, 0x40, 1);
    auto cW = makeClass(fx.be, fx.arena, "MicroObjectFixtureWorld", "", 0,
                        {FieldSpec{"CSoGame", 0x10, 0x06, 0x12}}, 0, 0x40, 1);
    fx.be.putU64(fx.classCacheArr + 32 * 8, cRel.klass);
    fx.be.putU64(fx.classCacheArr + 33 * 8, cAd.klass);
    fx.be.putU64(fx.classCacheArr + 34 * 8, cW.klass);

    const uint64_t adapterObj = fx.arena.alloc(0x40);
    const uint64_t worldObj = fx.arena.alloc(0x40);
    fx.be.putU64(adapterObj, cAd.klass);
    fx.be.putU64(worldObj, cW.klass);
    fx.be.putU64(adapterObj + 0x10, worldObj);
    fx.be.putU64(worldObj + 0x10, fx.csoVa);
    fx.be.putU64(cRel.staticFields + 0, adapterObj); // ms_instance lives in declaring base static_fields

    GameReader r(fx.rbe, fx.config());
    check(r.bindProcess(8888) && !r.hasCachedRoots(), "fast-chain rig bind ok (mode 3 hides BFS roots)");
    const BackendIoStats io0 = fx.be.ioStats();
    check(r.discoverRoots(true) && r.hasCachedRoots(),
          "fast chain A finds CSoGame via inherited ms_instance when BFS static roots do not expose it");
    const BackendIoStats io1 = fx.be.ioStats();
    check(io1.bytesRequested > io0.bytesRequested &&
              (io1.bytesRequested - io0.bytesRequested) < 128 * 1024,
          "fast chain discovery skips 512KB classCache BFS scan (requested bytes delta < 128KB)");
    GameSnapshot s = r.captureOnce(false);
    check(s.validForRead && s.csoAddr == fx.csoVa && s.playerMgrAddr == fx.pmVa && s.gold == fx.eLocal.gold,
          "fast-chain-discovered roots yield valid snapshot with exact root VAs and gold");

    // Strict root gate still applies to fast chain candidates: point world.CSoGame to a pointer-free
    // non-CSoGame dead-end object so neither fast chain nor BFS back-pointer harvest can reach csoVa.
    const uint64_t decoyObj = fx.arena.alloc(0x40);
    fx.be.putU64(decoyObj, fx.cHolder.klass);
    fx.be.putU64(worldObj + 0x10, decoyObj);
    r.invalidateMatchRoots("fast chain decoy target test");
    check(!r.discoverRoots(true) && !r.hasCachedRoots(),
          "fast chain decoy candidate failing strict CSoGame gate is rejected (BFS fallback also finds none)");

    // Broken chain (null _World) after explicit invalidation falls back cleanly to BFS with no fake roots.
    fx.be.putU64(worldObj + 0x10, fx.csoVa);
    fx.be.putU64(adapterObj + 0x10, 0);
    r.invalidateMatchRoots("fast chain broken link test");
    check(!r.discoverRoots(true) && !r.hasCachedRoots(),
          "broken fast chain (_World==0) fails closed after BFS fallback in mode 3");
}

void testHappySnapshotAndAutoGates() {
    section("happy snapshot fields, mirrors, pool, units, UI planes and validForAuto gates");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd);

    GameReaderConfig cfg = fx.config(); // default enableAutoEligibility=false
    GameReader r(fx.rbe, cfg);
    check(r.bindProcess(8888), "happy bindProcess");
    GameSnapshot s = r.poll(); // poll auto-discovers roots on first call (lastRediscoverAttemptMs==0)
    if (!(s.validForRead && !s.stale && s.inMatch)) {
        std::printf("[DIAG] first poll failed: staleReason=%s warnings=%zu shopSize=%zu\n",
                    s.staleReason.c_str(), s.warnings.size(), s.shop.size());
        for (const auto& w : s.warnings) std::printf("[DIAG][warn] %s\n", w.c_str());
        std::fflush(stdout);
    }
    check(s.validForRead && !s.stale && s.inMatch, "first poll() validForRead, !stale, inMatch");
    check(s.layoutVerified, "snapshot layoutVerified true against baseline");
    check(!s.validForAuto, "default enableAutoEligibility=false forces validForAuto=false");
    check(s.localSeq == 1 && r.localSeq() == 1, "first snapshot localSeq == 1");

    check(s.gold == 69 && s.level == 4 && s.exp == 18 && s.hp == 71, "local decrypted gold/level/exp/hp exact (69/4/18/71)");
    check(s.cryptoRemaindersOk && s.goldMirrorMatch && s.expMirrorMatch && s.lifeMirrorMatch,
          "all crypto remainder and mirror flags true");
    check(s.goldMirror == 69 && s.expMirror == 18 && s.lifeMirror == 71, "plain mirror fields recorded");
    check(s.cryptoM == 37 && s.cryptoX == 0x1B02EC10u, "snapshot reports live M/X");
    check(s.refreshCost.has_value() && *s.refreshCost == 2, "optional refreshCost read via CostData.CostValue");
    check(s.unitCap == -1, "unitCap stays -1 when no verified direct population cap field");
    check(s.benchCapacity == 9, "local benchCapacity from bench mgr m_iMaxHeroNum == 9");

    check(s.csoClassName == "SegmentCSogame" && s.mySeatId == 6, "csoClassName and mySeatId exact");
    check(s.mVecPlayerCount == 3 && s.mirrorPlayerCount == 1, "m_vecPlayer count 3 and mirror count 1 isolated");
    check(s.turnState == 3 && s.phase == Phase::Planning, "turnState 3 maps to Phase::Planning");
    check(s.pid == 8888 && s.cr3 == fx.be.identity_.cr3 && s.gaBase == fx.GA &&
          s.processStartTime == fx.be.identity_.startTimeFileTime, "process identity fields match bound identity");
    check(s.roomId == "ROOM-12345" && s.battleId == "BATTLE-AAA-001" && s.sceneId == 101 && s.gameStartTime == 1700000123,
          "roomId/battleId/sceneId/gameStartTime fields filled");
    check(!s.matchKey.empty() && s.csoAddr == fx.csoVa && s.playerMgrAddr == fx.pmVa &&
          s.localPlayerAddr == fx.cplLocal && s.heroPoolAddr == fx.heroPoolVa, "root diagnostic VAs and matchKey filled");
    check(s.ttlMs == cfg.snapshotTtlMs && s.isFresh(jcc::drv::steadyNowMs()), "snapshot TTL/freshness semantics valid");
    check(s.semanticHash != 0 && s.shopRevision == 1, "semanticHash nonzero and initial shopRevision==1");
    check(s.conflicts.empty(), "no cross-plane conflicts in happy fixture");

    // Players: only m_vecPlayer, never m_mirroPlayer
    check(s.players.size() == 3, "players.size()==3 (m_mirroPlayer entry excluded)");
    bool anyMirrorAddr = false;
    for (const auto& p : s.players) {
        if (p.isMirror || p.objectAddr == fx.cplMirror) anyMirrorAddr = true;
        check(p.alive && p.aliveKnown && p.cryptoValidated, "each m_vecPlayer player alive/cryptoValidated in fixture");
    }
    check(!anyMirrorAddr, "no PlayerState comes from m_mirroPlayer object");
    int localIdx = -1;
    for (size_t i = 0; i < s.players.size(); ++i) if (s.players[i].isLocal) localIdx = static_cast<int>(i);
    check(localIdx >= 0, "exactly local player flagged isLocal");
    if (localIdx >= 0) {
        const PlayerState& lp = s.players[static_cast<size_t>(localIdx)];
        check(lp.chairId == 6 && lp.playerId == 1006 && lp.hp.value_or(-1) == 71 && lp.gold.value_or(-1) == 69 &&
              lp.level.value_or(-1) == 4 && lp.benchCapacity == 9, "local PlayerState fields exact");
    }

    // Shop sorted by iPos with original list index retained
    REQUIRE_OR_RETURN(s.shop.size() == 5, "shop has 5 slots before slot loop");
    check(s.shopListSize == 5, "raw shopListSize 5");
    for (int k = 0; k < 5; ++k) {
        const ShopSlot& sl = s.shop[static_cast<size_t>(k)];
        check(sl.iPos == k && sl.index == 4 - k, "shop sorted by iPos and slot.index keeps original list position");
        check(sl.occupied && !sl.sold, "shop slot occupied and sold=false");
        const UnitDefinition* ud = fx.cat.findUnit(fx.shopConfs[k]);
        check(ud && sl.definitionId == fx.shopConfs[k], "shop definitionId matches expected confID");
        if (ud) {
            check(sl.name == ud->name && !sl.name.empty(), "shop UTF-8 Chinese name mapped from IdCatalog");
            check(sl.poolKey == ud->poolKey && sl.poolKey > 0, "shop poolKey mapped from catalog");
            check(sl.star == ud->star && sl.costTier == ud->costTier, "shop star/costTier from catalog");
        }
        check(sl.cost == fx.shopCost[k] && sl.poolPriceMatchKnown && sl.poolPriceMatch,
              "shop cost and chess.js price cross-check match");
        check(sl.poolNodeCountKnown && sl.poolNodeCount == sl.leftCount && sl.leftCount == fx.shopLeft[k],
              "poolNodeCount from pool m_iCount matches leftCount");
        check(sl.offerToken != 0, "shop offerToken nonzero");
        check(sl.uiSlotMatched && sl.uiMoneyMatches && sl.uiHeroRootAddr != 0, "slot UI linked and price matches");
        check(sl.uiMoneyTextObj != 0 && sl.uiMoneyText == std::to_string(sl.cost), "slot uiMoneyTextObj/text filled");
        check(!sl.uiNameText.empty(), "slot uiNameText filled");
        if (ud) check(sl.uiNameText == ud->name, "slot uiNameText Chinese UTF-8 matches hero name");
        check(!sl.shopLockedKnown || sl.shopLocked == s.shopLocked, "slot shopLocked mirrors shop-level lock state");
    }
    std::set<uint64_t> tokens;
    for (const auto& sl : s.shop) tokens.insert(sl.offerToken);
    check(tokens.size() == 5, "all 5 offerToken values distinct");

    // Pool & weights
    check(static_cast<int>(s.poolNodes.size()) == fx.expectedPoolNodeCount, "poolNodes count matches fixture node count");
    check(s.poolSummaryByQuality.size() == 5, "poolSummaryByQuality covers all 5 cost qualities");
    int kindsTotal = 0;
    int64_t sumCountTotal = 0;
    for (const auto& [q, sum] : s.poolSummaryByQuality) {
        (void)q;
        kindsTotal += sum.kinds;
        sumCountTotal += sum.sumCount;
    }
    check(kindsTotal == static_cast<int>(s.poolNodes.size()), "pool summary kinds sum equals poolNodes size");
    check(sumCountTotal > 0, "pool summary sumCount positive");
    check(s.levelWeightsPercent.count(1) && s.levelWeightsPercent.count(4) && s.levelWeightsPercent.count(10),
          "levelWeightsPercent contains L1/L4/L10");
    check(s.levelWeightsPercent.count(4) && s.levelWeightsPercent.at(4) == std::array<int, 5>{55, 30, 15, 0, 0},
          "L4 weights {55,30,15,0,0}");
    check(s.localLevelWeightsPercent == kW_L4, "localLevelWeightsPercent matches level 4 weights");
    check(s.lastPoolReadAtMs > 0, "lastPoolReadAtMs set when pool read");

    // Units classification & non-dedupe of distinct objects
    check(!s.units.empty(), "units table populated");
    bool mirrorUnitPresent = false;
    for (const auto& u : s.units) if (u.objectAddr == fx.mirrorHeroVa) mirrorUnitPresent = true;
    check(!mirrorUnitPresent, "mirror player's unit excluded from units table");

    const UnitInstance* u21550 = nullptr;
    const UnitInstance* uSummon = nullptr;
    const UnitInstance* uClone = nullptr;
    const UnitInstance* uVariant = nullptr;
    int sameConfCount = 0;
    std::set<uint64_t> sameConfUids;
    for (const auto& u : s.units) {
        check(u.instanceUid != 0, "unit instanceUid nonzero");
        check(!u.isMirror, "m_vecPlayer unit isMirror=false");
        if (u.definitionId == 21550 && u.ownerChairId == 6) u21550 = &u;
        if (u.objectAddr == fx.summonHeroVa) uSummon = &u;
        if (u.objectAddr == fx.cloneHeroVa) uClone = &u;
        if (u.objectAddr == fx.variantHeroVa) uVariant = &u;
        if (u.definitionId == 11550 && u.ownerChairId == 6 && !u.onBench) {
            ++sameConfCount;
            sameConfUids.insert(u.instanceUid);
        }
    }
    check(u21550 && u21550->poolKey == 11550 && u21550->star == 2 && u21550->poolEligible &&
          u21550->kind == UnitOccupancyKind::PoolChampion && !u21550->name.empty(),
          "21550 maps to poolKey 11550 star 2 poolEligible=true");
    check(uSummon && !uSummon->poolEligible && uSummon->kind == UnitOccupancyKind::Summon && uSummon->poolKey == 0,
          "summon 18101 poolEligible=false kind=Summon poolKey=0");
    check(uClone && !uClone->poolEligible && uClone->kind == UnitOccupancyKind::Clone,
          "m_bIsRealHero=false unit marked Clone poolEligible=false");
    check(uVariant && !uVariant->poolEligible && uVariant->kind == UnitOccupancyKind::PoolChampion,
          "pool-eligible unit whose poolKey not in live pool excluded (poolEligible=false)");
    check(sameConfCount == 2 && sameConfUids.size() == 2, "two distinct units with same confID get distinct instanceUid");

    // Pool counts primary plane: poolNodeCount equals live CTAC_HeroKuNode.m_iCount directly.
    bool poolCountMatchesNodeField = true;
    for (const auto& sl : s.shop) {
        const auto it = fx.poolNodeVaByConf.find(sl.definitionId);
        if (it == fx.poolNodeVaByConf.end() || !sl.poolNodeCountKnown ||
            sl.poolNodeCount != fx.be.get<int32_t>(it->second + fx.oNodeCnt)) {
            poolCountMatchesNodeField = false;
        }
    }
    check(poolCountMatchesNodeField, "shop poolNodeCount equals CTAC_HeroKuNode.m_iCount main plane");

    // Lock state from BuyHeroView._bLock
    check(s.shopLockKnown && !s.shopLocked, "shopLockKnown=true and initially unlocked");
    fx.be.putU8(fx.buyHeroViewVa + fx.offBvLock, 1);
    GameSnapshot sLocked = r.poll();
    check(sLocked.shopLockKnown && sLocked.shopLocked, "_bLock=1 reflected as shopLocked");
    bool allSlotLocks = true;
    for (const auto& sl : sLocked.shop) if (!(sl.shopLocked && sl.shopLockedKnown)) allSlotLocks = false;
    check(allSlotLocks, "all ShopSlot shopLocked/shopLockedKnown updated");
    fx.be.putU8(fx.buyHeroViewVa + fx.offBvLock, 0);

    // localSeq monotonic across calls
    GameSnapshot sNext = r.captureOnce(false);
    check(sNext.localSeq == sLocked.localSeq + 1 && r.localSeq() == sNext.localSeq, "localSeq increments by 1 per snapshot");

    // Mirror count 0 case
    fx.be.putI32(fx.mmpMap.mapVa + 0x40, 0);
    GameSnapshot sMir0 = r.captureOnce(false);
    check(sMir0.mirrorPlayerCount == 0 && sMir0.players.size() == 3, "mirrorPlayerCount reflects 0 when mirror map empty");
    fx.be.putI32(fx.mmpMap.mapVa + 0x40, 1);

    // Auto eligibility reader: full chain green -> validForAuto true
    GameReaderConfig autoCfg = fx.config();
    autoCfg.enableAutoEligibility = true;
    GameReader rAuto(fx.rbe, autoCfg);
    check(rAuto.bindProcess(8888), "auto reader bindProcess");
    GameSnapshot sa = rAuto.poll();
    check(sa.validForRead && sa.layoutVerified && sa.uiGoldAvailable && sa.uiGoldMatches &&
          sa.uiGoldText == "69" && sa.uiGoldValue == 69, "auto reader UI gold text matches logic gold");
    check(sa.uiShopSlotsChecked == 5 && sa.uiShopSlotsMatched == 5, "UI HeroRoot 5 slots checked & matched");
    check(sa.buyHeroViewAddr == fx.buyHeroViewVa && sa.coinViewAddr == fx.coinViewObj, "UI diagnostic VAs filled");
    check(sa.validForAuto, "enableAutoEligibility=true with all gates green yields validForAuto=true");

    // turnState 3 -> 5: shopRevision/offerToken/semanticHash unchanged; phase gate blocks validForAuto.
    fx.setTurnState(5);
    GameSnapshot s5 = rAuto.poll();
    check(s5.validForRead && s5.turnState == 5 && s5.phase == Phase::Transition, "turnState 5 still validForRead, phase Transition");
    check(s5.shopRevision == sa.shopRevision && s5.semanticHash == sa.semanticHash, "shopRevision and semanticHash ignore turnState");
    bool sameTokens = s5.shop.size() == sa.shop.size();
    for (size_t i = 0; i < s5.shop.size() && i < sa.shop.size(); ++i) if (s5.shop[i].offerToken != sa.shop[i].offerToken) sameTokens = false;
    check(sameTokens, "offerTokens unchanged across turnState 3->5 with same shop content");
    check(!s5.validForAuto, "turnState 5 outside Planning phase whitelist -> validForAuto=false");
    fx.setTurnState(3);
    GameSnapshot sBack = rAuto.poll();
    check(sBack.validForAuto && sBack.validForRead, "back to turnState 3 restores validForAuto=true");

    // Budget gate blocks auto while validForRead remains true.
    GameReaderConfig budgetCfg = fx.config();
    budgetCfg.enableAutoEligibility = true;
    budgetCfg.maxSnapshotBudgetMs = 0;
    GameReader rBudget(fx.rbe, budgetCfg);
    check(rBudget.bindProcess(8888), "budget reader bind");
    GameSnapshot sb = rBudget.captureOnce(true);
    check(sb.validForRead && !sb.validForAuto, "maxSnapshotBudgetMs=0 forces validForAuto=false while validForRead=true");

    // requireUiGoldForAuto semantics when UI cross-check disabled.
    GameReaderConfig uiOffReq = fx.config();
    uiOffReq.enableAutoEligibility = true;
    uiOffReq.enableUiCrossCheck = false;
    uiOffReq.requireUiGoldForAuto = true;
    GameReader rU1(fx.rbe, uiOffReq);
    check(rU1.bindProcess(8888), "uiOffReq bind");
    GameSnapshot su1 = rU1.poll();
    check(su1.validForRead && !su1.uiGoldAvailable && !su1.validForAuto, "requireUiGoldForAuto=true blocks auto when UI gold unavailable");
    check(!su1.shopLockKnown, "shopLockKnown false when UI cross-check disabled");

    GameReaderConfig uiOffOpt = uiOffReq;
    uiOffOpt.requireUiGoldForAuto = false;
    GameReader rU2(fx.rbe, uiOffOpt);
    check(rU2.bindProcess(8888), "uiOffOpt bind");
    GameSnapshot su2 = rU2.poll();
    check(su2.validForRead && su2.validForAuto, "requireUiGoldForAuto=false allows auto without UI plane when all other gates pass");
}

void testDoubleReadStabilityAndTurnStateRace() {
    section("double-read stability: turnState race ignored, retries recover once, persistent churn degrades");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd);

    GameReaderConfig cfg = fx.config();
    cfg.enableAutoEligibility = true;
    cfg.stabilizeGapMs = 2;
    cfg.maxStabilizeRetries = 2;
    GameReader r(fx.rbe, cfg);
    check(r.bindProcess(8888), "double-read rig bind");
    GameSnapshot warm = r.poll();
    check(warm.validForRead && warm.validForAuto, "warm snapshot valid & auto before race injection");

    // 1) Flip turnState 3 -> 5 between Pass A local body read and Pass B: stability must NOT break.
    bool armedTurnFlip = true;
    fx.be.scatterItemFailHook = [&](uint64_t va, size_t size) -> bool {
        if (armedTurnFlip && va == fx.cplLocal && size >= 0x490) {
            fx.setTurnState(5);
            armedTurnFlip = false;
        }
        return false;
    };
    GameSnapshot sRace = r.poll();
    fx.be.scatterItemFailHook = nullptr;
    check(!armedTurnFlip, "turnState flip hook actually fired between double-read passes");
    check(sRace.validForRead && !sRace.stale, "turnState-only change between passes keeps validForRead=true");
    check(!hasWarning(sRace, "unstable"), "turnState not in double-read stability signature (no unstable warning)");
    check(sRace.turnState == 5 && !sRace.validForAuto, "latest pass turnState=5 reflected; phase whitelist sets auto=false");
    bool tokensSameAfterRace = sRace.shop.size() == warm.shop.size();
    for (size_t i = 0; i < sRace.shop.size() && i < warm.shop.size(); ++i) {
        if (sRace.shop[i].offerToken != warm.shop[i].offerToken) tokensSameAfterRace = false;
    }
    check(tokensSameAfterRace && sRace.shopRevision == warm.shopRevision, "offerToken/shopRevision stable across turnState flip");

    // 2) One-time shop mutation between Pass A and Pass B of attempt 0 -> retry attempt 1 stabilizes.
    fx.setTurnState(3);
    check(r.poll().validForAuto, "recovered to auto=true in turnState 3 before retry test");
    const int origCost0 = fx.shopCost[0];
    bool armedOnce = true;
    int bhBodyReads = 0;
    fx.be.scatterItemFailHook = [&](uint64_t va, size_t size) -> bool {
        if (va == fx.bhByPos[0]) ++bhBodyReads;
        if (armedOnce && va == fx.cplLocal && size >= 0x490) {
            fx.be.putI32(fx.bhByPos[0] + fx.oBhCost, origCost0 + 5);
            fx.setTextStr(fx.textMoneyByPos[0], std::to_wstring(origCost0 + 5));
            armedOnce = false;
        }
        return false;
    };
    GameSnapshot sRetry = r.poll();
    fx.be.scatterItemFailHook = nullptr;
    check(!armedOnce, "one-shot shop mutation hook fired");
    check(bhBodyReads >= 3, "double-read retried additional pair(s) after first mismatch (bh reads >= 3)");
    check(sRetry.validForRead && !sRetry.stale && !hasWarning(sRetry, "unstable"),
          "retry after transient mismatch produces stable snapshot without degraded unstable warning");
    bool foundNewCost = false;
    for (const auto& sl : sRetry.shop) if (sl.iPos == 0 && sl.cost == origCost0 + 5) foundNewCost = true;
    check(foundNewCost, "recovered snapshot carries updated shop cost after retry");
    check(sRetry.validForAuto, "recovered snapshot passes auto gates once stable");

    // Restore cost & UI text
    fx.be.putI32(fx.bhByPos[0] + fx.oBhCost, origCost0);
    fx.setTextStr(fx.textMoneyByPos[0], std::to_wstring(origCost0));
    check(r.poll().validForAuto, "restored shop cost returns validForAuto=true");

    // 3) Persistent alternating mutation on every bh read -> never double-read stable -> read-only degraded.
    int toggle = 0;
    fx.be.scatterItemFailHook = [&](uint64_t va, size_t size) -> bool {
        if (va == fx.bhByPos[0] && size == 0x28) {
            ++toggle;
            fx.be.putI32(fx.bhByPos[0] + fx.oBhCost, origCost0 + ((toggle % 2 == 0) ? 0 : 5));
        }
        return false;
    };
    GameSnapshot sUnstable = r.captureOnce(true);
    fx.be.scatterItemFailHook = nullptr;
    fx.be.putI32(fx.bhByPos[0] + fx.oBhCost, origCost0);
    check(sUnstable.validForRead && !sUnstable.stale, "persistent churn degrades to validForRead=true (self-valid last pass)");
    check(!sUnstable.validForAuto, "persistent churn sets validForAuto=false");
    check(hasWarning(sUnstable, "unstable"), "persistent churn emits double-read unstable warning");
    check(r.poll().validForAuto, "after churn stops auto recovers on next poll");

    // stabilizeGapMs == 0 special test-only single-pass mode: doubleReadStable recorded true + warning, no unstable.
    {
        MatchFixture fx0(bp, rd);
        GameReaderConfig c0 = fx0.config();
        c0.stabilizeGapMs = 0;
        c0.enableAutoEligibility = true;
        GameReader r0(fx0.rbe, c0);
        check(r0.bindProcess(8888), "stabilizeGapMs=0 rig bind");
        GameSnapshot sz = r0.poll();
        check(sz.validForRead && sz.validForAuto && !hasWarning(sz, "unstable"),
              "stabilizeGapMs=0 records double-read stable (validForAuto can pass in Planning)");
        check(hasWarning(sz, "double-read") || hasWarning(sz, "stability check skipped"),
              "stabilizeGapMs=0 single-pass mode emits explanatory warning");
    }

    // poll() poolRefreshMs cadence: initial pool read, immediate poll reuses cache, after cadence refreshes pool.
    {
        MatchFixture fxp(bp, rd);
        GameReaderConfig cp = fxp.config();
        cp.poolRefreshMs = 30;
        GameReader rp(fxp.rbe, cp);
        check(rp.bindProcess(8888), "pool cadence rig bind");
        GameSnapshot p0 = rp.poll();
        check(p0.validForRead && p0.lastPoolReadAtMs > 0, "pool cadence initial poll reads pool");
        GameSnapshot p1 = rp.poll();
        check(p1.lastPoolReadAtMs == p0.lastPoolReadAtMs, "immediate poll within poolRefreshMs reuses pool cache timestamp");
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        GameSnapshot p2 = rp.poll();
        check(p2.validForRead && p2.lastPoolReadAtMs > p0.lastPoolReadAtMs, "poll after poolRefreshMs refreshes pool and updates timestamp");
    }
}

void testCryptoFailClosed() {
    section("crypto remainders / money mirror / M=0 fail-closed and recovery");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd);
    GameReaderConfig cfg = fx.config();
    cfg.enableAutoEligibility = true;
    GameReader r(fx.rbe, cfg);
    check(r.bindProcess(8888), "crypto rig bind");
    GameSnapshot s0 = r.poll();
    check(s0.validForRead && s0.gold == 69, "initial gold 69 valid");

    // A: remainder non-zero (eu+1 keeps quotient & mirror equal but breaks remainder 0) -> fail-closed, no stale gold.
    const uint32_t origEnc = fx.be.get<uint32_t>(fx.cplLocal + fx.oCplMoney);
    const uint32_t eu = origEnc ^ fx.curX;
    fx.be.putU32(fx.cplLocal + fx.oCplMoney, (eu + 1u) ^ fx.curX);
    const uint64_t sceneBefore = r.sceneEpoch();
    GameSnapshot sA = r.poll();
    check(!sA.validForRead && !sA.validForAuto && sA.stale, "non-zero remainder fails validForRead/validForAuto/stale");
    check(!sA.staleReason.empty(), "non-zero remainder staleReason non-empty");
    check(sA.gold == -1 && sA.level == -1 && sA.exp == -1 && sA.hp == -1, "no old gold leaked on failed snapshot (all -1)");
    check(sA.shop.empty() && sA.units.empty(), "no stale shop/unit payload published on failed snapshot");
    check(sA.goldMirrorMatch && !sA.cryptoRemaindersOk, "remainder gate caught tamper even though mirror still matched");
    check(r.hasCachedRoots() && r.sceneEpoch() == sceneBefore, "pure crypto mismatch keeps verified root cache for fast recovery");

    fx.applyEconomies();
    check(r.poll().validForRead && r.catalogLoaded(), "economy restored -> next poll recovers validForRead");

    // B: remainder 0 but gold != m_iFakeMoney -> mirror mismatch fail-closed.
    fx.be.putU32(fx.cplLocal + fx.oCplMoney, MatchFixture::encPlain(75, fx.curM, fx.curX));
    GameSnapshot sB = r.poll();
    check(!sB.validForRead && !sB.validForAuto && sB.stale && sB.gold == -1, "gold mirror mismatch fail-closed");
    check(!sB.goldMirrorMatch && sB.cryptoRemaindersOk && sB.goldMirror == 69, "flags pinpoint gold mirror mismatch");

    fx.applyEconomies();
    check(r.poll().validForRead, "mirror restored recovers");

    // C: M == 0 division guard
    fx.be.putU32(fx.keyObj + 0x18, 0u);
    GameSnapshot sC = r.poll();
    check(!sC.validForRead && sC.stale && sC.gold == -1, "M==0 handled safely fail-closed without crash");
    fx.applyEconomies();
    check(r.poll().validForRead, "M restored recovers");

    // D: plausible-range sanity failure despite exact division
    fx.be.putU32(fx.cplLocal + fx.oCplLevel, MatchFixture::encPlain(250, fx.curM, fx.curX));
    GameSnapshot sD = r.poll();
    check(!sD.validForRead && !sD.cryptoRemaindersOk && sD.gold == -1, "out-of-range decrypted level rejected by sanity gate");
    fx.applyEconomies();
    check(r.poll().validForRead, "level restored recovers");

    // E: exp/life mirror mismatch is diagnostic warning only (money mirror + remainders are hard gates).
    fx.be.putI32(fx.cplLocal + fx.oCplFakeExp, 999);
    GameSnapshot sE = r.poll();
    check(sE.validForRead && !sE.expMirrorMatch && hasWarning(sE, "exp mirror"), "exp mirror mismatch warns without hard fail");
    fx.applyEconomies();
    check(r.poll().expMirrorMatch, "exp mirror flag restored");
}

void testDynamicKeysAndKeyObjRotation() {
    section("dynamic per-match M/X and keyObj object relocation retry");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd);
    GameReader r(fx.rbe, fx.config());
    check(r.bindProcess(8888), "key rig bind");
    check(r.poll().gold == 69, "initial gold 69");

    fx.setKeys(11u, 0x5A31C204u); // match-like M=11 key with different XOR
    GameSnapshot s1 = r.poll();
    check(s1.validForRead && s1.gold == 69 && s1.level == 4 && s1.exp == 18 && s1.hp == 71,
          "M/X changed to (11, new X) -> re-encrypted same plain values decrypt identically");
    check(s1.cryptoM == 11u && s1.cryptoX == 0x5A31C204u, "snapshot cryptoM/cryptoX updated to new key pair");

    // Relocate entire key object & chain to new addresses with new M=53 and gold=88 while cached keyObjVa still old.
    const uint64_t kd2 = fx.arena.alloc(0x140);
    const uint64_t sf2 = fx.arena.alloc(0x40);
    const uint64_t ko2 = fx.arena.alloc(0x40);
    fx.be.putU64(fx.keySlotVa, kd2);
    fx.be.putU64(kd2 + 0xB8, sf2);
    fx.be.putU64(sf2, ko2);
    fx.be.putU32(ko2 + 0x18, 53u);
    fx.be.putU32(ko2 + 0x1C, 0x0F1E2D3Cu);
    fx.curM = 53u;
    fx.curX = 0x0F1E2D3Cu;
    fx.setLocalGold(88);

    GameSnapshot s2 = r.captureOnce(true);
    check(s2.validForRead && s2.gold == 88, "cached keyObj stale -> one chain refresh retry recovers new gold 88");
    check(s2.cryptoM == 53u && s2.cryptoX == 0x0F1E2D3Cu, "refreshed snapshot reports new M/X from relocated keyObj");
    GameSnapshot s3 = r.poll();
    check(s3.validForRead && s3.gold == 88 && s3.cryptoM == 53u, "subsequent poll uses updated keyObj cache cleanly");
}

} // namespace

namespace {

void testMirrorSeatAndRootInvalidation() {
    section("seat/back-pointer/map corruption, CSoGame reuse, matchKey switch, GAME_END vs 12");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd); // rootRediscoverCooldownMs == 0 for deterministic recovery polls

    GameReaderConfig cfg = fx.config();
    cfg.enableAutoEligibility = true;
    GameReader r(fx.rbe, cfg);
    check(r.bindProcess(8888), "root invalidation rig bind");
    GameSnapshot s0 = r.poll();
    check(s0.validForRead, "initial snapshot valid");

    auto expectRecover = [&](const std::string& label) {
        GameSnapshot sr = r.poll();
        check(sr.validForRead && sr.gold == 69, label + ": next poll rediscovers and recovers validForRead");
    };

    // Local i8ChairId != mySeatId -> structural root failure
    fx.be.putI16(fx.cplLocal + fx.oCplChair, 4);
    GameSnapshot sChair = r.captureOnce(true);
    check(!sChair.validForRead && sChair.stale && !r.hasCachedRoots() && sChair.sceneEpoch > s0.sceneEpoch,
          "local i8ChairId mismatch invalidates roots and returns stale");
    check(sChair.gold == -1 && sChair.sceneEpoch > s0.sceneEpoch, "stale snapshot carries new sceneEpoch and no gold");
    fx.be.putI16(fx.cplLocal + fx.oCplChair, 6);
    expectRecover("chair restored");

    // m_vecPlayer key for local seat renamed so no key == mySeatId
    const uint64_t localEntry = fx.ptrMapEntryForKey(fx.mvpMap, 6);
    check(localEntry != 0, "found local entry slot in m_vecPlayer array");
    fx.be.putI32(localEntry + 0x00, 3);
    GameSnapshot sKey = r.captureOnce(true);
    check(!sKey.validForRead && sKey.stale && !r.hasCachedRoots(), "missing mySeatId key in m_vecPlayer fails closed");
    fx.be.putI32(localEntry + 0x00, 6);
    expectRecover("m_vecPlayer key restored");

    // Linked chain self-cycle on head -> cycle detection
    const int32_t headIdx = fx.be.get<int32_t>(fx.mvpMap.mapVa + 0x50);
    const uint64_t headEntry = fx.mvpMap.arrVa + 0x20 + static_cast<uint64_t>(headIdx) * 0x20ULL;
    const int32_t origNext = fx.be.get<int32_t>(headEntry + 0x0C);
    fx.be.putI32(headEntry + 0x0C, headIdx);
    GameSnapshot sCyc = r.captureOnce(true);
    check(!sCyc.validForRead && sCyc.stale && !r.hasCachedRoots(), "m_vecPlayer linked cycle fails closed");
    fx.be.putI32(headEntry + 0x0C, origNext);
    expectRecover("cycle link restored");

    // internalCount mismatch vs chain length
    fx.be.putI32(fx.mvpMap.mapVa + 0x40, 5);
    GameSnapshot sCnt = r.captureOnce(true);
    check(!sCnt.validForRead && sCnt.stale && !r.hasCachedRoots(), "m_vecPlayer internalCount mismatch fails closed");
    fx.be.putI32(fx.mvpMap.mapVa + 0x40, 3);
    expectRecover("internalCount restored");

    // Local CPlayer.CSoGame and PlayerMgr.CSoGame back-pointer losses
    fx.be.putU64(fx.cplLocal + fx.oCplCso, fx.pmVa);
    check(!r.captureOnce(true).validForRead && !r.hasCachedRoots(), "local CPlayer.CSoGame back-pointer loss invalidates");
    fx.be.putU64(fx.cplLocal + fx.oCplCso, fx.csoVa);
    expectRecover("local CSoGame back-pointer restored");

    fx.be.putU64(fx.pmVa + fx.oPmCso, 0);
    check(!r.captureOnce(true).validForRead && !r.hasCachedRoots(), "CPlayerMgr.CSoGame back-pointer loss invalidates");
    fx.be.putU64(fx.pmVa + fx.oPmCso, fx.csoVa);
    expectRecover("PlayerMgr back-pointer restored");

    // CSoGame object freed/reused by unrelated klass
    GameSnapshot beforeReuse = r.poll();
    fx.be.putU64(fx.csoVa, fx.cText.klass); // klass no longer CSoGame subclass
    GameSnapshot sReuse = r.captureOnce(true);
    check(!sReuse.validForRead && sReuse.stale, "CSoGame klass replaced by unrelated klass returns stale validForRead=false");
    check(sReuse.sceneEpoch > beforeReuse.sceneEpoch && !r.hasCachedRoots(), "CSoGame klass reuse increases sceneEpoch and clears roots");
    check(sReuse.gold == -1 && sReuse.shop.empty(), "CSoGame reuse never publishes old gold/shop");
    fx.be.putU64(fx.csoVa, fx.cSeg.klass);
    expectRecover("CSoGame klass restored");

    // CSoGame address REUSED in place: klass still SegmentCSogame but _battleId string changes
    GameSnapshot sPreSwitch = r.poll();
    const uint64_t scenePreSwitch = sPreSwitch.sceneEpoch;
    const uint64_t newBattleStr = fx.newString(L"BATTLE-BBB-999");
    fx.be.putU64(fx.csoVa + fx.oCsoBattle, newBattleStr);
    GameSnapshot sSwitch1 = r.poll();
    check(!sSwitch1.validForRead && sSwitch1.stale && !r.hasCachedRoots(),
          "in-place CSoGame reuse (changed _battleId) rejected on switch tick");
    check(sSwitch1.sceneEpoch > scenePreSwitch && sSwitch1.gold == -1, "match switch bumped sceneEpoch and suppressed gold");
    GameSnapshot sSwitch2 = r.poll();
    check(sSwitch2.validForRead && sSwitch2.battleId == "BATTLE-BBB-999" && sSwitch2.gold == 69,
          "next poll adopts new match baseline and publishes valid snapshot");
    check(sSwitch2.sceneEpoch == sSwitch1.sceneEpoch && sSwitch2.sceneEpoch > scenePreSwitch,
          "unified sceneEpoch rule: rediscovery after invalidation does not double-increment");

    // Transient _battleId read failure (null pointer) must NOT falsely trigger match change.
    const uint64_t savedBattlePtr = fx.be.get<uint64_t>(fx.csoVa + fx.oCsoBattle);
    fx.be.putU64(fx.csoVa + fx.oCsoBattle, 0);
    GameSnapshot sNullBattle = r.poll();
    check(sNullBattle.validForRead && hasWarning(sNullBattle, "matchKey change check skipped"),
          "temporarily missing _battleId string pointer warns instead of false match switch");
    fx.be.putU64(fx.csoVa + fx.oCsoBattle, savedBattlePtr);
    GameSnapshot sBattleBack = r.poll();
    check(sBattleBack.validForRead && sBattleBack.sceneEpoch == sSwitch2.sceneEpoch,
          "restored _battleId does not trigger spurious sceneEpoch bump");

    // turnState 13 (GAME_END) invalidates immediately; turnState 12 (Settlement) stays observed read-only.
    const uint64_t epBeforeEnd = r.sceneEpoch();
    fx.setTurnState(13);
    GameSnapshot sEnd = r.poll();
    check(sEnd.sceneEpoch > epBeforeEnd && !sEnd.inMatch && sEnd.stale && !sEnd.validForRead && !r.hasCachedRoots(),
          "turnState=13 GAME_END invalidates roots and returns stale inMatch=false");
    check(sEnd.phase == Phase::PostGame, "turnState=13 phase reported PostGame");

    fx.setTurnState(3);
    expectRecover("after GAME_END new match turnState=3");

    fx.setTurnState(12);
    GameSnapshot s12 = r.captureOnce(true);
    check(s12.validForRead && s12.inMatch && s12.phase == Phase::Settlement && r.hasCachedRoots(),
          "turnState=12 Settlement keeps roots and remains validForRead/inMatch");
    check(!s12.validForAuto, "turnState=12 never eligible for auto");
    fx.setTurnState(3);
}

void testProcessIdentityChange() {
    section("process StartTime/PID/CR3/processGone identity fail-closed and epoch bumps");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd);
    GameReader r(fx.rbe, fx.config());
    check(r.bindProcess(8888), "identity rig bind");
    GameSnapshot s0 = r.poll();
    check(s0.validForRead, "identity rig initial valid");

    const uint64_t pe0 = r.processEpoch(), se0 = r.sceneEpoch();
    const uint64_t newCr3 = 0xABCDEF000ULL;
    fx.be.identity_.cr3 = newCr3;
    GameSnapshot s1 = r.poll();
    check(!s1.validForRead && s1.stale && s1.gold == -1, "CR3 change fails closed on detection tick (no old gold)");
    check(s1.processEpoch > pe0 && s1.sceneEpoch > se0, "CR3 change increments both processEpoch and sceneEpoch");
    check(!r.hasCachedRoots(), "CR3 change clears cached roots");

    GameSnapshot s2 = r.poll(); // auto metadata rebind to new CR3 context
    check(s2.validForRead && s2.cr3 == newCr3, "subsequent poll rebinds metadata and recovers with new CR3");
    check(r.processEpoch() == s1.processEpoch, "metadata rebind does not double-bump processEpoch");

    // StartTime change
    const uint64_t peBeforeSt = r.processEpoch();
    fx.be.identity_.startTimeFileTime += 100000ULL;
    GameSnapshot sSt = r.poll();
    check(!sSt.validForRead && sSt.stale && sSt.processEpoch > peBeforeSt, "StartTime change fail-closed and bumps processEpoch");
    fx.be.identity_.startTimeFileTime -= 100000ULL; // restore StartTime
    // Note processEpoch bumped again on StartTime restore only via captureOnce mismatch or rebind path; poll must not crash.
    r.poll();

    fx.be.processGone = true;
    GameSnapshot sGone = r.poll();
    check(!sGone.validForRead && sGone.stale, "processGone poll returns fail-closed stale snapshot");
    fx.be.processGone = false;
    GameSnapshot sAlive = r.poll();
    check(sAlive.validForRead, "process reappears and poll recovers after processGone cleared");
}

void testUiConflictAndMissingDegraded() {
    section("UI gold conflict / missing / formatting, HeroRoot Index & MoneyText mismatch");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");
    MatchFixture fx(bp, rd);
    GameReaderConfig cfg = fx.config();
    cfg.enableAutoEligibility = true;
    cfg.requireUiGoldForAuto = true;
    GameReader r(fx.rbe, cfg);
    check(r.bindProcess(8888), "UI test bind");
    check(r.poll().validForAuto, "UI test warm auto=true");

    // Logic gold=69 stays valid, UI text becomes "68": conflict -> read-only degraded, validForRead stays true.
    fx.setTextStr(fx.textGoldObj, L"68");
    GameSnapshot sConf = r.poll();
    check(sConf.validForRead && !sConf.stale, "UI gold mismatch leaves logic snapshot validForRead=true");
    check(sConf.uiGoldAvailable && sConf.uiGoldValue == 68 && sConf.uiGoldText == "68" && !sConf.uiGoldMatches,
          "UI gold fields report parsed 68 and uiGoldMatches=false");
    check(!sConf.conflicts.empty() && hasConflict(sConf, "UI gold"), "UI gold mismatch recorded in conflicts");
    check(!sConf.validForAuto, "UI gold mismatch hard-blocks validForAuto even with enableAutoEligibility=true");

    // Numeric parser tolerance: spaces, commas, leading '+'.
    fx.setTextStr(fx.textGoldObj, L" 6,9 ");
    GameSnapshot sFmt1 = r.poll();
    check(sFmt1.uiGoldAvailable && sFmt1.uiGoldValue == 69 && sFmt1.uiGoldMatches,
          "formatted UI gold ' 6,9 ' parsed to 69 and uiGoldMatches=true");
    check(sFmt1.validForAuto, "formatted UI gold matching restores validForAuto=true");
    fx.setTextStr(fx.textGoldObj, L"+69");
    check(r.poll().uiGoldValue == 69, "leading '+' in UI gold accepted");

    // Non-numeric UI text: unavailable (warning only, NOT conflict), auto blocked by requireUiGoldForAuto.
    fx.setTextStr(fx.textGoldObj, L"N/A");
    GameSnapshot sNA = r.poll();
    check(!sNA.uiGoldAvailable && sNA.uiGoldValue == -1 && !sNA.uiGoldMatches, "non-numeric UI gold marked unavailable");
    check(sNA.validForRead && !hasConflict(sNA, "UI gold"), "non-numeric UI gold is warning-only for validForRead/conflicts");
    check(!sNA.validForAuto, "requireUiGoldForAuto=true blocks auto on unavailable UI gold");

    // With requireUiGoldForAuto=false, missing UI gold does not block auto (when UI slots still consistent).
    GameReaderConfig optCfg = fx.config();
    optCfg.enableAutoEligibility = true;
    optCfg.requireUiGoldForAuto = false;
    GameReader rOpt(fx.rbe, optCfg);
    check(rOpt.bindProcess(8888), "UI optional reader bind");
    GameSnapshot sOpt = rOpt.poll();
    check(sOpt.validForRead && !sOpt.uiGoldAvailable && sOpt.validForAuto,
          "requireUiGoldForAuto=false allows auto with missing UI gold");

    // Null m_Text string pointer -> uiGoldAvailable false, logic validForRead unaffected.
    fx.setTextStr(fx.textGoldObj, L"69");
    fx.be.putU64(fx.textGoldObj + fx.offTextMText, 0);
    GameSnapshot sNullText = r.poll();
    check(!sNullText.uiGoldAvailable && sNullText.validForRead, "null m_Text string pointer degrades UI plane only");

    // Restore UI gold, then corrupt HeroRoot Index on slot iPos==2
    fx.setTextStr(fx.textGoldObj, L"69");
    fx.be.putI32(fx.hrByPos[2] + fx.offHrIdx, 4); // Index=4 for slot with iPos==2
    GameSnapshot sIdx = r.poll();
    check(sIdx.validForRead && sIdx.uiShopSlotsChecked == 5 && sIdx.uiShopSlotsMatched == 4,
          "HeroRoot Index mismatch reduces uiShopSlotsMatched to 4 of 5 checked");
    check(!sIdx.validForAuto && hasWarning(sIdx, "Index mismatch"), "HeroRoot Index mismatch blocks auto and warns");
    fx.be.putI32(fx.hrByPos[2] + fx.offHrIdx, 2);

    // HeroRoot MoneyText price mismatch
    fx.setTextStr(fx.textMoneyByPos[1], L"99");
    GameSnapshot sPrice = r.poll();
    check(sPrice.validForRead && !sPrice.validForAuto && hasWarning(sPrice, "MoneyText value differs"),
          "HeroRoot MoneyText price mismatch warns and blocks auto");
    bool slot1Flags = false;
    for (const auto& sl : sPrice.shop) if (sl.iPos == 1 && !sl.uiMoneyMatches && sl.uiSlotMatched) slot1Flags = true;
    check(slot1Flags, "price-mismatched slot has uiMoneyMatches=false and uiSlotMatched still reflects linkage");
}

void testCooldownAndIoBudget() {
    section("rootRediscoverCooldown zero-IO behavior and steady-state IO byte/call/item budgets");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");

    // Explicit invalidateMatchRoots semantics + cooldown blocks rediscovery in poll with zero memory IO.
    {
        MatchFixture fx(bp, rd);
        GameReaderConfig cfg = fx.config();
        cfg.rootRediscoverCooldownMs = 60000;
        GameReader r(fx.rbe, cfg);
        check(r.bindProcess(8888), "cooldown rig bind");
        check(r.discoverRoots(false) && r.hasCachedRoots(), "initial discoverRoots caches roots");
        check(r.poll().validForRead, "initial poll valid");
        const uint64_t ep0 = r.sceneEpoch();
        r.invalidateMatchRoots("manual cooldown test");
        check(r.sceneEpoch() == ep0 + 1 && !r.hasCachedRoots(), "invalidateMatchRoots increments sceneEpoch by 1 and clears roots");

        const BackendIoStats io0 = fx.be.ioStats();
        GameSnapshot sCd = r.poll(); // should NOT run BFS inside cooldown window
        const BackendIoStats io1 = fx.be.ioStats();
        check(sCd.stale && !sCd.validForRead, "poll during rediscovery cooldown returns stale fail-closed");
        check(io1.bytesRequested == io0.bytesRequested, "poll blocked by rediscovery cooldown performs zero memory bytes IO");

        check(r.discoverRoots(true) && r.hasCachedRoots(), "discoverRoots(true) force bypasses cooldown and restores roots");
        check(r.poll().validForRead, "after forced rediscovery poll valid again");
    }

    // Steady non-pool/non-players refresh IO budget on prewarmed roots & caches.
    {
        MatchFixture fx(bp, rd);
        GameReaderConfig cfg = fx.config();
        cfg.stabilizeGapMs = 2; // real double-read in steady tick
        GameReader r(fx.rbe, cfg);
        check(r.bindProcess(8888), "IO budget rig bind");
        GameSnapshot warm1 = r.captureOnce(true);
        GameSnapshot warm2 = r.captureOnce(true);
        check(warm1.validForRead && warm2.validForRead, "two warm captureOnce calls valid");

        uint64_t oppLastSeen0 = 0;
        for (const auto& p : warm2.players) if (!p.isLocal && p.chairId == 0) oppLastSeen0 = p.lastSeenBoardMs;
        check(oppLastSeen0 > 0, "opponent board observed timestamp present in warm snapshot");

        fx.setLocalGold(73); // local economy changes before steady non-refresh tick

        GameSnapshot prevNonPool = r.captureOnce(false); // first non-pool tick of the pair
        check(prevNonPool.validForRead && prevNonPool.gold == 73, "first non-pool captureOnce(false) valid before measured tick");

        fx.rbe.resetWindow();
        fx.rbe.recording = true;
        const BackendIoStats io0 = fx.be.ioStats();
        GameSnapshot s = r.captureOnce(false); // second consecutive captureOnce(false) measured
        const BackendIoStats io1 = fx.be.ioStats();
        fx.rbe.recording = false;

        size_t maxItem = 0;
        for (size_t sz : fx.rbe.itemSizes) maxItem = std::max(maxItem, sz);
        const uint64_t calls = s.tickReadCalls + s.tickScatterCalls;

        std::printf("[INFO] steady captureOnce(false): tickBytesRequested=%llu tickReadCalls=%llu "
                    "tickScatterCalls=%llu maxItemBytes=%zu durationMs=%llu\n",
                    static_cast<unsigned long long>(s.tickBytesRequested),
                    static_cast<unsigned long long>(s.tickReadCalls),
                    static_cast<unsigned long long>(s.tickScatterCalls),
                    maxItem, static_cast<unsigned long long>(s.captureDurationMs));

        check(s.validForRead && s.gold == 73 && s.goldMirror == 73, "steady tick keeps local economy fresh (gold 73)");
        check(s.tickBytesRequested == (io1.bytesRequested - io0.bytesRequested) &&
              s.tickScatterCalls == (io1.scatterCalls - io0.scatterCalls) &&
              s.tickReadCalls == (io1.readCalls - io0.readCalls), "snapshot IO stat deltas equal backend ioStats deltas");
        check(s.tickBytesRequested <= 32768, "steady double-read snapshot bytes <= 32KB budget");
        check(calls <= 40, "steady double-read read+scatter call count <= 40");
        check(!fx.rbe.itemSizes.empty() && maxItem <= 8192, "every individual read/scatter item <= 8KB (small blocks only)");
        check(s.lastPoolReadAtMs == warm2.lastPoolReadAtMs && !s.poolNodes.empty(),
              "non-refresh tick reuses pool cache and preserves lastPoolReadAtMs");
        uint64_t oppLastSeenNow = 0;
        for (const auto& p : s.players) if (!p.isLocal && p.chairId == 0) oppLastSeenNow = p.lastSeenBoardMs;
        check(oppLastSeenNow == oppLastSeen0, "opponent lastSeenBoardMs preserved on non-refresh tick (D12 cadence)");
        check(!s.stale && s.isFresh(jcc::drv::steadyNowMs()), "steady published snapshot fresh and !stale");
    }
}

void testLayoutDriftAndPoolDegradation() {
    section("layout baseline FieldInfo drift fail-closed and pool refresh degradation levels");
    const std::string bp = repoPath("data/sets/S20/19.19.3/layout_baseline.json");
    const std::string rd = repoPath("data/sets/S20/19.19.3");

    // ADR-008 baseline FieldInfo drift: live FieldInfo offset != baseline expected offset -> bindProcess false.
    {
        MatchFixture fx(bp, rd);
        const uint64_t rowVa = fx.cSg.fieldRowVa.at("_vecBuyHero");
        const int32_t origOff = fx.be.get<int32_t>(rowVa + 0x18);
        check(origOff == fx.oCsoVecBuy, "fixture _vecBuyHero FieldInfo row offset matches baseline");

        fx.be.putI32(rowVa + 0x18, origOff + 1);
        GameReader r(fx.rbe, fx.config());
        check(!r.bindProcess(8888) && !r.isBound(), "FieldInfo offset drift rejected at bindProcess (fail-closed)");
        check(!r.lastError().empty(), "layout drift failure populates lastError");
        GameSnapshot sd = r.poll();
        check(!sd.validForRead && !sd.layoutVerified && sd.stale, "poll after failed drift bind is stale and layoutVerified=false");

        // enforceVerifiedFieldOffsets=false skips numeric baseline gate (live FieldInfo still used).
        GameReaderConfig noEnf = fx.config();
        noEnf.layout.enforceVerifiedFieldOffsets = false;
        GameReader rNoEnf(fx.rbe, noEnf);
        check(rNoEnf.bindProcess(8888), "enforceVerifiedFieldOffsets=false allows bindProcess on drifted offset");

        // Restore exact baseline offset -> bind succeeds and snapshot valid again.
        fx.be.putI32(rowVa + 0x18, origOff);
        GameReader rFixed(fx.rbe, fx.config());
        check(rFixed.bindProcess(8888), "restored baseline FieldInfo offset binds successfully");
        check(rFixed.poll().validForRead && rFixed.poll().layoutVerified, "restored layout snapshot layoutVerified=true");
    }

    // Pool refresh failure with existing scene cache: degraded pool mirror, validForRead stays true, auto false.
    {
        MatchFixture fx(bp, rd);
        GameReaderConfig cfg = fx.config();
        cfg.enableAutoEligibility = true;
        GameReader r(fx.rbe, cfg);
        check(r.bindProcess(8888), "pool degradation rig bind");
        GameSnapshot s0 = r.captureOnce(true);
        check(s0.validForRead && s0.validForAuto && !s0.poolNodes.empty(), "warm pool snapshot valid & auto");

        fx.be.addFailRange(fx.mqhkMap, fx.mqhkMap + 0x60); // outer quality map header unreadable
        GameSnapshot s1 = r.captureOnce(true);
        check(s1.validForRead && s1.gold == 69, "pool refresh failure does NOT hard-fail main validForRead plane");
        check(!s1.poolNodes.empty() && s1.lastPoolReadAtMs == s0.lastPoolReadAtMs,
              "failed pool refresh falls back to cached pool with preserved older lastPoolReadAtMs");
        check(hasWarning(s1, "pool refresh failed; showing cached pool snapshot"), "cached pool fallback warning emitted");
        check(!s1.validForAuto, "failed pool refresh sets validForAuto=false");

        fx.be.clearFailRanges();
        GameSnapshot s2 = r.captureOnce(true);
        check(s2.validForRead && s2.validForAuto, "pool refresh recovers after fault range removed");
    }

    // Pool failure with no cache: poolNodes empty but validForRead main plane still true.
    {
        MatchFixture fx(bp, rd);
        fx.be.addFailRange(fx.mqhkMap, fx.mqhkMap + 0x60);
        GameReader r(fx.rbe, fx.config());
        check(r.bindProcess(8888), "cold pool failure bind ok");
        GameSnapshot s = r.captureOnce(true);
        fx.be.clearFailRanges();
        check(s.validForRead && s.poolNodes.empty() && s.lastPoolReadAtMs == 0 && !s.validForAuto,
              "cold pool failure leaves poolNodes empty, lastPoolReadAtMs=0, validForRead=true, auto=false");
    }

    // iLeftCount vs pool m_iCount mirror discrepancy -> poolNodeCount uses pool m_iCount and warns.
    {
        MatchFixture fx(bp, rd);
        GameReader r(fx.rbe, fx.config());
        check(r.bindProcess(8888), "mirror diff rig bind");
        check(r.captureOnce(true).validForRead, "mirror diff warm ok");
        const int64_t conf0 = fx.shopConfs[0];
        const uint64_t bh0 = fx.bhByPos[0];
        fx.be.putI32(bh0 + fx.oBhLeft, fx.shopLeft[0] - 1);
        GameSnapshot s = r.captureOnce(true);
        bool okSlot = false;
        for (const auto& sl : s.shop) {
            if (sl.definitionId == conf0) {
                okSlot = (sl.poolNodeCountKnown && sl.poolNodeCount == fx.poolCountByConf[conf0] &&
                          sl.leftCount == fx.shopLeft[0] - 1);
            }
        }
        check(okSlot && s.validForRead && hasWarning(s, "differs from pool m_iCount"),
              "poolNodeCount reflects m_iCount while _iLeftCount mirror lag warns without failing read");
    }
}

GameSnapshot makeRichSnapshot() {
    GameSnapshot s;
    s.localSeq = 0x123456789ABCDEF0ULL;
    s.processEpoch = 7;
    s.sceneEpoch = 99;
    s.shopRevision = 1234567890123ULL;
    s.semanticHash = 0xFFFFFFFFFFFFFFFFULL;
    s.capturedAtMs = 9876543210ULL;
    s.captureDurationMs = 37;
    s.ttlMs = 777;

    s.stale = false;
    s.staleReason = "";
    s.inMatch = true;
    s.validForRead = true;
    s.validForAuto = true;
    s.layoutVerified = true;

    s.conflicts = {"UI gold text (\"68\") disagrees with decrypted logic gold (69)", "冲突样本A"};
    s.warnings = {"warn-alpha", "警告：布局基线未加载", "warn-alpha"};

    s.pid = 8888;
    s.cr3 = 0x2ED5B3000ULL;
    s.gaBase = 0x7FF900000000ULL;
    s.processStartTime = 0x01DC000000000001ULL;

    s.csoAddr = 0x44D3616150ULL;
    s.playerMgrAddr = 0x44D3622330ULL;
    s.localPlayerAddr = 0x44D3700110ULL;
    s.heroPoolAddr = 0x44D38FAAB0ULL;
    s.csoClassName = "SegmentCSogame";
    s.mySeatId = 6;
    s.turnState = 3;
    s.phase = Phase::Planning;

    s.roomId = "ROOM-99";
    s.battleId = "BATTLE-XYZ-001";
    s.sceneId = 101;
    s.gameStartTime = 1700000123;
    s.matchKey = "ROOM-99|BATTLE-XYZ-001|6";

    s.gold = 69;
    s.level = 4;
    s.exp = 18;
    s.hp = 71;
    s.goldMirror = 69;
    s.expMirror = 18;
    s.lifeMirror = 71;
    s.levelMirror = 4;
    s.cryptoRemaindersOk = true;
    s.goldMirrorMatch = true;
    s.expMirrorMatch = true;
    s.lifeMirrorMatch = true;
    s.cryptoM = 37u;
    s.cryptoX = 0xF1234567u;
    s.refreshCost = 2;
    s.shopLocked = true;
    s.shopLockKnown = true;
    s.unitCap = -1;
    s.benchCapacity = 9;

    s.uiGoldAvailable = true;
    s.uiGoldText = " 6,9 ";
    s.uiGoldValue = 69;
    s.uiGoldMatches = true;
    s.coinViewAddr = 0x44D3AA0100ULL;
    s.goldTextAddr = 0x44D3AA0200ULL;

    const std::string taric = std::string("\xE5\xA1\x94\xE9\x87\x8C\xE5\x85\x8B");     // 塔里克
    const std::string yuumi = std::string("\xE6\x82\xA0\xE7\xB1\xB3");               // 悠米
    for (int i = 0; i < 3; ++i) {
        ShopSlot sl;
        sl.index = i + 7;
        sl.iPos = i;
        sl.occupied = true;
        sl.sold = (i == 2);
        sl.lockFlag = (i == 1);
        sl.lockKnown = true;
        sl.shopLocked = true;
        sl.shopLockedKnown = true;
        sl.definitionId = 11560 + i;
        sl.poolKey = 11560 + i;
        sl.name = (i % 2 == 0) ? taric : yuumi;
        sl.star = i + 1;
        sl.costTier = i + 1;
        sl.cost = i + 1;
        sl.leftCount = 25 - i;
        sl.entityId = 9000 + i;
        sl.bhAddr = 0x44D0000000ULL + static_cast<uint64_t>(i) * 0x40ULL;
        sl.poolPriceMatch = true;
        sl.poolPriceMatchKnown = true;
        sl.poolNodeCount = 24 - i;
        sl.poolNodeCountKnown = true;
        sl.offerToken = 0x123456789ABCDEF0ULL + static_cast<uint64_t>(i) * 1000003ULL;
        sl.uiHeroRootAddr = 0x44D5000000ULL + static_cast<uint64_t>(i) * 0x100ULL;
        sl.uiSlotMatched = true;
        sl.uiMoneyTextObj = 0x44D5100000ULL + static_cast<uint64_t>(i) * 0x80ULL;
        sl.uiMoneyText = std::to_string(i + 1);
        sl.uiMoneyValue = i + 1;
        sl.uiMoneyMatches = true;
        sl.uiNameText = (i % 2 == 0) ? taric : yuumi;
        s.shop.push_back(sl);
    }
    s.shopListSize = 3;
    s.uiProxyAddrs = {0x44D7000000ULL, 0x44D7001000ULL};
    s.uiProxiesMatched = 1;
    s.buyHeroViewAddr = 0x44D8000000ULL;
    s.uiShopSlotsChecked = 3;
    s.uiShopSlotsMatched = 2;

    for (int i = 0; i < 2; ++i) {
        PoolNodeInfo n;
        n.mapKey = static_cast<int32_t>(11560 + i);
        n.confID = static_cast<int32_t>(11560 + i);
        n.quality = i + 1;
        n.weight = 100;
        n.count = 27 - i;
        n.initCount = 30;
        n.poolKey = 11560 + i;
        s.poolNodes.push_back(n);
    }
    s.levelWeightsPercent[1] = {100, 0, 0, 0, 0};
    s.levelWeightsPercent[4] = {55, 30, 15, 0, 0};
    s.levelWeightsPercent[10] = {5, 10, 20, 40, 25};
    s.localLevelWeightsPercent = {55, 30, 15, 0, 0};
    PoolQualitySummary q1;
    q1.kinds = 10;
    q1.sumCount = 270;
    q1.sumInit = 300;
    s.poolSummaryByQuality[1] = q1;
    PoolQualitySummary q4;
    q4.kinds = 12;
    q4.sumCount = 120;
    q4.sumInit = 120;
    s.poolSummaryByQuality[4] = q4;
    s.lastPoolReadAtMs = 9876543200ULL;

    PlayerState p1;
    p1.chairId = 6;
    p1.playerId = 1006;
    p1.objectAddr = 0x44D3700110ULL;
    p1.alive = true;
    p1.aliveKnown = true;
    p1.isLocal = true;
    p1.isMirror = false;
    p1.hp = 71;
    p1.level = 4;
    p1.exp = 18;
    p1.gold = 69;
    p1.cryptoValidated = true;
    p1.boardObserved = true;
    p1.benchObserved = true;
    p1.lastSeenBoardMs = 9876543210ULL;
    p1.lastSeenBenchMs = 9876543211ULL;
    p1.eliminatedAtMs = 0;
    p1.benchCapacity = 9;
    s.players.push_back(p1);

    PlayerState p2;
    p2.chairId = 1;
    p2.playerId = 1001;
    p2.objectAddr = 0x44D3700220ULL;
    p2.alive = true;
    p2.aliveKnown = false;
    p2.isLocal = false;
    p2.hp = std::nullopt;
    p2.level = std::nullopt;
    p2.exp = std::nullopt;
    p2.gold = std::nullopt;
    p2.cryptoValidated = false;
    p2.benchCapacity = 9;
    s.players.push_back(p2);

    const UnitOccupancyKind kinds[] = {UnitOccupancyKind::PoolChampion, UnitOccupancyKind::Summon,
                                       UnitOccupancyKind::Clone, UnitOccupancyKind::Unknown};
    for (int i = 0; i < 4; ++i) {
        UnitInstance u;
        u.instanceUid = 0xF000000000000001ULL + static_cast<uint64_t>(i);
        u.objectAddr = 0x44D9000000ULL + static_cast<uint64_t>(i) * 0x40ULL;
        u.entityId = 8000 + i;
        u.definitionId = (i == 0) ? 21550 : (11550 + i);
        u.poolKey = (i == 0) ? 11550 : (11550 + i);
        u.star = (i == 0) ? 2 : 1;
        u.costTier = i + 1;
        u.name = (i % 2 == 0) ? taric : yuumi;
        u.kind = kinds[i];
        u.poolEligible = (i == 0);
        u.lockedForMerge = (i == 2);
        u.isMirror = false;
        u.ownerChairId = 6;
        u.onBench = (i == 3);
        u.row = -1;
        u.col = -1;
        u.pos = i * 3;
        s.units.push_back(u);
    }
    s.units[3].isMirror = true; // also exercise non-false mirror flag round-trip

    s.mVecPlayerCount = 2;
    s.mirrorPlayerCount = 1;
    s.tickReadCalls = 3;
    s.tickScatterCalls = 21;
    s.tickBytesRequested = 12345;
    return s;
}

bool roundTripEqual(const GameSnapshot& in, std::string* errOut = nullptr) {
    const std::string txt = jcc::game::snapshotToJson(in, 2);
    GameSnapshot out;
    std::string err;
    const bool ok = jcc::game::gameSnapshotFromJsonText(txt, out, &err);
    if (errOut) *errOut = err;
    return ok && err.empty() && jcc::game::snapshotToJson(out, -1) == jcc::game::snapshotToJson(in, -1);
}

void testSnapshotJsonRoundTrip() {
    section("snapshot_json lossless idempotent round-trip, big ints, UTF-8, enums and atomic failures");
    GameSnapshot orig = makeRichSnapshot();
    std::string err;

    check(roundTripEqual(orig, &err), "rich snapshot round-trip dump identical (indent=2 -> parse -> indent=-1 dump)");
    GameSnapshot back;
    const std::string pretty = jcc::game::snapshotToJson(orig, 2);
    check(jcc::game::gameSnapshotFromJsonText(pretty, back, &err) && err.empty(), "gameSnapshotFromJsonText(pretty) ok, error cleared");
    if (back.shop.size() < 3 || back.units.size() < 4 || back.players.size() < 2) {
        check(false, "round-trip populated shop/units/players vectors");
        return;
    }
    check(back.localSeq == orig.localSeq && back.semanticHash == orig.semanticHash, "64-bit uint64 localSeq/semanticHash exact");
    check(back.shop[0].offerToken == 0x123456789ABCDEF0ULL, "offerToken >2^53 exact without double rounding");
    check(back.units[0].instanceUid == 0xF000000000000001ULL, "unit instanceUid >2^53 exact");
    check(back.csoAddr == 0x44D3616150ULL && back.coinViewAddr == orig.coinViewAddr, "64-bit addresses exact");
    check(back.cryptoX == 0xF1234567u && back.cryptoM == 37u, "uint32 cryptoX with high bit set exact");
    check(back.shop[0].name == orig.shop[0].name && back.shop[0].uiNameText == orig.shop[0].uiNameText,
          "Chinese UTF-8 name/uiNameText exact equality");
    check(back.shop[1].name == orig.shop[1].name, "second Chinese name exact equality");
    check(back.conflicts == orig.conflicts && back.warnings == orig.warnings, "conflicts/warnings arrays (incl duplicates) preserved");
    check(back.shop.size() == 3 && back.units.size() == 4 && back.players.size() == 2 && back.poolNodes.size() == 2,
          "all vector lengths preserved");
    for (size_t i = 0; i < orig.shop.size(); ++i) {
        const ShopSlot& a = orig.shop[i];
        const ShopSlot& b = back.shop[i];
        check(a.index == b.index && a.iPos == b.iPos && a.occupied == b.occupied && a.sold == b.sold &&
              a.lockFlag == b.lockFlag && a.lockKnown == b.lockKnown && a.shopLocked == b.shopLocked &&
              a.shopLockedKnown == b.shopLockedKnown && a.definitionId == b.definitionId && a.poolKey == b.poolKey &&
              a.star == b.star && a.costTier == b.costTier && a.cost == b.cost && a.leftCount == b.leftCount &&
              a.entityId == b.entityId && a.bhAddr == b.bhAddr && a.poolPriceMatch == b.poolPriceMatch &&
              a.poolPriceMatchKnown == b.poolPriceMatchKnown && a.poolNodeCount == b.poolNodeCount &&
              a.poolNodeCountKnown == b.poolNodeCountKnown && a.offerToken == b.offerToken &&
              a.uiHeroRootAddr == b.uiHeroRootAddr && a.uiSlotMatched == b.uiSlotMatched &&
              a.uiMoneyTextObj == b.uiMoneyTextObj && a.uiMoneyText == b.uiMoneyText &&
              a.uiMoneyValue == b.uiMoneyValue && a.uiMoneyMatches == b.uiMoneyMatches &&
              a.uiNameText == b.uiNameText && a.name == b.name,
              "every ShopSlot field equal on element " + std::to_string(i));
    }
    check(back.levelWeightsPercent == orig.levelWeightsPercent, "levelWeightsPercent map of arrays exact");
    check(back.localLevelWeightsPercent == orig.localLevelWeightsPercent, "localLevelWeightsPercent exact");
    check(back.poolSummaryByQuality.size() == 2 && back.poolSummaryByQuality.count(4) > 0 &&
          back.poolSummaryByQuality.at(4).sumCount == orig.poolSummaryByQuality.at(4).sumCount &&
          back.poolSummaryByQuality.at(4).kinds == 12, "poolSummaryByQuality fields exact");
    check(back.players[0].hp.value_or(-1) == 71 && back.players[0].benchCapacity == 9 &&
          !back.players[1].hp.has_value() && !back.players[1].gold.has_value() && !back.players[1].exp.has_value(),
          "PlayerState optional economy fields preserve value vs nullopt");
    check(back.refreshCost.has_value() && *back.refreshCost == 2, "refreshCost optional int preserved");

    GameSnapshot origNoOpt = orig;
    origNoOpt.refreshCost = std::nullopt;
    origNoOpt.levelMirror = -1;
    check(roundTripEqual(origNoOpt), "nullopt refreshCost round-trips as JSON null");

    // Flag combinations: stale/validForRead/validForAuto combos must round-trip verbatim.
    {
        GameSnapshot staleCombo = orig;
        staleCombo.stale = true;
        staleCombo.validForRead = false;
        staleCombo.validForAuto = false;
        staleCombo.staleReason = "fail-closed reason with unicode 中文";
        check(roundTripEqual(staleCombo), "stale/invalid flag combination round-trips verbatim");

        GameSnapshot degradedCombo = orig;
        degradedCombo.stale = false;
        degradedCombo.validForRead = true;
        degradedCombo.validForAuto = false;
        check(roundTripEqual(degradedCombo), "validForRead=true validForAuto=false combo round-trips verbatim");
    }

    // All Phase enum values serialize as names and round-trip identically; parser also accepts integers.
    const std::array<Phase, 10> allPhases = {
        Phase::Loading, Phase::Planning, Phase::Combat, Phase::Carousel, Phase::PvE,
        Phase::AugmentSelect, Phase::Transition, Phase::Settlement, Phase::PostGame, Phase::Unknown};
    for (Phase ph : allPhases) {
        GameSnapshot s = orig;
        s.phase = ph;
        check(roundTripEqual(s), "Phase enum round-trip");
    }

    // All UnitOccupancyKind values round-trip and string/integer encodings accepted.
    const std::array<UnitOccupancyKind, 6> allKinds = {
        UnitOccupancyKind::PoolChampion, UnitOccupancyKind::ShopOffer, UnitOccupancyKind::Summon,
        UnitOccupancyKind::Clone, UnitOccupancyKind::Mirror, UnitOccupancyKind::Unknown};
    for (UnitOccupancyKind k : allKinds) {
        GameSnapshot s = orig;
        s.units[0].kind = k;
        check(roundTripEqual(s), "UnitOccupancyKind round-trip");
    }

    // Integer-encoded enum input tolerance + phaseCode fallback when phase key absent.
    {
        auto v = Value::parse(pretty);
        check(v.has_value(), "pretty JSON parses to Value");
        Value obj = *v;
        obj.set("phase", Value::num(1));
        obj.members().at("units").items().at(0).set("kind", Value::num(2));
        GameSnapshot eb;
        check(jcc::game::gameSnapshotFromJson(obj, eb, &err) && err.empty(), "numeric enum JSON parse succeeds");
        check(eb.phase == Phase::Planning && eb.units[0].kind == UnitOccupancyKind::Summon, "numeric phase/kind codes mapped correctly");

        Value obj2 = *v;
        obj2.members().erase("phase");
        GameSnapshot eb2;
        check(jcc::game::gameSnapshotFromJson(obj2, eb2, &err) && eb2.phase == orig.phase, "phaseCode fallback used when phase missing");

        // indent=0 also round-trips identically
        GameSnapshot eb0;
        check(jcc::game::gameSnapshotFromJsonText(jcc::game::snapshotToJson(orig, 0), eb0, &err) &&
              jcc::game::snapshotToJson(eb0, -1) == jcc::game::snapshotToJson(orig, -1), "indent=0 JSON round-trip equal");
    }

    // Failure atomicity: on ANY failure `out` and `*error` contract respected, existing out untouched.
    const std::string origDump = jcc::game::snapshotToJson(orig, -1);
    auto expectFailUnchanged = [&](const Value& v, const std::string& label) {
        GameSnapshot guard = orig;
        std::string e;
        const bool ok = jcc::game::gameSnapshotFromJson(v, guard, &e);
        check(!ok && !e.empty() && jcc::game::snapshotToJson(guard, -1) == origDump,
              label + " rejected with error and out left unmodified");
    };

    expectFailUnchanged(Value::num(123), "non-object number root");
    expectFailUnchanged(Value::array(), "array root");
    Value badSchema = Value::object();
    badSchema.set("schema", Value::num(2));
    expectFailUnchanged(badSchema, "unsupported schema=2");

    auto fromTextOrFail = [](const std::string& txt) {
        auto v = Value::parse(txt);
        return v.has_value() ? *v : Value();
    };
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"shop\":123}"), "shop non-array");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"shop\":[7]}"), "shop non-object element");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"units\":\"bad\"}"), "units non-array");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"players\":[1]}"), "players non-object element");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"poolNodes\":[false]}"), "poolNodes non-object element");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"levelWeightsPercent\":[]}"), "levelWeightsPercent non-object");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"levelWeightsPercent\":{\"4\":123}}"), "levelWeightsPercent row non-array");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"poolSummaryByQuality\":{\"1\":5}}"), "poolSummary entry non-object");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"localLevelWeightsPercent\":{}}"), "localLevelWeightsPercent non-array");
    expectFailUnchanged(fromTextOrFail("{\"schema\":1,\"warnings\":\"oops\"}"), "warnings non-array");

    {
        GameSnapshot guard = orig;
        std::string e;
        check(!jcc::game::gameSnapshotFromJsonText("{ broken json ", guard, &e) && !e.empty() &&
              jcc::game::snapshotToJson(guard, -1) == origDump, "malformed JSON text fails without touching out");
    }

    // Missing fields default cleanly (forward/backward compatible).
    GameSnapshot defSnap;
    check(jcc::game::gameSnapshotFromJsonText("{\"schema\":1,\"gold\":55,\"sceneEpoch\":42}", defSnap, &err) &&
          defSnap.gold == 55 && defSnap.sceneEpoch == 42 && defSnap.turnState == -999 && defSnap.shop.empty(),
          "partial JSON object applies present fields and keeps defaults for missing fields");
}

} // namespace

int main() {
    testBindLifecycleAndBaseline();
    testRootDiscoveryModes();
    testFastStaticRootChains();
    testHappySnapshotAndAutoGates();
    testDoubleReadStabilityAndTurnStateRace();
    testCryptoFailClosed();
    testDynamicKeysAndKeyObjRotation();
    testMirrorSeatAndRootInvalidation();
    testProcessIdentityChange();
    testUiConflictAndMissingDegraded();
    testCooldownAndIoBudget();
    testLayoutDriftAndPoolDegradation();
    testSnapshotJsonRoundTrip();

    std::printf("summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
