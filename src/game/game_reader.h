// C++ formal read-only match binding (ports live_snapshot_once.py + probe_prep_verify.py verified logic).
//   - cached class table / FieldInfo, closed generic FieldInfo resolved from instance klass
//   - m_vecPlayer main table (m_mirroPlayer isolated/excluded), local player via _mySeatId + i8ChairId match
//   - external crypto formula plain = trunc((enc ^ X) / M) - 1 with dynamic per-match M/X,
//     remainder==0 for level/exp/life/money AND money==m_iFakeMoney (fail-closed)
//   - cached root chains: steady state reads only small blocks along cached roots at low frequency
//   - sceneEpoch invalidation on match end / root loss / CSoGame reuse (matchKey change or back-pointer loss)
//   - double-read stability compares ONLY shop semantic content + gold + level (+root pointers),
//     NEVER mixes turnState into stability signature (known false-positive pitfall)
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "counter/id_catalog.h"
#include "drv/read_backend.h"
#include "game/snapshot_types.h"
#include "il2cpp/il2cpp_runtime.h"

namespace jcc::game {

struct LayoutOffsetsConfig {
    // Crypto key slot RVA terms (added by compiler at compile time when defaults used):
    uint64_t decryptKeySlotRva = 0x2425CB4ULL + 0x88F48F4ULL; // 0xAD1A5A8
    uint64_t decryptFnRva = 0x2425C70ULL;  // reference only (never called)
    uint64_t encryptFnRva = 0x2425ED0ULL;  // reference only (never called)
    // Verified live FieldInfo offsets keyed by logical group ("CSoGame", "CPlayer", ...) -> field name -> offset.
    // Populated from layout_baseline.json (derived from live_offsets_verified.json). Only these are strictly
    // enforced when enforceVerifiedFieldOffsets=true; other offsets come from live FieldInfo by field name.
    std::map<std::string, std::map<std::string, int64_t>> verifiedLiveFieldOffsets;
    bool enforceVerifiedFieldOffsets = true;
};

struct GameReaderConfig {
    std::string layoutBaselinePath = "data/sets/S20/19.19.3/layout_baseline.json"; // empty -> built-in defaults + live FieldInfo
    std::string rulesetDir = "data/sets/S20/19.19.3";                              // empty -> skip file load (use setCatalog)
    uint64_t pollIntervalMs = 200;         // recommended 100-300ms steady cadence (caller paces loop)
    uint64_t poolRefreshMs = 1000;         // pool tree refresh cadence; forced on shop change / scene change / turnState->3
    uint64_t stabilizeGapMs = 40;          // double-read gap (30-100ms recommended; 0 disables double-read for special tests)
    int maxStabilizeRetries = 2;           // extra attempts beyond first pair
    uint64_t maxSnapshotBudgetMs = 80;     // over-budget -> validForRead may still hold, validForAuto=false
    uint64_t snapshotTtlMs = 500;
    uint64_t rootRediscoverCooldownMs = 2000; // min delay between full BFS rediscoveries after root invalidation
    uint64_t rootDiscoveryTimeBudgetMs = 45000;
    uint32_t rootDiscoveryMaxObjects = 300000;
    bool enableUiCrossCheck = true;        // CoinInfoView gold Il2CppString + HeroShopSlotItemProxy slot/lock check
    bool requireUiGoldForAuto = true;      // UI gold missing or mismatched -> validForAuto=false (validForRead unaffected when mirror ok)
    bool enableAutoEligibility = false;    // default Advise/Observe mode: hard false unless explicitly enabled
    bool enableInMatchAutoFlag = false;    // reserved alias not used (kept for config stability)
    LayoutOffsetsConfig layout;
};

class GameReader : public ISnapshotSource {
public:
    explicit GameReader(drv::IReadBackend& backend, GameReaderConfig config = {});
    ~GameReader() override;
    GameReader(const GameReader&) = delete;
    GameReader& operator=(const GameReader&) = delete;

    // ISnapshotSource:
    bool bindProcess(uint32_t pid, uint64_t expectedStartTime = 0) override;
    void unbind() override;
    bool isBound() const override;
    uint32_t pid() const override;
    GameSnapshot poll() override;
    uint64_t sceneEpoch() const override;
    uint64_t processEpoch() const override;
    const std::string& lastError() const override;

    // Bind helpers / diagnostics
    bool attachAndValidate(uint32_t pid, uint64_t expectedStartTime = 0) { return bindProcess(pid, expectedStartTime); }
    const drv::ProcessIdentity& processIdentity() const;

    // Load verified FieldInfo baseline (expected offsets, decrypt slot RVA) explicitly. Called automatically
    // in bindProcess when config.layoutBaselinePath non-empty and file exists. Returns true when loaded or
    // path empty; returns false (and sets lastError) when non-empty path exists/fails? Contract:
    // - path empty: return true, keep defaults;
    // - file readable & schema valid: return true;
    // - path non-empty but missing/unreadable/invalid: return false (bindProcess still proceeds with live FieldInfo
    //   and records warning, layoutVerified reflects live FieldInfo presence). Exposed for explicit tests.
    bool loadLayoutBaseline(const std::string& path, std::string* error = nullptr);

    // Inject preloaded catalog (used by tests or hosts that already loaded bundle).
    void setCatalog(const counter::IdCatalog& cat);
    const counter::IdCatalog& catalog() const;
    bool catalogLoaded() const;

    // One-time bounded BFS root discovery from static roots of classCache classes (no full heap scan in
    // steady state; bounded by rootDiscoveryMaxObjects and rootDiscoveryTimeBudgetMs). Also harvests
    // CoinInfoView and HeroShopSlotItemProxy candidates seen during traversal for UI cross-checks.
    // force=false respects rootRediscoverCooldownMs after failures/invalidations.
    bool discoverRoots(bool force = false);
    bool hasCachedRoots() const;

    // One snapshot collection cycle. captureOnce(refreshPool) forces pool tree read when refreshPool=true;
    // poll() applies poolRefreshMs scheduling and calls captureOnce internally.
    GameSnapshot captureOnce(bool refreshPool = true);

    // Explicit match invalidation: increments sceneEpoch, marks previous data stale, clears cached root VAs
    // (cso/pm/localPlayer/heroPool), keyObj cache, and scene-scoped UI VAs immediately. Retains class/FieldInfo
    // metadata cache (process-lifetime).
    void invalidateMatchRoots(const std::string& reason);

    uint64_t localSeq() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace jcc::game
