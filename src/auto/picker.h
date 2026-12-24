// Pure buy decision evaluator (Advise-first; NO input execution, NO OS/driver calls).
// Implements docs/04 section 5.1 and U01-U12:
//  - wishlist order priority over slot position (D01); duplicate wishlist entries deduped (first wins)
//  - target reached by real star instance hasTargetStar, NOT heldCopies>=9 equivalent scalar (D02)
//  - locked units excluded from mergeClosure; chain merge + netFreedSlots bench gate (D03/D09)
//  - explicit per-slot shopCost; unknown price -> PriceUnknown hold, never costTier substitution (D03)
//  - shopLockPolicy, stage action budget, snapshot TTL, Pool model consistency, offerToken binding (D09)
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "counter/pool.h"

namespace jcc::pick {

enum class FullBenchBuyRule {
    NeverAllow,
    AllowInstantMerge,
    RequireEmptySlotBeforeMerge,
};

enum class ShopLockPolicy {
    AllowBuyDoNotAutoUnlock, // default: locked shop still allows buying; never emits unlock action
    BlockWhileLocked,
};

enum class SlotAvailability {
    Available,
    Sold,
    Empty,
    Unknown,
};

enum class HoldReason {
    None,
    InvalidConfig,
    StaleSnapshot,
    ShopLocked,
    StageBudgetReached,
    PoolInconsistent,
    WishlistEmpty,
    NoBuyableWishSlot,
};

const char* holdReasonName(HoldReason r) noexcept;

struct DelayRange {
    int minMs = 0;
    int maxMs = 0;
};

struct Config {
    std::vector<int32_t> wishlist; // poolKeys in priority order (index 0 = highest priority)
    int goldFloor = 0;
    int targetStar = 3;
    bool respectInterestFloor = false;
    int interestBand = 0;             // e.g. 10/20/30/50 when respectInterestFloor=true (caller supplies verified band)
    ShopLockPolicy shopLockPolicy = ShopLockPolicy::AllowBuyDoNotAutoUnlock;
    bool allowChainMergeForBench = false; // default false per docs/04 5.1
    FullBenchBuyRule fullBenchBuyRule = FullBenchBuyRule::NeverAllow;
    bool requireKnownPrice = true;
    int maxActionsPerStage = -1;          // <0 = unlimited; >=0 hard cap per stage
    DelayRange reactionDelayMs{0, 0};     // execution-layer delay only; never changes chosen slot
    int64_t maxAgeMs = 500;
};

using AutoPickConfig = Config;

struct PickShopSlot {
    int slotIndex = 0;
    int32_t definitionId = 0;
    int64_t poolKey = 0;              // 0 = unmapped poolKey -> never buyable automatically
    int star = 1;                     // offer unit star (usually 1; special 2-star offers allowed in pure fn)
    std::optional<int> shopCost;      // actual shop price; nullopt/negative = unknown
    SlotAvailability availability = SlotAvailability::Unknown;
    uint64_t offerToken = 0;
};

struct OwnedUnit {
    int64_t poolKey = 0;
    int star = 1;
    uint64_t instanceUid = 0;
    bool lockedForMerge = false;
};

struct PickContext {
    std::vector<PickShopSlot> shopSlots;
    bool shopLocked = false;
    int gold = 0;
    int benchFree = 0;
    int benchCapacity = 9;
    std::vector<OwnedUnit> boardUnits;
    std::vector<OwnedUnit> benchUnits;
    int actionsThisStage = 0;
    int64_t stageKey = 0;
    uint64_t snapshotSeq = 0;
    int64_t capturedAtMs = 0;
    int64_t nowMonoMs = 0;
    uint64_t randomSeed = 0;
};

struct BuyDecision {
    bool buy = false;
    HoldReason reason = HoldReason::None; // None when buy==true, else specific HoldReason (see detailCode)
    std::string detailCode;               // fine-grained stable code e.g. "TargetStarReached", "PriceUnknown",
                                          // "BenchWouldOverflow", "InsufficientGold", "BelowGoldFloor",
                                          // "SlotUnavailable", "NoWishlistMatch", "WishlistEmpty"
    std::string reasonCode;               // equals detailCode (convenience alias)
    int slotIndex = -1;
    uint64_t offerToken = 0;
    uint64_t snapshotSeq = 0;
    int expectedCost = 0;
    int64_t notBeforeMonoMs = 0;          // nowMonoMs + deterministic delay in reactionDelayMs from randomSeed
    bool unlockShop = false;              // ALWAYS false (Picker never auto-unlocks)
    int netFreedSlots = 0;
    std::string rationale;                // short Chinese explanation for Advise UI
};

struct MergePreview {
    int preUnitCount = 0;                 // bench units before buy
    int postUnitCount = 0;                // bench units after adding bought unit and running merge rules
    int netFreedSlots = 0;                // preUnitCount - postUnitCount
    std::map<int, int> unlockedCountsAfter; // star -> count for merge-eligible units after merge
    int lockedUnitCount = 0;              // locked units remain occupying bench
    int maxStarReached = 0;               // max star among this poolKey units after closure (0 if none)
    bool reachesTargetStar = false;       // maxStarReached >= config.targetStar
};

// Pure merge closure on unlocked star counts (locked units are kept by caller outside this map).
// Uses starRules[s].mergeArity (must be >= 2) for merging counts[s] -> counts[s+1]; levels without a
// rule/arity (or arity < 2) are simply not merged out (top stars remain).
//   allowChain == true: ascending s, while counts[s] >= arity(s): counts[s]-=arity; counts[s+1]+=1 (cascades).
//   allowChain == false: single direct merge at boughtStar ONLY (if counts[boughtStar] >= arity(boughtStar),
//                        subtract arity and add 1 to boughtStar+1); no other level and no cascade.
// Returns false on invalid boughtStar (<1), any negative count, or missing/unusable arity(boughtStar).
bool mergeClosure(std::map<int, int>& unlockedCountsByStar,
                  const std::map<int, counter::StarRule>& starRules,
                  bool allowChain,
                  int boughtStar,
                  int maxIterations = 64);

class Picker {
public:
    explicit Picker(const counter::Pool& pool) : pool_(pool) {}

    // Validates config: goldFloor>=0, targetStar>=1, interestBand>=0, reactionDelayMs 0<=min<=max,
    // maxAgeMs>0. Invalid config rejected (returns false, old config kept). Returns true on accept.
    bool setConfig(Config config);
    const Config& config() const { return config_; }

    BuyDecision evaluate(const PickContext& ctx) const;

    // Actual existing unit check (not merge closure): true iff any board/bench unit with this poolKey
    // has star >= requestedStar (and unit count > 0). U04/U05 verified against this.
    bool hasTargetStar(const PickContext& ctx, int64_t poolKey, int star) const;

    // Simulates adding one offer of boughtStar to benchUnits for poolKey (only this poolKey's units merge;
    // other poolKeys' bench units count toward pre/post bench occupancy unchanged). netFreedSlots =
    // preUnitCount - postUnitCount across ALL bench units (bought unit included).
    MergePreview previewMerge(const PickContext& ctx, int64_t poolKey, int boughtStar) const;

private:
    const counter::Pool& pool_;
    Config config_{};
};

} // namespace jcc::pick
