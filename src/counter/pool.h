// Shared card-pool accounting and probability model (pure logic, no driver/OS access).
// Fixes docs/04 D01-D13 and review C-report D01-D13:
//  - PoolKey vs DefinitionId separation; explicit star rules (unknown star -> nullopt, never 1/27/81 guess)
//  - atomic setChampions (clears odds) and atomic loadTable (draft then swap, zero partial pollution)
//  - exact level odds lookup via std::map (no fallback to lower level, no 1..11 hard cap), finite/non-negative/sum check
//  - opponent per-PlayerId map with TTL, mirror exclusion, elimination-once interval semantics, instanceUid dedupe
//  - unknown pool keys widen intervals / PartialCoverage instead of asymmetric seen/tierSeen; over-cap -> Inconsistent
//  - shop reservation view separated from owned view (D13); direct live pool m_iCount mode avoids double deduction
//  - exact multinomial x hypergeometric distribution via probability.h; explicit OddsStatus
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "counter/id_catalog.h"
#include "counter/probability.h"

namespace jcc::counter {

inline constexpr int kMaxTier = 5; // legacy default cost band count (costTierCount_ is dynamic, default 5)

struct Champion {
    int32_t id = 0; // PoolKey in the new model
    int tier = 0;   // costTier (cost band, NOT necessarily shop purchase price)
    int pool = 0;   // initial copies in shared pool
    std::string name;
    std::optional<int> shopPrice; // reference buy price; actual slot shopCost comes from PickContext
    std::optional<int> sellGold;
};

enum class OccupancyKind {
    PoolChampion,
    ShopOffering,
    Summon,
    SkillClone,
    Mirror,
    CarouselUnit,
    UnknownKind,
};

struct UnitRef {
    int32_t championId = 0; // definitionId (or pool id for legacy simple tables); 0 = empty slot sentinel
    int star = 1;
    int64_t poolKey = 0;    // canonical pool key; 0 falls back to championId for legacy tables
    uint64_t instanceUid = 0; // nonzero instance UID used for dedupe within same player's holdings
    OccupancyKind kind = OccupancyKind::PoolChampion;
    bool poolEligible = true;
    bool lockedForMerge = false;
    bool isMirror = false;
    int costTierHint = 0;   // optional cost band hint for unknown poolKey units (0 = unknown)
};

struct PlayerObservation {
    int64_t playerId = 0;
    bool isMirror = false;
    bool alive = true;
    bool aliveKnown = true;
    bool eliminationConfirmed = false;
    bool boardObserved = true;
    bool benchObserved = true;
    int64_t lastSeenMs = 0;
    std::vector<UnitRef> board;
    std::vector<UnitRef> bench;
};

// Input view for recount. ownShop is tracked separately as shop reservation (never blindly added
// to owned occupancy). others is keyed by PlayerId (no duplicate flat entries).
struct Snapshot {
    std::vector<UnitRef> ownShop;
    std::vector<UnitRef> ownBoard;
    std::vector<UnitRef> ownBench;
    std::map<int64_t, PlayerObservation> others;
    int64_t capturedAtMs = 0;
    int shopSlotCount = 5;
};

enum class EstimateStatus {
    Ok,
    PoolSizeUnverified,
    OddsUnavailable,
    PartialCoverage,
    Inconsistent,
    UnsupportedMode,
};

const char* estimateStatusName(EstimateStatus s) noexcept;

struct ChampionPoolEstimate {
    int64_t poolKey = 0;
    EstimateStatus status = EstimateStatus::PoolSizeUnverified;
    std::optional<int64_t> initialCopies;
    int64_t visibleOutCopies = 0;      // known owned occupancy (excludes ownShop reservation)
    int64_t shopReservationCopies = 0; // current ownShop reservation for this poolKey
    int64_t unknownOutUpper = 0;       // additional copies possibly held in unobserved/stale/unattributed sources
    IntInterval remainingCopies{0, 0}; // [lower, upper], always 0 <= lower <= upper
    std::optional<ProbabilityInterval> singleSlotChance;
    std::optional<ProbabilityInterval> shopAtLeastOneChance;
    int costTier = 0;
};

struct PoolEstimate {
    uint64_t sourceSnapshotSeq = 0;
    int64_t generatedAtMonoMs = 0;
    int playerLevel = 0;
    EstimateStatus oddsStatus = EstimateStatus::OddsUnavailable;
    std::vector<double> effectiveTierOdds; // probabilities 0..1 when odds available
    std::map<int64_t, ChampionPoolEstimate> byChampion;
    std::map<int, IntInterval> remainingByCostTier;
    double opponentBoardCoverage = 0.0;
    int freshScoutedOpponents = 0;
    int aliveOpponents = 0;
    std::vector<std::string> modelAssumptions;
    bool validForAuto() const noexcept {
        return oddsStatus == EstimateStatus::Ok &&
               (byChampion.empty() || [&]() {
                   for (const auto& kv : byChampion) {
                       if (kv.second.status == EstimateStatus::Inconsistent) return false;
                   }
                   return true;
               }());
    }
};

struct PoolRulesConfig {
    int costTierCount = 5;
    int shopSlots = 5;
    bool renormalizeEmptyCostBands = true;   // model assumption unless verified flag set by caller
    bool shopReturnBeforeRefresh = true;     // shop-return-before-draw model toggle (D13 view selection)
    std::map<int, StarRule> starRules;       // verified rules have verified=true and poolCopiesOut set
};

struct ExpectedRefreshes {
    OddsStatus status = OddsStatus::OddsUnavailable;
    std::optional<double> geometricMeanRefreshes; // 1/P(>=1) under STATIC unchanged pool assumption only
    std::string assumptionLabel;
};

class Pool {
public:
    Pool();
    explicit Pool(int costTierCount);
    ~Pool();
    Pool(const Pool&);
    Pool& operator=(const Pool&);
    Pool(Pool&&) noexcept;
    Pool& operator=(Pool&&) noexcept;

    bool setCostTierCount(int m); // 1..16; changing count clears odds rows that no longer match width
    int costTierCount() const;

    // Validates id>0, non-empty trimmed name, non-empty list, tier in 1..costTierCount, pool>=0,
    // tier total <= 1000000 (int64 accumulation, no int overflow), unique ids.
    // On success swaps table and CLEARS all odds (D06). On failure leaves table AND odds unchanged.
    bool setChampions(std::vector<Champion> champions);
    const std::vector<Champion>& champions() const;
    const Champion* find(int64_t poolKey) const;

    bool setRulesConfig(const PoolRulesConfig& rules);
    const PoolRulesConfig& rulesConfig() const;
    bool setStarRules(const std::map<int, StarRule>& rules);

    std::optional<StarRule> starRule(int star) const;
    std::optional<int64_t> poolCopiesConsumed(int star) const;
    std::optional<int64_t> poolCopiesConsumed(bool poolEligible, int star) const;
    std::optional<int> mergeArity(int star) const;

    // Probabilities in [0,1], length == costTierCount, finite, >=0, sum within 1 +- kOddsSumEps.
    // level >= 1 (no 11-level cap). Invalid input returns false and leaves prior row at that level unchanged.
    bool setOddsRow(int level, const std::vector<double>& tierProb01, bool verified = true);
    bool setOddsPercent(int level, const std::vector<double>& tierPercent, bool verified = true);
    bool setOdds(int level, const std::array<double, kMaxTier>& tierPercent); // percent wrapper (requires m==5)

    void setLevel(int level);
    int level() const;
    bool hasOdds(int level) const; // present, verified and valid for that exact level
    EstimateStatus oddsStatus() const; // OddsStatus for current level_: Ok or OddsUnavailable
    std::optional<std::vector<double>> oddsForLevel(int level) const; // exact level 0..1 probs, NEVER fallback

    // Draft parse then single atomic swap; '#' comments; lines:
    //   champ <id> <cost> <pool> <non-empty name>
    //   odds <level> <p1%> ... <pm%>  (exact costTierCount values, finite, >=0, sum 100+-0.01)
    // Any error -> returns false, error filled, previous table AND odds 100% untouched.
    bool loadTable(const std::string& path, std::string* error = nullptr);

    // Atomic load from verified/static bundle (aggregates one Champion per PoolKey, verified pool init copies
    // by cost, verified odds rows L1..L10, verified starRules, shopSlots/costTierCount/flags). Preserves level_
    // on success. Fails without touching current Pool when catalog lacks required verified data.
    bool loadFromCatalog(const IdCatalog& cat, std::string* error = nullptr);

    // Authoritative live pool node counts from CTAC_HeroPool.m_iCount / m_iInitCount (key = pool node key).
    // When non-empty map is set, remaining pool counts come DIRECTLY from m_iCount (never subtract owned or
    // shop again — avoids double deduction, since shop iLeftCount mirrors m_iCount). Pass empty map to clear.
    void setLivePoolCounts(const std::map<int64_t, std::pair<int, int>>& poolKeyToCountAndInit);
    bool hasLivePoolCounts() const;

    // Pure recomputation from current Snapshot (idempotent — repeated calls never accumulate drift).
    // opponentTtlMs: opponents with lastSeenMs>0 and nowMonoMs-lastSeenMs > ttl are stale -> excluded from
    // precise knownOut and widen upper bounds + PartialCoverage. eliminationConfirmed && !alive removes that
    // player's holdings exactly once (recomputed from scratch). Unconfirmed elimination / empty board without
    // confirmation envelopes [returned, not-returned] interval.
    bool recount(const Snapshot& snapshot, int64_t nowMonoMs = 0, int64_t opponentTtlMs = 25000);

    bool consistent() const;         // false when invariant broken (e.g. over-cap occupancy, bad live counts, unknown star rule)
    bool poolModelHealthy() const { return consistent(); }
    int64_t seen(int64_t poolKey) const;          // known owned out copies (excludes shop reservation)
    int64_t shopReservationSeen(int64_t poolKey) const;
    int remaining(int64_t poolKey) const;         // point estimate (lower when exact); 0 unknown; see estimate()
    IntInterval remainingInterval(int64_t poolKey) const;
    int64_t tierPool(int tier) const;
    int64_t tierSeen(int tier) const;
    int64_t tierRemaining(int tier) const;

    ChampionPoolEstimate estimatePool(int64_t poolKey) const;
    PoolEstimate buildPoolEstimate(uint64_t snapshotSeq = 0, int64_t nowMonoMs = 0, int shopSlots = -1) const;

    // Point probability APIs (use pool's current point estimates; return explicit status):
    OddsResult slotChance(int64_t poolKey) const;                                  // 1 slot, minCopies=1
    OddsResult shopChance(int64_t poolKey, int slots = -1, int minCopies = 1) const; // slots=-1 -> rules shopSlots
    OddsDistribution shopDistribution(int64_t poolKey, int slots = -1) const;
    ExpectedRefreshes expectedRefreshes(int64_t poolKey, int slots = -1) const;
    std::optional<ProbabilityInterval> shopChanceInterval(int64_t poolKey, int slots = -1, int minCopies = 1) const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_; // copy ctor/assignment MUST deep-copy Impl (no shared mutation)
};

// Interval hit probability from PoolEstimate (delegates to computeShopHitInterval with model assumptions).
std::optional<ProbabilityInterval> computeShopHitChance(
    const PoolEstimate& pool, int64_t poolKey, int n, int shopSlots);

} // namespace jcc::counter
