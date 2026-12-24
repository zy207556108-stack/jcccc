#include "auto/picker.h"

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace jcc::pick {
namespace {

int arityOrZero(const std::map<int, counter::StarRule>& rules, int star) {
    auto it = rules.find(star);
    if (it == rules.end()) return 0;
    return it->second.mergeArity >= 2 ? it->second.mergeArity : 0;
}

uint64_t splitmix64Mix(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

} // namespace

const char* holdReasonName(HoldReason r) noexcept {
    switch (r) {
        case HoldReason::None: return "None";
        case HoldReason::InvalidConfig: return "InvalidConfig";
        case HoldReason::StaleSnapshot: return "StaleSnapshot";
        case HoldReason::ShopLocked: return "ShopLocked";
        case HoldReason::StageBudgetReached: return "StageBudgetReached";
        case HoldReason::PoolInconsistent: return "PoolInconsistent";
        case HoldReason::WishlistEmpty: return "WishlistEmpty";
        case HoldReason::NoBuyableWishSlot: return "NoBuyableWishSlot";
    }
    return "None";
}

bool mergeClosure(std::map<int, int>& unlockedCountsByStar,
                  const std::map<int, counter::StarRule>& starRules,
                  bool allowChain, int boughtStar, int maxIterations) {
    if (boughtStar < 1 || maxIterations < 0) return false;
    if (arityOrZero(starRules, boughtStar) < 2) return false;

    std::map<int, int> work = unlockedCountsByStar;
    for (const auto& kv : work) {
        if (kv.first < 1 || kv.second < 0) return false;
    }

    int steps = 0;
    if (!allowChain) {
        const int arity = arityOrZero(starRules, boughtStar);
        auto it = work.find(boughtStar);
        if (it != work.end() && it->second >= arity) {
            if (steps + 1 > maxIterations) return false;
            ++steps;
            it->second -= arity;
            work[boughtStar + 1] += 1;
        }
    } else {
        for (auto it = work.begin(); it != work.end(); ++it) {
            const int s = it->first;
            if (s == std::numeric_limits<int>::max()) continue;
            const int arity = arityOrZero(starRules, s);
            if (arity < 2) continue;
            while (it->second >= arity) {
                if (steps + 1 > maxIterations) return false;
                ++steps;
                it->second -= arity;
                work[s + 1] += 1;
            }
        }
    }

    for (auto it = work.begin(); it != work.end();) {
        if (it->second == 0) {
            it = work.erase(it);
        } else {
            ++it;
        }
    }
    unlockedCountsByStar = std::move(work);
    return true;
}

bool Picker::setConfig(Config config) {
    if (config.goldFloor < 0) return false;
    if (config.targetStar < 1) return false;
    if (config.interestBand < 0) return false;
    if (config.reactionDelayMs.minMs < 0 || config.reactionDelayMs.maxMs < config.reactionDelayMs.minMs) {
        return false;
    }
    if (config.maxAgeMs <= 0) return false;
    config_ = std::move(config);
    return true;
}

bool Picker::hasTargetStar(const PickContext& ctx, int64_t poolKey, int star) const {
    if (poolKey == 0) return false;
    for (const auto& u : ctx.boardUnits) {
        if (u.poolKey == poolKey && u.star >= star) return true;
    }
    for (const auto& u : ctx.benchUnits) {
        if (u.poolKey == poolKey && u.star >= star) return true;
    }
    return false;
}

MergePreview Picker::previewMerge(const PickContext& ctx, int64_t poolKey, int boughtStar) const {
    MergePreview mp;
    mp.preUnitCount = static_cast<int>(ctx.benchUnits.size());

    std::map<int, int> counts;
    int otherUnits = 0;
    int lockedMaxStar = 0;
    for (const auto& u : ctx.benchUnits) {
        if (poolKey != 0 && u.poolKey == poolKey) {
            if (u.lockedForMerge) {
                ++mp.lockedUnitCount;
                if (u.star > lockedMaxStar) lockedMaxStar = u.star;
            } else if (u.star >= 1) {
                counts[u.star] += 1;
            } else {
                ++otherUnits;
            }
        } else {
            ++otherUnits;
        }
    }

    const int bStar = boughtStar >= 1 ? boughtStar : 1;
    counts[bStar] += 1;

    mergeClosure(counts, pool_.rulesConfig().starRules, config_.allowChainMergeForBench, bStar);

    int unlockedTotal = 0;
    int maxUnlockedStar = 0;
    for (const auto& kv : counts) {
        if (kv.second > 0) {
            unlockedTotal += kv.second;
            mp.unlockedCountsAfter[kv.first] = kv.second;
            if (kv.first > maxUnlockedStar) maxUnlockedStar = kv.first;
        }
    }

    mp.postUnitCount = mp.lockedUnitCount + otherUnits + unlockedTotal;
    mp.netFreedSlots = mp.preUnitCount - mp.postUnitCount;
    mp.maxStarReached = std::max(lockedMaxStar, maxUnlockedStar);
    mp.reachesTargetStar = (mp.maxStarReached >= config_.targetStar);
    return mp;
}

BuyDecision Picker::evaluate(const PickContext& ctx) const {
    auto hold = [](HoldReason reason, const std::string& detail) {
        BuyDecision d;
        d.buy = false;
        d.reason = reason;
        d.detailCode = detail;
        d.reasonCode = detail;
        d.slotIndex = -1;
        d.unlockShop = false;
        return d;
    };

    if (ctx.nowMonoMs < 0 || ctx.capturedAtMs < 0 || ctx.nowMonoMs < ctx.capturedAtMs ||
        (ctx.nowMonoMs - ctx.capturedAtMs) > config_.maxAgeMs) {
        return hold(HoldReason::StaleSnapshot, "StaleSnapshot");
    }

    if (ctx.shopLocked && config_.shopLockPolicy == ShopLockPolicy::BlockWhileLocked) {
        return hold(HoldReason::ShopLocked, "ShopLocked");
    }

    if (config_.maxActionsPerStage >= 0 && ctx.actionsThisStage >= config_.maxActionsPerStage) {
        return hold(HoldReason::StageBudgetReached, "StageBudgetReached");
    }

    if (!pool_.consistent()) {
        return hold(HoldReason::PoolInconsistent, "PoolInconsistent");
    }

    std::vector<int64_t> wishes;
    std::unordered_set<int64_t> seenWish;
    for (int32_t w : config_.wishlist) {
        if (w > 0 && seenWish.insert(static_cast<int64_t>(w)).second) {
            wishes.push_back(static_cast<int64_t>(w));
        }
    }
    if (wishes.empty()) {
        return hold(HoldReason::WishlistEmpty, "WishlistEmpty");
    }

    const int effFloor = std::max(config_.goldFloor,
                                  config_.respectInterestFloor ? config_.interestBand : 0);

    bool anyMatchedSlot = false;
    std::string firstWishFailDetail;

    struct PassingCandidate {
        size_t vecIndex = 0;
        int slotIndex = 0;
        int cost = 0;
        MergePreview preview;
    };

    for (int64_t wishKey : wishes) {
        std::vector<size_t> candidates;
        for (size_t i = 0; i < ctx.shopSlots.size(); ++i) {
            const PickShopSlot& s = ctx.shopSlots[i];
            if (s.poolKey == wishKey && s.poolKey != 0) candidates.push_back(i);
        }
        if (candidates.empty()) continue;
        anyMatchedSlot = true;

        std::vector<PassingCandidate> passing;
        std::string wishFailDetail;
        for (size_t idx : candidates) {
            const PickShopSlot& s = ctx.shopSlots[idx];
            const char* failCode = nullptr;

            if (s.availability != SlotAvailability::Available) {
                failCode = "SlotUnavailable";
            } else if (hasTargetStar(ctx, wishKey, config_.targetStar)) {
                failCode = "TargetStarReached";
            } else if (!s.shopCost.has_value() || *s.shopCost < 0) {
                // requireKnownPrice is kept in schema; buying never substitutes costTier for unknown price.
                failCode = "PriceUnknown";
            } else {
                const int cost = *s.shopCost;
                const int64_t after = static_cast<int64_t>(ctx.gold) - static_cast<int64_t>(cost);
                if (after < 0) {
                    failCode = "InsufficientGold";
                } else if (after < effFloor) {
                    failCode = "BelowGoldFloor";
                } else if (ctx.benchFree <= 0) {
                    if (config_.fullBenchBuyRule == FullBenchBuyRule::NeverAllow ||
                        config_.fullBenchBuyRule == FullBenchBuyRule::RequireEmptySlotBeforeMerge) {
                        failCode = "BenchWouldOverflow";
                    } else {
                        MergePreview pm = previewMerge(ctx, wishKey, s.star >= 1 ? s.star : 1);
                        if (pm.netFreedSlots < 1) failCode = "BenchWouldOverflow";
                    }
                }
            }

            if (failCode != nullptr) {
                if (wishFailDetail.empty()) wishFailDetail = failCode;
                continue;
            }

            PassingCandidate pc;
            pc.vecIndex = idx;
            pc.slotIndex = s.slotIndex;
            pc.cost = *s.shopCost;
            pc.preview = previewMerge(ctx, wishKey, s.star >= 1 ? s.star : 1);
            passing.push_back(std::move(pc));
        }

        if (passing.empty()) {
            if (firstWishFailDetail.empty()) firstWishFailDetail = wishFailDetail;
            continue;
        }

        std::sort(passing.begin(), passing.end(), [](const PassingCandidate& a, const PassingCandidate& b) {
            if (a.preview.netFreedSlots != b.preview.netFreedSlots) {
                return a.preview.netFreedSlots > b.preview.netFreedSlots;
            }
            if (a.slotIndex != b.slotIndex) return a.slotIndex < b.slotIndex;
            return a.vecIndex < b.vecIndex;
        });

        const PassingCandidate& best = passing.front();
        const PickShopSlot& slot = ctx.shopSlots[best.vecIndex];

        BuyDecision d;
        d.buy = true;
        d.reason = HoldReason::None;
        d.detailCode = "Buy";
        d.reasonCode = "Buy";
        d.slotIndex = slot.slotIndex;
        d.offerToken = slot.offerToken;
        d.snapshotSeq = ctx.snapshotSeq;
        d.expectedCost = best.cost;
        d.netFreedSlots = best.preview.netFreedSlots;
        d.unlockShop = false;

        const int minMs = config_.reactionDelayMs.minMs;
        const int maxMs = config_.reactionDelayMs.maxMs;
        const uint64_t h = splitmix64Mix(ctx.randomSeed ^ (ctx.snapshotSeq * 0x9E3779B97F4A7C15ULL) ^
                                         slot.offerToken);
        int64_t off = minMs;
        if (maxMs > minMs) {
            const uint64_t span = static_cast<uint64_t>(static_cast<int64_t>(maxMs) -
                                                        static_cast<int64_t>(minMs)) + 1ULL;
            off = static_cast<int64_t>(minMs) + static_cast<int64_t>(h % span);
        }
        int64_t nb = ctx.nowMonoMs + off;
        if (nb < 0) nb = 0;
        d.notBeforeMonoMs = nb;

        d.rationale = "愿望优先级选中 poolKey=" + std::to_string(wishKey) +
                      " 槽位 " + std::to_string(slot.slotIndex) +
                      "，价格 " + std::to_string(best.cost) + " 金，净腾位 " +
                      std::to_string(best.preview.netFreedSlots) + " 格，金币与底线满足";
        return d;
    }

    if (!anyMatchedSlot) return hold(HoldReason::NoBuyableWishSlot, "NoWishlistMatch");
    return hold(HoldReason::NoBuyableWishSlot,
                firstWishFailDetail.empty() ? "NoBuyableWishSlot" : firstWishFailDetail);
}

} // namespace jcc::pick
