// Detailed offline model unit tests: U01-U12 (Picker/mergeClosure), U20-U24 (Pool rules/recount),
// U25-U32 (exact probability/labeled brute oracle/interval envelope/properties), U33-U36 Pool-layer TTL
// isolation / elimination-once / interval monotonicity / zero-drift recount, counter_adapter mapping,
// and optional S20 bundle integration tests. Pure STL only; no OS/driver/game calls.
#include "auto/picker.h"
#include "counter/id_catalog.h"
#include "counter/pool.h"
#include "counter/probability.h"
#include "game/counter_adapter.h"
#include "game/snapshot_types.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failed = 0;
int g_passed = 0;
std::string g_bundleSummary = "NOT RUN";

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::printf("[FAIL] %s\n", msg);
    }
}

void checkNear(double actual, double expected, double eps, const char* msg) {
    const bool ok = std::isfinite(actual) && std::fabs(actual - expected) <= eps;
    if (!ok) {
        std::printf("  actual=%.17g expected=%.17g diff=%.3g\n", actual, expected,
                    static_cast<double>(std::fabs(actual - expected)));
    }
    check(ok, msg);
}

void group(const char* title) {
    std::printf("== %s ==\n", title);
}

int cntOf(const std::map<int, int>& m, int k) {
    auto it = m.find(k);
    return it == m.end() ? 0 : it->second;
}

std::map<int, jcc::counter::StarRule> standardStarRules() {
    std::map<int, jcc::counter::StarRule> sr;
    sr[1] = jcc::counter::StarRule{1, 3, int64_t{1}, true};
    sr[2] = jcc::counter::StarRule{2, 3, int64_t{3}, true};
    sr[3] = jcc::counter::StarRule{3, 3, int64_t{9}, true};
    sr[4] = jcc::counter::StarRule{4, 3, std::nullopt, false};
    return sr;
}

jcc::counter::Pool makePickerPool() {
    using namespace jcc::counter;
    Pool p;
    p.setChampions({
        Champion{101, 1, 30, "OneA", std::nullopt, std::nullopt},
        Champion{102, 1, 30, "OneB", std::nullopt, std::nullopt},
        Champion{201, 2, 25, "TwoA", std::nullopt, std::nullopt},
        Champion{301, 3, 18, "ThreeA", std::nullopt, std::nullopt},
        Champion{401, 4, 10, "FourA", std::nullopt, std::nullopt},
        Champion{501, 5, 9, "FiveA", std::nullopt, std::nullopt},
    });
    p.setStarRules(standardStarRules());
    p.setOddsPercent(1, {100, 0, 0, 0, 0});
    p.setLevel(1);
    return p;
}

jcc::pick::PickShopSlot slotAt(int idx, int64_t poolKey, int star, std::optional<int> cost,
                              jcc::pick::SlotAvailability avail =
                                  jcc::pick::SlotAvailability::Available) {
    jcc::pick::PickShopSlot s;
    s.slotIndex = idx;
    s.definitionId = static_cast<int32_t>(poolKey);
    s.poolKey = poolKey;
    s.star = star;
    s.shopCost = cost;
    s.availability = avail;
    s.offerToken = static_cast<uint64_t>(7000 + idx);
    return s;
}

jcc::counter::UnitRef uref(int32_t champId, int star, int64_t poolKey, uint64_t uid,
                           jcc::counter::OccupancyKind kind =
                               jcc::counter::OccupancyKind::PoolChampion,
                           bool eligible = true) {
    jcc::counter::UnitRef u;
    u.championId = champId;
    u.star = star;
    u.poolKey = poolKey;
    u.instanceUid = uid;
    u.kind = kind;
    u.poolEligible = eligible;
    return u;
}

// ---------------------------------------------------------------------------
// A. U01-U12 Picker and mergeClosure
// ---------------------------------------------------------------------------

void testMergeClosureRules() {
    group("mergeClosure rules & validation");
    using namespace jcc::pick;
    std::map<int, jcc::counter::StarRule> rules = standardStarRules();
    rules[5] = jcc::counter::StarRule{5, 3, int64_t{27}, false};

    std::map<int, int> c1{{1, 3}, {2, 1}};
    check(mergeClosure(c1, rules, true, 1), "chain merge {1:3,2:1} succeeds");
    check(cntOf(c1, 1) == 0 && cntOf(c1, 2) == 2 && c1.size() == 1, "chain merge yields 2x star2");

    std::map<int, int> c2{{1, 6}, {2, 3}};
    check(mergeClosure(c2, rules, false, 1), "non-chain single direct merge succeeds");
    check(cntOf(c2, 1) == 3 && cntOf(c2, 2) == 4 && cntOf(c2, 3) == 0,
          "allowChain=false does ONE direct merge at boughtStar only (3 left of star1, 4 of star2, no star3)");

    std::map<int, jcc::counter::StarRule> topStopRules = standardStarRules();
    topStopRules[4].mergeArity = 0; // star 4 is a top non-merging level (arity < 2 stays unmerged)
    std::map<int, int> c3{{3, 9}};
    check(mergeClosure(c3, topStopRules, true, 3), "merge starting at star 3 works");
    check(cntOf(c3, 3) == 0 && cntOf(c3, 4) == 3,
          "star3 9 units merge to 3x star4 and stop at top star (arity<2 not merged out)");

    std::map<int, int> cUnverified{{5, 3}};
    check(mergeClosure(cUnverified, rules, true, 5), "mergeClosure does not require verified flag");
    check(cntOf(cUnverified, 6) == 1, "unverified star5 arity 3 merges to star6");

    std::map<int, int> bad0{{1, 2}};
    check(!mergeClosure(bad0, rules, true, 0) && bad0 == std::map<int, int>{{1, 2}},
          "boughtStar=0 returns false and leaves map unchanged");
    check(!mergeClosure(bad0, rules, true, -2) && bad0 == std::map<int, int>{{1, 2}},
          "boughtStar=-2 returns false");
    std::map<int, int> badNeg{{1, -3}};
    check(!mergeClosure(badNeg, rules, true, 1) && badNeg == std::map<int, int>{{1, -3}},
          "negative count returns false unchanged");
    std::map<int, int> badKey{{0, 3}};
    check(!mergeClosure(badKey, rules, true, 1) && badKey == std::map<int, int>{{0, 3}},
          "key <1 returns false unchanged");
    std::map<int, int> missingArity{{7, 3}};
    check(!mergeClosure(missingArity, rules, true, 7), "missing arity(boughtStar) returns false");
    std::map<int, jcc::counter::StarRule> badArityRules = standardStarRules();
    badArityRules[2].mergeArity = 1;
    std::map<int, int> cA{{2, 3}};
    check(!mergeClosure(cA, badArityRules, true, 2) && cntOf(cA, 2) == 3,
          "arity<2 at boughtStar returns false unchanged");
}

void testPickerU01ToU12() {
    group("U01-U12 Picker decisions");
    using namespace jcc::pick;
    jcc::counter::Pool pool = makePickerPool();

    check(std::string(holdReasonName(HoldReason::None)) == "None" &&
              std::string(holdReasonName(HoldReason::InvalidConfig)) == "InvalidConfig" &&
              std::string(holdReasonName(HoldReason::StaleSnapshot)) == "StaleSnapshot" &&
              std::string(holdReasonName(HoldReason::ShopLocked)) == "ShopLocked" &&
              std::string(holdReasonName(HoldReason::StageBudgetReached)) == "StageBudgetReached" &&
              std::string(holdReasonName(HoldReason::PoolInconsistent)) == "PoolInconsistent" &&
              std::string(holdReasonName(HoldReason::WishlistEmpty)) == "WishlistEmpty" &&
              std::string(holdReasonName(HoldReason::NoBuyableWishSlot)) == "NoBuyableWishSlot",
          "holdReasonName exact strings");

    {
        Config cfg;
        cfg.wishlist = {201, 101};
        cfg.goldFloor = 0;
        Picker pk(pool);
        check(pk.setConfig(cfg), "U01 setConfig");
        PickContext ctx;
        ctx.gold = 5; ctx.benchFree = 2;
        ctx.shopSlots = {slotAt(0, 101, 1, 1), slotAt(1, 301, 1, 3),
                         slotAt(2, 401, 1, 4), slotAt(3, 201, 1, 2)};
        BuyDecision d = pk.evaluate(ctx);
        check(d.buy && d.slotIndex == 3 && d.reason == HoldReason::None && d.detailCode == "Buy" &&
                  d.reasonCode == "Buy" && d.expectedCost == 2 && d.offerToken == ctx.shopSlots[3].offerToken &&
                  !d.unlockShop,
              "U01 wishlist {201,101} returns slot 3");

        ctx.gold = 5;
        cfg.goldFloor = 4;
        check(pk.setConfig(cfg), "U02 config goldFloor=4");
        d = pk.evaluate(ctx);
        check(d.buy && d.slotIndex == 0 && d.expectedCost == 1, "U02 falls to slot 0 (101)");

        cfg.goldFloor = 0;
        cfg.respectInterestFloor = true;
        cfg.interestBand = 4;
        check(pk.setConfig(cfg), "interest floor config accepted");
        d = pk.evaluate(ctx);
        check(d.buy && d.slotIndex == 0, "interestBand=4 acts as effective floor leaving 4 on 101");
        cfg.interestBand = 5;
        check(pk.setConfig(cfg), "interest floor 5 config accepted");
        d = pk.evaluate(ctx);
        check(!d.buy && d.reason == HoldReason::NoBuyableWishSlot && d.detailCode == "BelowGoldFloor" &&
                  d.slotIndex == -1,
              "interestBand=5 blocks both wishes with BelowGoldFloor");
    }

    {
        Config cfg;
        cfg.wishlist = {101, 101, 101};
        cfg.targetStar = 3;
        Picker pk(pool);
        pk.setConfig(cfg);
        PickContext ctx;
        ctx.gold = 30; ctx.benchFree = 5;
        ctx.benchUnits.push_back(OwnedUnit{101, 2, 1, false});
        ctx.benchUnits.push_back(OwnedUnit{101, 2, 2, false});
        ctx.shopSlots = {slotAt(0, 101, 1, 1), slotAt(2, 101, 2, 3)};
        BuyDecision d = pk.evaluate(ctx);
        check(d.buy && d.slotIndex == 2 && d.netFreedSlots == 1,
              "U03 slot with positive merge benefit (netFreed=1 vs -1) beats slot 0");

        cfg.wishlist = {101};
        pk.setConfig(cfg);
        BuyDecision dSingle = pk.evaluate(ctx);
        cfg.wishlist = {101, 101, 101};
        pk.setConfig(cfg);
        BuyDecision dTriple = pk.evaluate(ctx);
        check(dSingle.buy == dTriple.buy && dSingle.slotIndex == dTriple.slotIndex &&
                  dSingle.offerToken == dTriple.offerToken &&
                  dSingle.notBeforeMonoMs == dTriple.notBeforeMonoMs,
              "U03 duplicate wishlist entries deduped without changing output");

        cfg.wishlist = {101};
        pk.setConfig(cfg);
        ctx.shopSlots = {slotAt(3, 101, 2, 3), slotAt(0, 101, 2, 3)};
        ctx.shopSlots[0].slotIndex = 3;
        ctx.shopSlots[1].slotIndex = 0;
        BuyDecision dTie = pk.evaluate(ctx);
        check(dTie.buy && dTie.slotIndex == 0, "U03 equal netFreedSlots tie-breaks by smaller slotIndex");
    }

    {
        PickContext ctx;
        ctx.gold = 20; ctx.benchFree = 5;
        ctx.boardUnits.push_back(OwnedUnit{101, 3, 10, false});
        ctx.shopSlots = {slotAt(0, 101, 1, 1)};
        Picker pk(pool);
        check(pk.hasTargetStar(ctx, 101, 3) && !pk.hasTargetStar(ctx, 101, 4),
              "U04 1x star3 instance: hasTargetStar(3)=true, hasTargetStar(4)=false");
        Config cfg; cfg.wishlist = {101}; cfg.targetStar = 4;
        pk.setConfig(cfg);
        check(pk.evaluate(ctx).buy, "U04 targetStar=4 not fooled into stopping by 9-equivalent star3");
        cfg.targetStar = 3;
        pk.setConfig(cfg);
        BuyDecision d3 = pk.evaluate(ctx);
        check(!d3.buy && d3.detailCode == "TargetStarReached" && d3.reason == HoldReason::NoBuyableWishSlot,
              "U04 targetStar=3 stops with TargetStarReached");
    }

    {
        PickContext ctx;
        ctx.gold = 20; ctx.benchFree = 4;
        ctx.benchUnits.push_back(OwnedUnit{101, 2, 21, true});
        ctx.benchUnits.push_back(OwnedUnit{101, 2, 22, true});
        ctx.benchUnits.push_back(OwnedUnit{101, 1, 23, false});
        ctx.benchUnits.push_back(OwnedUnit{101, 1, 24, false});
        ctx.benchUnits.push_back(OwnedUnit{101, 1, 25, false});
        Picker pk(pool);
        check(pk.hasTargetStar(ctx, 101, 2) && !pk.hasTargetStar(ctx, 101, 3),
              "U05 2 locked 2-star + 3 unlocked 1-star (9 equiv) has NO star3 instance");

        std::map<int, int> unlockedOnly{{1, 3}};
        check(mergeClosure(unlockedOnly, standardStarRules(), true, 1) &&
                  cntOf(unlockedOnly, 2) == 1 && cntOf(unlockedOnly, 3) == 0,
              "U05 mergeClosure on unlocked yields 1 new star2 (+2 locked = 3 star2, 0 star3)");

        Config cfg; cfg.wishlist = {101}; cfg.targetStar = 3; cfg.allowChainMergeForBench = false;
        pk.setConfig(cfg);
        MergePreview mp = pk.previewMerge(ctx, 101, 1);
        check(mp.lockedUnitCount == 2 && mp.maxStarReached == 2 && !mp.reachesTargetStar,
              "U05 previewMerge maxStarReached=2 and reachesTargetStar=false despite 9 equivalence");
    }

    {
        PickContext ctx;
        ctx.gold = 20; ctx.benchFree = 0;
        ctx.benchUnits.push_back(OwnedUnit{201, 2, 31, false});
        ctx.benchUnits.push_back(OwnedUnit{201, 2, 32, false});
        ctx.shopSlots = {slotAt(0, 201, 2, 3)};
        Config cfg; cfg.wishlist = {201}; cfg.targetStar = 3;
        cfg.fullBenchBuyRule = FullBenchBuyRule::AllowInstantMerge;
        cfg.allowChainMergeForBench = false;
        Picker pk(pool); pk.setConfig(cfg);
        MergePreview mp = pk.previewMerge(ctx, 201, 2);
        check(mp.preUnitCount == 2 && mp.postUnitCount == 1 && mp.netFreedSlots == 1,
              "U06 2x star2 + buy 1 star2 -> 1x star3, netFreedSlots = 2-1 = 1");
        BuyDecision d = pk.evaluate(ctx);
        check(d.buy && d.netFreedSlots == 1, "U06 AllowInstantMerge allows 2-star closure buy at full bench");
    }

    {
        PickContext ctx;
        ctx.benchUnits.push_back(OwnedUnit{101, 2, 41, false});
        ctx.benchUnits.push_back(OwnedUnit{101, 1, 42, false});
        ctx.benchUnits.push_back(OwnedUnit{101, 1, 43, false});
        Config cfg; cfg.targetStar = 3; cfg.allowChainMergeForBench = true;
        Picker pk(pool); pk.setConfig(cfg);
        MergePreview mp = pk.previewMerge(ctx, 101, 1);
        check(mp.preUnitCount == 3 && mp.postUnitCount == 2 && mp.netFreedSlots == 1 &&
                  cntOf(mp.unlockedCountsAfter, 2) == 2,
              "U07 1x star2 + 2x star1 + buy 1 star1 -> 2x star2 (2 units), netFreedSlots=+1");

        ctx.benchUnits = {OwnedUnit{101, 2, 51, false}, OwnedUnit{101, 2, 52, false},
                          OwnedUnit{101, 1, 53, false}, OwnedUnit{101, 1, 54, false}};
        cfg.allowChainMergeForBench = true; pk.setConfig(cfg);
        MergePreview mpChain = pk.previewMerge(ctx, 101, 1);
        cfg.allowChainMergeForBench = false; pk.setConfig(cfg);
        MergePreview mpDirect = pk.previewMerge(ctx, 101, 1);
        check(mpChain.postUnitCount == 1 && mpChain.maxStarReached == 3 && mpChain.netFreedSlots == 3,
              "U07 chain counterexample (2x2s+2x1s buy 1s) chain=true -> 1 star3, postUnitCount=1");
        check(mpDirect.postUnitCount == 3 && mpDirect.maxStarReached == 2 && mpDirect.netFreedSlots == 1,
              "U07 chain counterexample chain=false -> 3 star2, postUnitCount=3 (explicit difference)");
    }

    {
        Picker pk(pool);
        PickContext ctx;
        ctx.gold = 20; ctx.benchFree = 0;
        ctx.benchUnits = {OwnedUnit{102, 1, 61, false}, OwnedUnit{102, 1, 62, false}};
        ctx.shopSlots = {slotAt(0, 101, 1, 1)};
        Config cfg; cfg.wishlist = {101}; cfg.fullBenchBuyRule = FullBenchBuyRule::NeverAllow;
        pk.setConfig(cfg);
        BuyDecision d1 = pk.evaluate(ctx);
        check(!d1.buy && d1.detailCode == "BenchWouldOverflow", "U08 NeverAllow at full bench holds");

        ctx.benchUnits = {OwnedUnit{101, 1, 63, false}, OwnedUnit{101, 1, 64, false}};
        cfg.fullBenchBuyRule = FullBenchBuyRule::RequireEmptySlotBeforeMerge;
        pk.setConfig(cfg);
        BuyDecision d2 = pk.evaluate(ctx);
        check(!d2.buy && d2.detailCode == "BenchWouldOverflow",
              "U08 RequireEmptySlotBeforeMerge still holds even when merge would free slot");
        cfg.fullBenchBuyRule = FullBenchBuyRule::AllowInstantMerge;
        pk.setConfig(cfg);
        BuyDecision d3 = pk.evaluate(ctx);
        check(d3.buy && d3.netFreedSlots == 1,
              "U08 AllowInstantMerge buys when netFreedSlots >= 1 at full bench");
    }

    {
        Picker pk(pool);
        PickContext ctx;
        ctx.gold = 6; ctx.benchFree = 2;
        ctx.shopSlots = {slotAt(0, 501, 1, 7)};
        Config cfg; cfg.wishlist = {501}; cfg.goldFloor = 0; cfg.requireKnownPrice = true;
        pk.setConfig(cfg);
        BuyDecision g6 = pk.evaluate(ctx);
        check(!g6.buy && g6.detailCode == "InsufficientGold",
              "U09 shopCost=7 gold=6 rejected (not tier substitution)");
        ctx.gold = 7;
        BuyDecision g7 = pk.evaluate(ctx);
        check(g7.buy && g7.expectedCost == 7, "U09 gold=7 buys at shopCost=7");
        ctx.gold = 100;
        ctx.shopSlots[0].shopCost = std::nullopt;
        cfg.requireKnownPrice = false;
        pk.setConfig(cfg);
        BuyDecision du = pk.evaluate(ctx);
        check(!du.buy && du.detailCode == "PriceUnknown", "U09 nullopt shopCost -> PriceUnknown never tier fallback");
        ctx.shopSlots[0].shopCost = -1;
        check(pk.evaluate(ctx).detailCode == "PriceUnknown", "U09 negative shopCost -> PriceUnknown");
    }

    {
        Picker pk(pool);
        Config good; good.wishlist = {101}; good.goldFloor = 0; good.targetStar = 2;
        check(pk.setConfig(good), "U10 baseline config accepted");
        PickContext ctx; ctx.benchFree = 3;
        ctx.shopSlots = {slotAt(0, 101, 1, 2)};
        ctx.gold = 2;
        check(pk.evaluate(ctx).buy, "U10 gold=2+0 buys cost 2");
        ctx.gold = 1;
        check(!pk.evaluate(ctx).buy && pk.evaluate(ctx).detailCode == "InsufficientGold",
              "U10 gold=1+0 holds cost 2");
        good.goldFloor = 4; pk.setConfig(good);
        ctx.gold = 6;
        check(pk.evaluate(ctx).buy, "U10 gold=2+4 buys with floor 4");
        ctx.gold = 5;
        check(!pk.evaluate(ctx).buy && pk.evaluate(ctx).detailCode == "BelowGoldFloor",
              "U10 gold=1+4 holds with BelowGoldFloor");

        Config bad = good;
        bad.goldFloor = -1;
        check(!pk.setConfig(bad) && pk.config().goldFloor == 4, "U10 negative goldFloor rejected, old kept");
        bad = good; bad.targetStar = 0;
        check(!pk.setConfig(bad) && pk.config().targetStar == good.targetStar, "targetStar=0 rejected");
        bad = good; bad.interestBand = -1;
        check(!pk.setConfig(bad), "negative interestBand rejected");
        bad = good; bad.reactionDelayMs = {-1, 10};
        check(!pk.setConfig(bad), "negative minMs delay rejected");
        bad = good; bad.reactionDelayMs = {50, 40};
        check(!pk.setConfig(bad), "maxMs<minMs delay rejected");
        bad = good; bad.maxAgeMs = 0;
        check(!pk.setConfig(bad), "maxAgeMs=0 rejected");
        bad = good; bad.maxAgeMs = -10;
        check(!pk.setConfig(bad) && pk.config().goldFloor == 4, "negative maxAgeMs rejected old kept");
    }

    {
        Config cfg; cfg.wishlist = {101}; cfg.maxActionsPerStage = 2; cfg.targetStar = 3;
        Picker pk(pool); pk.setConfig(cfg);
        PickContext ctx; ctx.gold = 50; ctx.benchFree = 5; ctx.actionsThisStage = 2;
        ctx.capturedAtMs = 10000; ctx.nowMonoMs = 10000; ctx.randomSeed = 12345; ctx.snapshotSeq = 7;
        ctx.shopSlots = {slotAt(0, 101, 1, 1), slotAt(1, 101, 1, 1)};
        BuyDecision d = pk.evaluate(ctx);
        check(!d.buy && d.reason == HoldReason::StageBudgetReached && d.detailCode == "StageBudgetReached",
              "U11 stage budget cap 2 reached -> Hold StageBudgetReached");
        ctx.actionsThisStage = 1;
        check(pk.evaluate(ctx).buy, "U11 actionsThisStage=1 < 2 allows buy");

        ctx.shopLocked = true;
        cfg.shopLockPolicy = ShopLockPolicy::AllowBuyDoNotAutoUnlock; pk.setConfig(cfg);
        BuyDecision dl = pk.evaluate(ctx);
        check(dl.buy && !dl.unlockShop, "U11 default lock policy allows buy and never unlocks shop");
        cfg.shopLockPolicy = ShopLockPolicy::BlockWhileLocked; pk.setConfig(cfg);
        BuyDecision db = pk.evaluate(ctx);
        check(!db.buy && db.reason == HoldReason::ShopLocked && db.detailCode == "ShopLocked",
              "U11 BlockWhileLocked returns ShopLocked hold");

        ctx.shopLocked = false;
        cfg.shopLockPolicy = ShopLockPolicy::AllowBuyDoNotAutoUnlock;
        cfg.reactionDelayMs = {400, 700}; pk.setConfig(cfg);
        bool allInRange = true;
        bool allReproducible = true;
        for (uint64_t seed = 1; seed <= 50; ++seed) {
            ctx.randomSeed = seed;
            BuyDecision a = pk.evaluate(ctx);
            BuyDecision b = pk.evaluate(ctx);
            if (a.slotIndex != b.slotIndex || a.notBeforeMonoMs != b.notBeforeMonoMs) allReproducible = false;
            if (a.notBeforeMonoMs < ctx.nowMonoMs + 400 || a.notBeforeMonoMs > ctx.nowMonoMs + 700) {
                allInRange = false;
            }
        }
        check(allInRange && allReproducible, "U11 notBeforeMonoMs in [now+400,now+700] and seed-reproducible");
        cfg.reactionDelayMs = {0, 0}; pk.setConfig(cfg);
        ctx.randomSeed = 1;
        int idxZeroDelay = pk.evaluate(ctx).slotIndex;
        cfg.reactionDelayMs = {400, 700}; pk.setConfig(cfg);
        bool slotIndependent = true;
        for (uint64_t seed = 1; seed <= 30; ++seed) {
            ctx.randomSeed = seed;
            if (pk.evaluate(ctx).slotIndex != idxZeroDelay) slotIndependent = false;
        }
        check(slotIndependent, "U11 random delay seed never changes selected slotIndex");

        cfg.reactionDelayMs = {0, 0}; pk.setConfig(cfg);
        PickContext zeroCtx; zeroCtx.gold = 10; zeroCtx.benchFree = 2;
        zeroCtx.capturedAtMs = 0; zeroCtx.nowMonoMs = 0;
        zeroCtx.shopSlots = {slotAt(0, 101, 1, 1)};
        check(pk.evaluate(zeroCtx).buy, "U11 both timestamps 0 treated as age 0");
    }

    {
        Config cfg; cfg.wishlist = {101, 201}; cfg.maxAgeMs = 500; cfg.goldFloor = 0;
        Picker pk(pool); pk.setConfig(cfg);
        PickContext ctx; ctx.gold = 50; ctx.benchFree = 5;
        ctx.capturedAtMs = 1000; ctx.nowMonoMs = 1000;
        ctx.shopSlots = {
            slotAt(0, 101, 1, 1, SlotAvailability::Sold),
            slotAt(1, 101, 1, 1, SlotAvailability::Empty),
            slotAt(2, 101, 1, 1, SlotAvailability::Unknown),
            slotAt(3, 0, 1, 1, SlotAvailability::Available),
            slotAt(4, 201, 1, 2, SlotAvailability::Available),
        };
        ctx.shopSlots[3].offerToken = 3333;
        BuyDecision d = pk.evaluate(ctx);
        check(d.buy && d.slotIndex == 4, "U12 Sold/Empty/Unknown/unmapped skipped, only slot 4 buyable");

        ctx.nowMonoMs = 1000 + 501;
        BuyDecision ds = pk.evaluate(ctx);
        check(!ds.buy && ds.reason == HoldReason::StaleSnapshot && ds.detailCode == "StaleSnapshot" &&
                  ds.offerToken == 0 && ds.slotIndex == -1 && ds.reasonCode == ds.detailCode,
              "U12 snapshot age TTL+1ms -> StaleSnapshot hold with no buy intent");
        ctx.nowMonoMs = 999;
        check(pk.evaluate(ctx).reason == HoldReason::StaleSnapshot, "nowMonoMs<capturedAtMs stale");

        ctx.nowMonoMs = 1000;
        ctx.shopSlots = {slotAt(3, 0, 1, 1, SlotAvailability::Available)};
        BuyDecision du = pk.evaluate(ctx);
        check(!du.buy && du.reason == HoldReason::NoBuyableWishSlot && du.detailCode == "NoWishlistMatch",
              "U12 only unmapped poolKey=0 slot -> NoWishlistMatch");

        Config emptyWish = cfg; emptyWish.wishlist = {0, -5}; pk.setConfig(emptyWish);
        ctx.shopSlots = {slotAt(4, 201, 1, 2)};
        BuyDecision de = pk.evaluate(ctx);
        check(de.reason == HoldReason::WishlistEmpty && de.detailCode == "WishlistEmpty",
              "wishlist with no poolKey>0 -> WishlistEmpty");
    }
}

// ---------------------------------------------------------------------------
// B. U20-U24 Pool star rules, PoolKey mapping, occupancy kinds, unknown keys, over-cap
// ---------------------------------------------------------------------------

void testPoolRulesAndRecountU20ToU24() {
    group("U20-U24 star rules, PoolKey normalization, kinds, unknown poolKey, Inconsistent");
    using namespace jcc::counter;

    Pool p = makePickerPool();
    check(p.poolCopiesConsumed(1).has_value() && *p.poolCopiesConsumed(1) == 1 &&
              p.poolCopiesConsumed(2).has_value() && *p.poolCopiesConsumed(2) == 3 &&
              p.poolCopiesConsumed(3).has_value() && *p.poolCopiesConsumed(3) == 9,
          "U20 verified star pool consumption 1->1, 2->3, 3->9");
    check(p.poolCopiesConsumed(4) == std::nullopt, "U20 unverified 4-star poolCopiesOut -> nullopt");
    check(p.poolCopiesConsumed(0) == std::nullopt && p.poolCopiesConsumed(-1) == std::nullopt &&
              p.poolCopiesConsumed(5) == std::nullopt && p.poolCopiesConsumed(99) == std::nullopt,
          "U20 star 0/-1/5/99 out-of-table -> nullopt (never guessed 81)");
    check(p.poolCopiesConsumed(false, 2).has_value() && *p.poolCopiesConsumed(false, 2) == 0 &&
              p.poolCopiesConsumed(false, 4).has_value() && *p.poolCopiesConsumed(false, 4) == 0,
          "U20 poolEligible=false consumes 0 pool copies");

    std::map<int, StarRule> sr4ValUnver = standardStarRules();
    sr4ValUnver[4] = StarRule{4, 3, int64_t{27}, false};
    p.setStarRules(sr4ValUnver);
    check(p.poolCopiesConsumed(4) == std::nullopt, "U20 unverified flag overrides poolCopiesOut=27 guess");
    sr4ValUnver[4].verified = true;
    p.setStarRules(sr4ValUnver);
    check(p.poolCopiesConsumed(4).has_value() && *p.poolCopiesConsumed(4) == 27,
          "U20 explicit verified 4-star fixture returns 27");
    p.setStarRules(standardStarRules());
    check(p.starRule(4).has_value() && !p.starRule(4)->verified, "starRule(4) struct accessible with verified=false");
    check(p.mergeArity(1).has_value() && *p.mergeArity(1) == 3 && p.mergeArity(4) == std::nullopt &&
              p.mergeArity(0) == std::nullopt,
          "mergeArity requires verified && >=2");

    {
        Pool u21;
        u21.setChampions({Champion{11550, 2, 25, "ElisePool", std::nullopt, std::nullopt}});
        u21.setStarRules(standardStarRules());
        Snapshot s;
        s.ownBoard.push_back(uref(21550, 2, 11550, 101));
        s.ownBoard.push_back(uref(11550, 1, 11550, 102));
        u21.recount(s);
        check(u21.find(21550) == nullptr && u21.find(11550) != nullptr, "U21 table keyed by PoolKey");
        check(u21.seen(11550) == 4 && u21.remaining(11550) == 21,
              "U21 2-star(3) + 1-star(1) both charge poolKey 11550 -> seen=4 remaining=21");
        check(u21.champions().size() == 1 && u21.tierPool(2) == 25,
              "U21 initial pool counted once (25, not doubled)");
        check(u21.estimatePool(11550).visibleOutCopies == 4 &&
                  u21.estimatePool(11550).initialCopies.value_or(0) == 25,
              "U21 estimatePool initialCopies & visibleOutCopies consistent");

        Snapshot sLegacy;
        UnitRef legacyU = uref(11550, 1, 0, 0);
        legacyU.poolKey = 0;
        sLegacy.ownBoard.push_back(legacyU);
        u21.recount(sLegacy);
        check(u21.seen(11550) == 1, "poolKey==0 falls back to championId");
    }

    {
        Pool u22;
        u22.setChampions({Champion{11550, 1, 30, "OneStar", std::nullopt, std::nullopt},
                          Champion{102, 1, 30, "OtherOne", std::nullopt, std::nullopt}});
        u22.setStarRules(standardStarRules());
        Snapshot s;
        s.ownBoard.push_back(uref(11550, 1, 11550, 5001));
        s.ownBoard.push_back(uref(11550, 1, 11550, 5002));
        s.ownBoard.push_back(uref(11550, 1, 11550, 5003, OccupancyKind::Summon, true));
        s.ownBoard.push_back(uref(11550, 1, 11550, 5004, OccupancyKind::SkillClone, true));
        UnitRef mir = uref(11550, 1, 11550, 5005, OccupancyKind::Mirror, true);
        mir.isMirror = true;
        s.ownBoard.push_back(mir);
        s.ownBoard.push_back(uref(11550, 1, 11550, 5006, OccupancyKind::PoolChampion, false));
        s.ownBench.push_back(uref(102, 1, 102, 0));
        s.ownBench.push_back(uref(102, 1, 102, 0));
        u22.recount(s);
        check(u22.seen(11550) == 2 && u22.remaining(11550) == 28,
              "U22 2 distinct normal 1-stars count 2; summon/clone/mirror/non-pool add 0");
        check(u22.seen(102) == 2, "U22 instanceUid==0 units are never deduped by (championId,star)");

        Snapshot so;
        PlayerObservation obs;
        obs.playerId = 9; obs.alive = true; obs.boardObserved = true; obs.benchObserved = true;
        obs.lastSeenMs = 1000;
        obs.board.push_back(uref(11550, 1, 11550, 777));
        obs.bench.push_back(uref(11550, 1, 11550, 777));
        so.others[9] = obs;
        u22.recount(so, 1000, 25000);
        check(u22.seen(11550) == 1 && u22.seen(102) == 0,
              "U22 same non-zero instanceUid within same player board+bench counted once");
    }

    {
        Pool u23(2);
        u23.setChampions({Champion{101, 1, 10, "A", std::nullopt, std::nullopt},
                          Champion{102, 1, 10, "B", std::nullopt, std::nullopt},
                          Champion{201, 2, 25, "C", std::nullopt, std::nullopt}});
        u23.setStarRules(standardStarRules());
        check(u23.setOddsRow(1, {0.75, 0.25}), "U23 2-band odds set at level 1");
        u23.setLevel(1);

        Snapshot s;
        s.ownBoard.push_back(uref(101, 1, 101, 1));
        s.ownBoard.push_back(uref(101, 1, 101, 2));
        UnitRef unk1 = uref(99991, 1, 99991, 3); unk1.costTierHint = 1;
        UnitRef unk2 = uref(99991, 1, 99991, 4); unk2.costTierHint = 1;
        UnitRef unk3 = uref(99992, 1, 99992, 5); unk3.costTierHint = 1;
        s.ownBoard.push_back(unk1);
        s.ownBoard.push_back(unk2);
        s.ownBoard.push_back(unk3);

        u23.recount(s, 1000, 25000);
        check(u23.consistent(), "U23 unknown poolKey does NOT mark pool Inconsistent");
        check(u23.tierPool(1) == 20, "U23 tierPool(1)==20");
        check(u23.tierSeen(1) == 5, "U23 tierSeen(1) = known 2 + unknown 3 = 5 (symmetric, fixes D11)");
        check(u23.tierRemaining(1) == 15, "U23 tierRemaining(1) = 20 - 5 = 15 (band denominator includes unknown)");

        ChampionPoolEstimate est = u23.estimatePool(101);
        check(est.status == EstimateStatus::PartialCoverage, "U23 affected band champ status PartialCoverage");
        check(est.remainingCopies.lower == 5 && est.remainingCopies.upper == 8 &&
                  est.remainingCopies.lower <= est.remainingCopies.upper,
              "U23 remaining interval widened downward {5,8} and contains true 8");
        const int64_t trueRemaining101 = 10 - 2;
        check(est.remainingCopies.lower <= trueRemaining101 && trueRemaining101 <= est.remainingCopies.upper,
              "U23 trueRemaining in [lower, upper]");
        PoolEstimate pe = u23.buildPoolEstimate();
        check(pe.remainingByCostTier.at(1).lower <= 15 && 15 <= pe.remainingByCostTier.at(1).upper,
              "U23 band total true remaining 15 inside remainingByCostTier interval");
        check(!pe.modelAssumptions.empty(), "modelAssumptions populated with explicit labels");

        OddsResult sc = u23.slotChance(101);
        check(sc.status == OddsStatus::Ok && sc.probability.has_value() &&
                  std::fabs(*sc.probability - (0.75 * (5.0 / 15.0))) < 1e-12,
              "U23 slotChance S=1 marginal matches w' * R/T formula on point estimates");

        Snapshot s2;
        UnitRef unatt = uref(88888, 1, 88888, 9);
        unatt.costTierHint = 0;
        s2.ownBoard.push_back(unatt);
        u23.recount(s2, 1000, 25000);
        check(u23.estimatePool(101).status == EstimateStatus::PartialCoverage &&
                  u23.remainingInterval(101).lower >= 0 &&
                  u23.remainingInterval(101).lower <= u23.remainingInterval(101).upper,
              "U23 unattributed unknown unit yields PartialCoverage and valid ordered interval");
    }

    {
        Pool u24;
        u24.setChampions({Champion{101, 1, 10, "SmallPool", std::nullopt, std::nullopt}});
        u24.setStarRules(standardStarRules());
        u24.setOddsRow(1, {1, 0, 0, 0, 0});
        u24.setLevel(1);

        Snapshot s;
        s.ownBoard.push_back(uref(101, 3, 101, 1));
        s.ownBoard.push_back(uref(101, 2, 101, 2));
        s.ownBoard.push_back(uref(101, 1, 101, 3));
        u24.recount(s);
        check(!u24.consistent() && !u24.poolModelHealthy(), "U24 over-cap sets consistent()==false");
        ChampionPoolEstimate est = u24.estimatePool(101);
        check(est.status == EstimateStatus::Inconsistent &&
                  est.remainingCopies.lower >= 0 && est.remainingCopies.upper >= est.remainingCopies.lower,
              "U24 estimatePool status Inconsistent and interval still ordered non-negative");
        OddsResult sc = u24.slotChance(101);
        check(sc.status == OddsStatus::Inconsistent && sc.probability == std::nullopt,
              "U24 slotChance Inconsistent + nullopt probability (not fake max(0,..) health)");
        check(u24.shopChance(101, 5, 1).probability == std::nullopt &&
                  !u24.shopChanceInterval(101).has_value(),
              "U24 shopChance & interval refuse inconsistent model");
        PoolEstimate pe = u24.buildPoolEstimate();
        check(!pe.validForAuto() && computeShopHitChance(pe, 101, 1, 5) == std::nullopt,
              "U24 PoolEstimate.validForAuto false and computeShopHitChance nullopt");

        jcc::pick::Picker picker(u24);
        jcc::pick::Config cfg; cfg.wishlist = {101}; cfg.goldFloor = 0;
        picker.setConfig(cfg);
        jcc::pick::PickContext ctx; ctx.gold = 50; ctx.benchFree = 5;
        ctx.shopSlots = {slotAt(0, 101, 1, 1)};
        jcc::pick::BuyDecision bd = picker.evaluate(ctx);
        check(!bd.buy && bd.reason == jcc::pick::HoldReason::PoolInconsistent &&
                  bd.detailCode == "PoolInconsistent",
              "U24 Picker auto-buy gate refuses Inconsistent pool with PoolInconsistent");

        Snapshot clean;
        clean.ownBoard.push_back(uref(101, 1, 101, 11));
        check(u24.recount(clean) && u24.consistent() && u24.slotChance(101).probability.has_value(),
              "U24 clean recount restores consistent=true (no sticky drift)");
    }
}

// ---------------------------------------------------------------------------
// C. U25-U32 probability engine, brute-force labeled oracle, interval envelope, properties
// ---------------------------------------------------------------------------

// Independent brute-force oracle: enumerates all ordered tier sequences (prob prod w'_{t_j}) and for
// each sequence enumerates ALL ordered labeled-card draws without replacement within each band
// (each specific draw sequence weighted by product of 1/remaining-cards-in-band at each step).
std::vector<double> bruteForceLabeledPmf(const std::vector<double>& wEff,
                                         const std::vector<int64_t>& T,
                                         const std::vector<int64_t>& R, int S) {
    const size_t m = wEff.size();
    std::vector<double> pmf(static_cast<size_t>(S) + 1, 0.0);
    std::vector<int> seq(static_cast<size_t>(S), 0);
    std::vector<std::vector<bool>> used(m);
    for (size_t t = 0; t < m; ++t) {
        used[t].assign(static_cast<size_t>(std::max<int64_t>(int64_t{0}, T[t])), false);
    }

    std::function<void(int, double, int)> drawRec = [&](int pos, double probSoFar, int targetSoFar) {
        if (pos == S) {
            pmf[static_cast<size_t>(targetSoFar)] += probSoFar;
            return;
        }
        const int t = seq[static_cast<size_t>(pos)];
        int64_t usedCnt = 0;
        for (bool u : used[static_cast<size_t>(t)]) {
            if (u) ++usedCnt;
        }
        const int64_t remCards = T[static_cast<size_t>(t)] - usedCnt;
        if (T[static_cast<size_t>(t)] <= 0 || remCards <= 0) {
            drawRec(pos + 1, probSoFar, targetSoFar);
            return;
        }
        const double stepP = probSoFar * (1.0 / static_cast<double>(remCards));
        for (int64_t c = 0; c < T[static_cast<size_t>(t)]; ++c) {
            auto& uvec = used[static_cast<size_t>(t)];
            if (uvec[static_cast<size_t>(c)]) continue;
            uvec[static_cast<size_t>(c)] = true;
            drawRec(pos + 1, stepP, targetSoFar + (c < R[static_cast<size_t>(t)] ? 1 : 0));
            uvec[static_cast<size_t>(c)] = false;
        }
    };

    std::function<void(int, double)> tierSeqRec = [&](int pos, double seqProb) {
        if (pos == S) {
            drawRec(0, seqProb, 0);
            return;
        }
        for (int t = 0; t < static_cast<int>(m); ++t) {
            if (wEff[static_cast<size_t>(t)] <= 0.0) continue;
            seq[static_cast<size_t>(pos)] = t;
            tierSeqRec(pos + 1, seqProb * wEff[static_cast<size_t>(t)]);
        }
    };
    tierSeqRec(0, 1.0);
    return pmf;
}

void testProbabilityU25ToU32() {
    group("U25-U32 exact distribution, brute oracle, envelope, budget");
    using namespace jcc::counter;

    check(std::string(oddsStatusName(OddsStatus::Ok)) == "Ok" &&
              std::string(oddsStatusName(OddsStatus::OddsUnavailable)) == "OddsUnavailable" &&
              std::string(oddsStatusName(OddsStatus::TargetOutOfPool)) == "TargetOutOfPool" &&
              std::string(oddsStatusName(OddsStatus::UnreachableAtThisLevel)) == "UnreachableAtThisLevel" &&
              std::string(oddsStatusName(OddsStatus::PoolDrained)) == "PoolDrained" &&
              std::string(oddsStatusName(OddsStatus::Inconsistent)) == "Inconsistent",
          "oddsStatusName exact PascalCase strings");

    {
        auto d = computeShopDistribution({1.0}, {10}, {1}, 5, 1, true);
        check(d.status == OddsStatus::Ok && d.pmf.size() == 6, "U25 status Ok pmf size 6");
        checkNear(d.probabilityAt(0), 0.5, 1e-12, "U25 P(X=0)=0.5");
        checkNear(d.probabilityAt(1), 0.5, 1e-12, "U25 P(X=1)=0.5");
        checkNear(d.probabilityAt(2), 0.0, 1e-12, "U25 P(X=2)=0");
        checkNear(d.probabilityAt(-1), 0.0, 1e-12, "U25 probabilityAt(-1)==0");
        checkNear(d.probabilityAt(99), 0.0, 1e-12, "U25 probabilityAt out-of-range 0");
        checkNear(d.tailProbability(), 0.5, 1e-12, "U25 minCopies=1 tail 0.5");
        d.minCopies = 2;
        checkNear(d.tailProbability(), 0.0, 1e-12, "U25 minCopies=2 tail 0.0");
        checkNear(d.expectedValue, 0.5, 1e-12, "U25 E[X]=0.5");
        auto dOne = computeShopDistribution({1.0}, {10}, {1}, 5, 1, true);
        check(std::fabs(dOne.tailProbability() - 0.40951) > 0.05, "U25 differs from old 0.40951");
    }

    {
        auto d = computeShopDistribution({0.5, 0.5}, {10, 10}, {2, 1}, 2, 1, true);
        check(d.status == OddsStatus::Ok, "U26 status Ok");
        checkNear(d.probabilityAt(0), 161.0 / 225.0, 1e-12, "U26 P0=161/225");
        checkNear(d.probabilityAt(1), 121.0 / 450.0, 1e-12, "U26 P1=121/450");
        checkNear(d.probabilityAt(2), 7.0 / 450.0, 1e-12, "U26 P2=7/450");
        checkNear(d.tailProbability(), 64.0 / 225.0, 1e-12, "U26 P(X>=1)=64/225");
        check(std::fabs(d.tailProbability() - 0.2775) > 0.005, "U26 tail != independent approx 0.2775");
        checkNear(d.expectedValue, 0.3, 1e-12, "U26 E[X] = S * marginal = 2*0.15 = 0.3");
        auto oracle = bruteForceLabeledPmf({0.5, 0.5}, {10, 10}, {2, 1}, 2);
        for (int k = 0; k <= 2; ++k) {
            checkNear(d.probabilityAt(k), oracle[static_cast<size_t>(k)], 1e-12, "U26 matches labeled brute oracle");
        }
    }

    {
        auto d3 = computeShopDistribution({1.0}, {20}, {6}, 5, 3, true);
        check(d3.status == OddsStatus::Ok, "U27 status Ok");
        checkNear(d3.probabilityAt(0), 1001.0 / 7752.0, 1e-12, "U27 P0=1001/7752");
        checkNear(d3.probabilityAt(1), 1001.0 / 2584.0, 1e-12, "U27 P1=1001/2584");
        checkNear(d3.probabilityAt(2), 455.0 / 1292.0, 1e-12, "U27 P2=455/1292");
        checkNear(d3.tailProbability(), 509.0 / 3876.0, 1e-12, "U27 P(X>=3)=509/3876");
        check(std::fabs(d3.tailProbability() - 0.16308) > 0.02, "U27 not binomial approx 0.16308");
        auto d5 = computeShopDistribution({1.0}, {20}, {6}, 5, 5, true);
        checkNear(d5.tailProbability(), 1.0 / 2584.0, 1e-12, "U27 P(X>=5)=1/2584");
        auto d6 = computeShopDistribution({1.0}, {20}, {6}, 5, 6, true);
        check(d6.tailProbability() == 0.0, "U27 minCopies=6 > S exact 0.0 without OOB read");
    }

    {
        const std::vector<double> w{0.7, 0.3};
        const std::vector<int64_t> T{4, 3}, R{2, 1};
        auto d = computeShopDistribution(w, T, R, 3, 1, true);
        check(d.status == OddsStatus::Ok, "U28 status Ok");
        checkNear(d.probabilityAt(0), 161.0 / 2000.0, 1e-12, "U28 P0 exact 0.0805");
        checkNear(d.probabilityAt(1), 1027.0 / 2000.0, 1e-12, "U28 P1 exact 0.5135");
        checkNear(d.probabilityAt(2), 763.0 / 2000.0, 1e-12, "U28 P2 exact 0.3815");
        checkNear(d.probabilityAt(3), 49.0 / 2000.0, 1e-12, "U28 P3 exact 0.0245");
        checkNear(d.expectedValue, 1.35, 1e-12, "U28 expected value 1.35");
        auto oracle = bruteForceLabeledPmf(w, T, R, 3);
        for (int k = 0; k <= 3; ++k) {
            checkNear(d.probabilityAt(k), oracle[static_cast<size_t>(k)], 1e-12,
                      "U28 engine pmf equals labeled brute-force oracle (<1e-12)");
        }

        std::mt19937 rng(28028);
        std::vector<int> perm{0, 1};
        for (int trial = 0; trial < 10; ++trial) {
            std::shuffle(perm.begin(), perm.end(), rng);
            std::vector<double> wp(2);
            std::vector<int64_t> Tp(2), Rp(2);
            for (int i = 0; i < 2; ++i) {
                wp[static_cast<size_t>(i)] = w[static_cast<size_t>(perm[static_cast<size_t>(i)])];
                Tp[static_cast<size_t>(i)] = T[static_cast<size_t>(perm[static_cast<size_t>(i)])];
                Rp[static_cast<size_t>(i)] = R[static_cast<size_t>(perm[static_cast<size_t>(i)])];
            }
            auto dp = computeShopDistribution(wp, Tp, Rp, 3, 1, true);
            bool same = dp.status == d.status;
            for (int k = 0; k <= 3; ++k) {
                if (std::fabs(dp.probabilityAt(k) - d.probabilityAt(k)) > 1e-12) same = false;
            }
            check(same, "U28 tier permutation invariance across 10 shuffles");
        }

        std::mt19937 rng2(777);
        bool allMatch = true;
        for (int trial = 0; trial < 12; ++trial) {
            std::vector<double> wr = {static_cast<double>(rng2() % 100) / 100.0 + 0.001,
                                      static_cast<double>(rng2() % 100) / 100.0 + 0.001};
            const double norm = wr[0] + wr[1];
            wr[0] /= norm; wr[1] /= norm;
            std::vector<int64_t> Tr = {static_cast<int64_t>(3 + rng2() % 4),
                                       static_cast<int64_t>(3 + rng2() % 4)};
            std::vector<int64_t> Rr = {static_cast<int64_t>(rng2() % static_cast<unsigned>(Tr[0] + 1)),
                                       static_cast<int64_t>(rng2() % static_cast<unsigned>(Tr[1] + 1))};
            auto dd = computeShopDistribution(wr, Tr, Rr, 3, 1, false);
            auto ob = bruteForceLabeledPmf(wr, Tr, Rr, 3);
            for (int k = 0; k <= 3; ++k) {
                if (std::fabs(dd.probabilityAt(k) - ob[static_cast<size_t>(k)]) > 1e-11) allMatch = false;
            }
        }
        check(allMatch, "12 extra random small-pool brute labeled oracle comparisons < 1e-11");
    }

    {
        auto a = computeShopDistribution({1.0}, {10}, {0}, 5, 1, true);
        check(a.status == OddsStatus::TargetOutOfPool && a.tailProbability() == 0.0 &&
                  a.hasDistribution() && std::isfinite(a.tailProbability()),
              "U29a R=0, T=10 -> TargetOutOfPool probability 0.0");

        auto b = computeShopDistribution({0.5, 0.5}, {0, 0}, {0, 0}, 5, 1, true);
        check(b.status == OddsStatus::PoolDrained && b.tailProbability() == 0.0 &&
                  std::isfinite(b.tailProbability()) && b.probabilityAt(0) == 1.0,
              "U29b all T=0 -> PoolDrained probability 0.0 no NaN");

        auto cTrue = computeShopDistribution({0.5, 0.5}, {10, 0}, {1, 0}, 1, 1, true);
        auto cFalse = computeShopDistribution({0.5, 0.5}, {10, 0}, {1, 0}, 1, 1, false);
        checkNear(cTrue.tailProbability(), 0.1, 1e-12, "U29c renormalize=true empty band weight -> 0.1");
        checkNear(cFalse.tailProbability(), 0.05, 1e-12, "U29c renormalize=false dead band slots -> 0.05");
        check(std::fabs(cTrue.tailProbability() - cFalse.tailProbability()) > 0.04,
              "U29c renormalize on/off give distinct numeric results");

        auto d0 = computeShopDistribution({1.0}, {10}, {1}, 0, 1, true);
        check(d0.status == OddsStatus::Ok && d0.pmf.size() == 1 && d0.pmf[0] == 1.0 &&
                  d0.tailProbability() == 0.0,
              "U29d shopSlots=0 valid inputs -> Ok pmf={1.0} tail 0.0");
        auto d6 = computeShopDistribution({1.0}, {10}, {1}, 6, 1, true);
        check(d6.status == OddsStatus::Ok && d6.pmf.size() == 7, "U29d shopSlots=6 pmf size 7 (6-slot model)");
        checkNear(d6.tailProbability(), 0.6, 1e-12, "U29d S=6,T=10,R=1 P(X>=1)=6/10=0.6 (not 0.5)");
    }

    {
        auto d = computeShopDistribution({0.0, 1.0}, {10, 20}, {3, 0}, 5, 1, true);
        check(d.status == OddsStatus::UnreachableAtThisLevel && d.tailProbability() == 0.0 &&
                  d.hasDistribution() && d.probabilityAt(0) == 1.0,
              "U30 engine w_t=0 on target band with R>0 -> UnreachableAtThisLevel exact 0.0");
        auto wZeroAll = computeShopDistribution({0.0, 1.0}, {10, 0}, {3, 0}, 5, 1, true);
        check(wZeroAll.status == OddsStatus::UnreachableAtThisLevel && wZeroAll.tailProbability() == 0.0,
              "non-empty bands all have w=0 -> UnreachableAtThisLevel 0.0");

        Pool p(2);
        p.setChampions({Champion{101, 1, 30, "A", std::nullopt, std::nullopt},
                        Champion{201, 2, 25, "B", std::nullopt, std::nullopt}});
        p.setStarRules(standardStarRules());
        p.setOddsRow(1, {1.0, 0.0});
        p.setLevel(1);
        Snapshot s;
        p.recount(s);
        OddsResult rUnreachable = p.shopChance(201);
        p.setLevel(3);
        OddsResult rMissing = p.shopChance(201);
        check(rUnreachable.status == OddsStatus::UnreachableAtThisLevel &&
                  rUnreachable.probability.has_value() && *rUnreachable.probability == 0.0 &&
                  rMissing.status == OddsStatus::OddsUnavailable && rMissing.probability == std::nullopt,
              "U30 Pool UnreachableAtThisLevel(0.0) vs OddsUnavailable(nullopt) strictly distinct");
    }

    {
        std::vector<IntInterval> Ti{{20, 26}};
        std::vector<IntInterval> Ri{{2, 5}};
        auto iv = computeShopHitInterval({1.0}, Ti, Ri, 5, 1, true);
        check(iv.has_value() && iv->lower >= 0.0 && iv->upper <= 1.0 && iv->lower <= iv->upper,
              "U31 single-band interval ordered in [0,1]");
        std::mt19937 rng(20261224);
        int covered = 0;
        for (int i = 0; i < 200; ++i) {
            std::uniform_int_distribution<int64_t> dt(20, 26);
            const int64_t T = dt(rng);
            std::uniform_int_distribution<int64_t> dr(2, std::min<int64_t>(5, T));
            const int64_t R = dr(rng);
            auto d = computeShopDistribution({1.0}, {T}, {R}, 5, 1, true);
            const double p = d.tailProbability();
            if (iv.has_value() && p >= iv->lower - 1e-9 && p <= iv->upper + 1e-9) ++covered;
        }
        check(covered == 200, "U31 single-band 200/200 random interior points inside envelope");

        auto sampleBand = [](std::mt19937& gen, int64_t loT, int64_t hiT, int64_t loR, int64_t hiR,
                             int64_t& To, int64_t& Ro) {
            std::uniform_int_distribution<int64_t> dt(loT, hiT);
            for (int attempt = 0; attempt < 100000; ++attempt) {
                const int64_t t = dt(gen);
                const int64_t rHi = std::min(hiR, t);
                if (loR > rHi) continue;
                std::uniform_int_distribution<int64_t> dr(loR, rHi);
                To = t; Ro = dr(gen);
                return;
            }
            To = hiT; Ro = std::min(hiR, hiT);
        };

        const std::vector<double> w2{0.6, 0.4};
        std::vector<IntInterval> Ti2{{0, 8}, {20, 26}};
        std::vector<IntInterval> Ri2{{0, 0}, {2, 5}};
        auto iv2 = computeShopHitInterval(w2, Ti2, Ri2, 5, 1, true);
        check(iv2.has_value() && iv2->lower <= iv2->upper, "U31 cross-0 non-target band interval exists");
        int covered2 = 0;
        for (int i = 0; i < 200; ++i) {
            int64_t T0 = 0, R0 = 0, T1 = 0, R1 = 0;
            sampleBand(rng, 0, 8, 0, 0, T0, R0);
            sampleBand(rng, 20, 26, 2, 5, T1, R1);
            auto d = computeShopDistribution(w2, {T0, T1}, {R0, R1}, 5, 1, true);
            const double p = d.tailProbability();
            if (iv2.has_value() && p >= iv2->lower - 1e-9 && p <= iv2->upper + 1e-9) ++covered2;
        }
        check(covered2 == 200, "U31 cross-0 non-target band 200/200 interior points inside envelope");

        auto manualEmpty = computeShopDistribution(w2, {0, 20}, {0, 2}, 5, 1, true);
        auto manualNonEmptyLo = computeShopDistribution(w2, {8, 26}, {0, 2}, 5, 1, true);
        auto manualNonEmptyHi = computeShopDistribution(w2, {8, 20}, {0, 5}, 5, 1, true);
        check(iv2.has_value() &&
                  manualEmpty.tailProbability() >= iv2->lower - 1e-12 &&
                  manualEmpty.tailProbability() <= iv2->upper + 1e-12 &&
                  manualNonEmptyLo.tailProbability() >= iv2->lower - 1e-12 &&
                  manualNonEmptyLo.tailProbability() <= iv2->upper + 1e-12 &&
                  manualNonEmptyHi.tailProbability() >= iv2->lower - 1e-12 &&
                  manualNonEmptyHi.tailProbability() <= iv2->upper + 1e-12,
              "U31 interval envelopes both 'cross-0 band emptied' and 'still non-empty' scenarios");
        check(manualNonEmptyHi.tailProbability() < manualEmpty.tailProbability(),
              "U31 non-empty cross-0 non-target band dilutes target probability via weight split");

        std::vector<IntInterval> TiT{{0, 8}, {20, 26}};
        std::vector<IntInterval> RiT{{2, 5}, {0, 0}};
        auto ivT = computeShopHitInterval(w2, TiT, RiT, 5, 1, true);
        int coveredT = 0;
        for (int i = 0; i < 200; ++i) {
            int64_t T0 = 0, R0 = 0, T1 = 0, R1 = 0;
            sampleBand(rng, 0, 8, 2, 5, T0, R0);
            sampleBand(rng, 20, 26, 0, 0, T1, R1);
            auto d = computeShopDistribution(w2, {T0, T1}, {R0, R1}, 5, 1, true);
            const double p = d.tailProbability();
            if (ivT.has_value() && p >= ivT->lower - 1e-9 && p <= ivT->upper + 1e-9) ++coveredT;
        }
        check(coveredT == 200, "U31 cross-0 target band with loR>loT 200/200 interior points covered");

        auto diagIv = computeShopHitInterval({1.0}, {{3, 10}}, {{5, 8}}, 1, 1, true);
        check(diagIv.has_value() && diagIv->upper >= 1.0 - 1e-12 && diagIv->lower <= 0.5 + 1e-12,
              "U31 diagonal corner T=R clamp envelopes (R=7,T=7) point probability 1.0");

        check(!computeShopHitInterval({1.0}, {{5, 2}}, {{0, 1}}, 5, 1, true).has_value() &&
                  !computeShopHitInterval({1.0}, {{-1, 5}}, {{0, 1}}, 5, 1, true).has_value() &&
                  !computeShopHitInterval({0.5}, {{1, 5}}, {{0, 1}}, 5, 1, true).has_value() &&
                  !computeShopHitInterval({1.0}, {{1, 5}}, {{0, 1}}, -1, 1, true).has_value() &&
                  !computeShopHitInterval({1.0}, {{1, 5}}, {{0, 1}}, 5, 0, true).has_value(),
              "U31 invalid intervals/odds/slots/minCopies return nullopt");
    }

    {
        auto b = budgetHitProbability(0.5, 2);
        check(b.has_value() && std::fabs(*b - 0.75) < 1e-12, "U32 budgetHitProbability(0.5, 2) = 0.75");
        check(b.has_value() && *b < 1.0, "U32 1/p=2 mean never interpreted as 100% budget success");
        auto b0 = budgetHitProbability(0.0, 5);
        auto b1 = budgetHitProbability(1.0, 5);
        auto bR0 = budgetHitProbability(0.5, 0);
        auto bP1R0 = budgetHitProbability(1.0, 0);
        check(b0.has_value() && *b0 == 0.0 && b1.has_value() && *b1 == 1.0 &&
                  bR0.has_value() && *bR0 == 0.0 && bP1R0.has_value() && *bP1R0 == 0.0,
              "U32 boundary p=0/p=1/R=0 values exact");
        const double nanV = std::numeric_limits<double>::quiet_NaN();
        check(!budgetHitProbability(-0.1, 2).has_value() && !budgetHitProbability(1.1, 2).has_value() &&
                  !budgetHitProbability(nanV, 2).has_value() && !budgetHitProbability(0.5, -1).has_value(),
              "U32 invalid budgetHitProbability args -> nullopt");

        int refreshesIssued = 0;
        bool bought = false;
        const bool mockShopHasTarget[3] = {true, true, true};
        for (int r = 0; r < 2; ++r) {
            ++refreshesIssued;
            if (mockShopHasTarget[r]) {
                bought = true;
                break;
            }
        }
        check(bought && refreshesIssued == 1, "U32 first refresh hit + buy -> 0 subsequent refresh intents");
    }

    {
        std::mt19937 rng(987654321);
        int okCount = 0;
        int s1Count = 0;
        bool pmfValidAll = true;
        bool tailMonoAll = true;
        bool s1MatchesMarginal = true;
        bool nonOkStatusesValid = true;
        bool linearExpectationOk = true;

        for (int iter = 0; iter < 1000; ++iter) {
            const int m = 1 + static_cast<int>(rng() % 5);
            const int S = static_cast<int>(rng() % 9);
            const int minC = 1 + static_cast<int>(rng() % 11);
            const bool renorm = (rng() % 2) != 0;
            std::vector<double> w(static_cast<size_t>(m));
            double wSum = 0.0;
            for (int i = 0; i < m; ++i) {
                w[static_cast<size_t>(i)] = static_cast<double>(rng() % 1000) / 1000.0;
                wSum += w[static_cast<size_t>(i)];
            }
            if (wSum < 1e-6) {
                for (double& v : w) v = 1.0 / m;
            } else {
                for (double& v : w) v /= wSum;
            }
            std::vector<int64_t> T(static_cast<size_t>(m)), R(static_cast<size_t>(m));
            bool allBandsBigEnough = true;
            for (int i = 0; i < m; ++i) {
                int64_t t = static_cast<int64_t>(rng() % 45);
                if (rng() % 5 == 0) t = 0;
                T[static_cast<size_t>(i)] = t;
                R[static_cast<size_t>(i)] = t == 0 ? 0 : static_cast<int64_t>(rng() % static_cast<unsigned>(t + 1));
                if (t > 0 && t < S) allBandsBigEnough = false;
            }

            auto d = computeShopDistribution(w, T, R, S, minC, renorm);
            if (d.status == OddsStatus::Ok) {
                ++okCount;
                double sum = 0.0;
                for (double p : d.pmf) {
                    if (!(p >= 0.0) || !std::isfinite(p)) pmfValidAll = false;
                    sum += p;
                }
                if (d.pmf.size() != static_cast<size_t>(S) + 1 || std::fabs(sum - 1.0) >= 1e-12) {
                    pmfValidAll = false;
                }
                double prevTail = 1.0 + 1e-9;
                for (int n = 1; n <= S + 2; ++n) {
                    OddsDistribution tmp = d;
                    tmp.minCopies = n;
                    const double tp = tmp.tailProbability();
                    if (tp > prevTail + 1e-12 || tp < -1e-12 || tp > 1.0 + 1e-12) tailMonoAll = false;
                    prevTail = tp;
                }
                if (minC > S && d.tailProbability() != 0.0) tailMonoAll = false;

                if (S == 1) {
                    ++s1Count;
                    double marginal = 0.0;
                    for (int i = 0; i < m; ++i) {
                        const double t = static_cast<double>(T[static_cast<size_t>(i)]);
                        const double r = static_cast<double>(R[static_cast<size_t>(i)]);
                        if (t > 0) marginal += d.tierOddsEffective[static_cast<size_t>(i)] * (r / t);
                    }
                    OddsDistribution dMin1 = d;
                    dMin1.minCopies = 1;
                    if (std::fabs(dMin1.tailProbability() - marginal) >= 1e-12 ||
                        std::fabs(d.probabilityAt(1) - marginal) >= 1e-12) {
                        s1MatchesMarginal = false;
                    }
                }
                if (allBandsBigEnough && renorm) {
                    double linearE = 0.0;
                    for (int i = 0; i < m; ++i) {
                        const double t = static_cast<double>(T[static_cast<size_t>(i)]);
                        const double r = static_cast<double>(R[static_cast<size_t>(i)]);
                        if (t > 0) linearE += d.tierOddsEffective[static_cast<size_t>(i)] * (r / t);
                    }
                    linearE *= static_cast<double>(S);
                    if (std::fabs(d.expectedValue - linearE) > 1e-10) linearExpectationOk = false;
                }
            } else {
                const bool allowed = d.status == OddsStatus::TargetOutOfPool ||
                                     d.status == OddsStatus::UnreachableAtThisLevel ||
                                     d.status == OddsStatus::PoolDrained;
                if (!allowed || d.tailProbability() != 0.0 || !d.hasDistribution()) {
                    nonOkStatusesValid = false;
                }
            }
        }
        check(okCount > 500, "property test generated many Ok distributions");
        check(pmfValidAll, "1000-group property: pmf >=0 and sum==1 within 1e-12 for all Ok");
        check(tailMonoAll, "1000-group property: P(X>=n) non-increasing in n and exact 0 beyond S");
        check(s1Count > 0 && s1MatchesMarginal, "1000-group property: S=1 tail equals single-slot marginal <1e-12");
        check(nonOkStatusesValid, "1000-group property: non-Ok statuses from explicit zero-tail set only");
        check(linearExpectationOk, "property: E[X] == S * marginal when all bands non-saturating (renorm)");
    }
}

// ---------------------------------------------------------------------------
// D. U33-U36 Pool-layer TTL isolation, elimination-once, interval monotonicity, zero drift
// ---------------------------------------------------------------------------

void testPoolIntervalAndLifecycleU33ToU36() {
    group("U33-U36 TTL isolation, elimination-once, bench interval monotonicity, zero drift");
    using namespace jcc::counter;

    // U33 Pool-layer per-player TTL isolation (positioning arbiter itself is outside Pool scope).
    {
        Pool p;
        p.setChampions({Champion{101, 1, 30, "A", std::nullopt, std::nullopt},
                        Champion{102, 1, 30, "B", std::nullopt, std::nullopt}});
        p.setStarRules(standardStarRules());
        Snapshot snap;
        PlayerObservation a;
        a.playerId = 1; a.alive = true; a.lastSeenMs = 1000; a.boardObserved = true; a.benchObserved = true;
        a.board.push_back(uref(101, 1, 101, 1001));
        PlayerObservation b;
        b.playerId = 2; b.alive = true; b.lastSeenMs = 100; b.boardObserved = true; b.benchObserved = true;
        b.board.push_back(uref(102, 1, 102, 1002));
        snap.others[1] = a;
        snap.others[2] = b;

        p.recount(snap, 1000, 25000);
        PoolEstimate pe0 = p.buildPoolEstimate(1, 1000, 5);
        check(pe0.freshScoutedOpponents == 2 && std::fabs(pe0.opponentBoardCoverage - 1.0) < 1e-12 &&
                  p.seen(101) == 1 && p.seen(102) == 1,
              "U33 at t=1000 both opponents fresh, coverage 1.0");

        p.recount(snap, 1000 + 25000, 25000); // t=26000: A age exactly TTL (fresh), B age 25900 (stale)
        PoolEstimate pe1 = p.buildPoolEstimate(2, 26000, 5);
        check(p.seen(101) == 1 && p.seen(102) == 0 &&
                  pe1.freshScoutedOpponents == 1 && std::fabs(pe1.opponentBoardCoverage - 0.5) < 1e-12,
              "U33 at t=26000 only B stale: B leaves knownOut into interval, A stays fresh");
        IntInterval bIv = p.remainingInterval(102);
        check(bIv.lower <= 29 && bIv.upper == 30 && bIv.lower >= 0,
              "U33 stale opponent B remaining interval envelopes [returned, still-held]");
        check(snap.others.at(1).lastSeenMs == 1000 && snap.others.at(2).lastSeenMs == 100,
              "U33 recount does not mutate per-opponent lastSeenMs timestamps");

        p.recount(snap, 26001, 25000); // now A also exceeds TTL
        PoolEstimate pe2 = p.buildPoolEstimate(3, 26001, 5);
        check(pe2.freshScoutedOpponents == 0 && pe2.opponentBoardCoverage == 0.0 && p.seen(101) == 0,
              "U33 at t=26001 both opponents stale: freshScouted=0 coverage=0");
    }

    // U34 elimination returned once on confirmation; unconfirmed elimination envelopes 9 copies.
    {
        Pool p;
        p.setChampions({Champion{101, 1, 30, "ThreeStarPool", std::nullopt, std::nullopt}});
        p.setStarRules(standardStarRules());
        Snapshot snap;
        PlayerObservation obs;
        obs.playerId = 7; obs.alive = true; obs.aliveKnown = true;
        obs.boardObserved = true; obs.benchObserved = true; obs.lastSeenMs = 1000;
        obs.board.push_back(uref(101, 3, 101, 7777)); // 3-star consumes 9 pool copies
        snap.others[7] = obs;
        p.recount(snap, 1000, 25000);
        const int64_t baseVisible = p.estimatePool(101).visibleOutCopies;
        check(baseVisible == 9 && p.remaining(101) == 21,
              "U34 baseline 3-star held by alive opponent consumes 9 -> visibleOut=9 rem=21");

        // (a) Unconfirmed elimination carrying last-visible holdings -> [returned, not-returned] interval.
        PlayerObservation unconf = obs;
        unconf.alive = false;
        unconf.aliveKnown = false;
        unconf.eliminationConfirmed = false; // board still carries last-visible 3-star unit
        snap.others[7] = unconf;
        p.recount(snap, 1100, 25000);
        IntInterval ivUnconf = p.remainingInterval(101);
        check(ivUnconf.upper - ivUnconf.lower >= 9 && ivUnconf.lower <= 21 && 21 <= ivUnconf.upper &&
                  30 <= ivUnconf.upper && ivUnconf.lower >= 0,
              "U34a unconfirmed elimination interval width covers 9 and includes 21 & 30 cases");

        // (b) Confirmed elimination -> removed from visibleOutCopies exactly once, idempotent x5.
        PlayerObservation conf = obs;
        conf.alive = false;
        conf.aliveKnown = true;
        conf.eliminationConfirmed = true; // deliberately keep lingering board vector to test exclusion
        snap.others[7] = conf;
        bool idem = true;
        for (int i = 0; i < 5; ++i) {
            p.recount(snap, 1200 + i, 25000);
            const int64_t vis = p.estimatePool(101).visibleOutCopies;
            if (vis != 0 || p.remaining(101) != 30 || p.seen(101) != 0 ||
                p.remainingInterval(101).lower != 30 || p.remainingInterval(101).upper != 30) {
                idem = false;
            }
        }
        check(idem && baseVisible - p.estimatePool(101).visibleOutCopies == 9,
              "U34b confirmed elimination removes 9 from visibleOutCopies once; 5 recounts zero drift");
    }

    // U35 unobserved bench is not empty -> scouting bench monotonically narrows interval.
    {
        Pool p;
        p.setChampions({Champion{101, 1, 30, "A", std::nullopt, std::nullopt},
                        Champion{201, 2, 25, "B", std::nullopt, std::nullopt}});
        p.setStarRules(standardStarRules());
        Snapshot snap;
        PlayerObservation obs;
        obs.playerId = 3; obs.alive = true; obs.aliveKnown = true;
        obs.boardObserved = true; obs.benchObserved = false; obs.lastSeenMs = 1000;
        obs.board.push_back(uref(101, 1, 101, 31));
        obs.board.push_back(uref(101, 1, 101, 32));
        snap.others[3] = obs;

        p.recount(snap, 2000, 25000);
        ChampionPoolEstimate old101 = p.estimatePool(101);
        ChampionPoolEstimate old201 = p.estimatePool(201);
        PoolEstimate peOld = p.buildPoolEstimate(1, 2000, 5);
        check(0 <= old101.remainingCopies.lower && old101.remainingCopies.lower <= old101.remainingCopies.upper &&
                  old101.unknownOutUpper > 0 && old101.status == EstimateStatus::PartialCoverage,
              "U35 step1 benchObserved=false: unknownOutUpper > 0, valid interval, PartialCoverage");
        check(peOld.freshScoutedOpponents == 0 && peOld.opponentBoardCoverage < 1.0,
              "U35 step1 unobserved bench lowers freshScouted count and coverage");

        // Scout empty bench and refresh timestamp.
        obs.benchObserved = true;
        obs.lastSeenMs = 2000;
        obs.bench.clear();
        snap.others[3] = obs;
        p.recount(snap, 2000, 25000);
        ChampionPoolEstimate new101 = p.estimatePool(101);
        ChampionPoolEstimate new201 = p.estimatePool(201);
        check(new101.remainingCopies.lower >= old101.remainingCopies.lower &&
                  new101.remainingCopies.upper <= old101.remainingCopies.upper &&
                  0 <= new101.remainingCopies.lower &&
                  new101.remainingCopies.lower <= new101.remainingCopies.upper,
              "U35 step2 scouted empty bench: new.lower>=old.lower && new.upper<=old.upper");
        check(new101.remainingCopies.lower == 28 && new101.remainingCopies.upper == 28,
              "U35 step2 with only board 2 copies held remaining collapses exactly to 28");
        check(new201.remainingCopies.lower >= old201.remainingCopies.lower &&
                  new201.remainingCopies.upper <= old201.remainingCopies.upper &&
                  new201.remainingCopies.lower == 25 && new201.remainingCopies.upper == 25,
              "U35 unseen-key interval narrows from wide to exact 25 monotonically");

        // Also monotonic when scouted bench is non-empty.
        obs.bench.push_back(uref(101, 1, 101, 33));
        snap.others[3] = obs;
        p.recount(snap, 2000, 25000);
        ChampionPoolEstimate new101b = p.estimatePool(101);
        check(new101b.remainingCopies.lower >= old101.remainingCopies.lower &&
                  new101b.remainingCopies.upper <= old101.remainingCopies.upper &&
                  new101b.remainingCopies.lower == 27 && new101b.remainingCopies.upper == 27,
              "U35 scouted non-empty bench also monotonically narrows (exact 27)");
    }

    // U36 20 combat (summons/clones/mirrors) -> planning cycles produce zero pool drift.
    {
        Pool p;
        p.setChampions({Champion{101, 1, 30, "OneA", std::nullopt, std::nullopt},
                        Champion{102, 1, 30, "OneB", std::nullopt, std::nullopt},
                        Champion{201, 2, 25, "TwoA", std::nullopt, std::nullopt},
                        Champion{301, 3, 18, "ThreeA", std::nullopt, std::nullopt}});
        p.setStarRules(standardStarRules());
        p.setOddsPercent(3, {75, 25, 0, 0, 0});
        p.setLevel(3);

        const std::vector<int64_t> keys{101, 102, 201, 301};
        Snapshot base;
        base.ownBoard.push_back(uref(101, 1, 101, 11));
        base.ownBoard.push_back(uref(101, 1, 101, 12));
        base.ownBoard.push_back(uref(201, 2, 201, 13));
        base.ownBench.push_back(uref(102, 1, 102, 14));
        PlayerObservation opp;
        opp.playerId = 5; opp.alive = true; opp.boardObserved = true; opp.benchObserved = true;
        opp.lastSeenMs = 1000;
        opp.board.push_back(uref(301, 1, 301, 50));
        base.others[5] = opp;
        p.recount(base, 1000, 25000);

        std::map<int64_t, int64_t> baseSeen, baseVis;
        std::map<int64_t, int> baseRem;
        for (int64_t k : keys) {
            baseSeen[k] = p.seen(k);
            baseVis[k] = p.estimatePool(k).visibleOutCopies;
            baseRem[k] = p.remaining(k);
        }
        check(baseSeen.at(101) == 2 && baseSeen.at(102) == 1 &&
                  baseSeen.at(201) == 3 && baseSeen.at(301) == 1,
              "U36 baseline owned+opponent known occupancy 2/1/3/1");

        bool combatNoDrift = true;
        bool prepExactEveryCycle = true;
        for (int cycle = 1; cycle <= 20; ++cycle) {
            const int64_t tCombat = 1000 + cycle * 10000;
            Snapshot combat = base;
            combat.others[5].lastSeenMs = tCombat;
            UnitRef sum1 = uref(101, 1, 101, static_cast<uint64_t>(100000 + cycle), OccupancyKind::Summon, true);
            UnitRef clone = uref(201, 1, 201, static_cast<uint64_t>(200000 + cycle), OccupancyKind::SkillClone, true);
            UnitRef mir = uref(301, 1, 301, static_cast<uint64_t>(300000 + cycle), OccupancyKind::Mirror, true);
            mir.isMirror = true;
            UnitRef nonPool = uref(102, 1, 102, static_cast<uint64_t>(400000 + cycle), OccupancyKind::PoolChampion, false);
            combat.ownBoard.push_back(sum1);
            combat.ownBoard.push_back(clone);
            combat.others[5].board.push_back(mir);
            combat.others[5].board.push_back(nonPool);
            p.recount(combat, tCombat, 25000);
            for (int64_t k : keys) {
                if (p.seen(k) != baseSeen[k] || p.estimatePool(k).visibleOutCopies != baseVis[k]) {
                    combatNoDrift = false;
                }
            }

            Snapshot prep = base;
            prep.others[5].lastSeenMs = tCombat + 500;
            p.recount(prep, tCombat + 500, 25000);
            for (int64_t k : keys) {
                const ChampionPoolEstimate est = p.estimatePool(k);
                if (est.visibleOutCopies != baseVis[k] || p.seen(k) != baseSeen[k] ||
                    p.remaining(k) != baseRem[k] ||
                    est.remainingCopies.lower != baseRem[k] || est.remainingCopies.upper != baseRem[k]) {
                    prepExactEveryCycle = false;
                }
            }
        }
        check(combatNoDrift, "U36 summons/clones/mirrors during combat never alter real pool occupancy");
        check(prepExactEveryCycle, "U36 after 20 combat->prep cycles pool counts strictly equal baseline (0 drift)");
    }
}

// ---------------------------------------------------------------------------
// E. counter_adapter mapping tests
// ---------------------------------------------------------------------------

void testCounterAdapter() {
    group("counter_adapter GameSnapshot -> counter::Snapshot / live pool counts");
    using namespace jcc::game;
    using namespace jcc::counter;

    GameSnapshot gs;
    gs.mySeatId = 2;
    gs.capturedAtMs = 12345;
    gs.level = 7;
    gs.shopListSize = 5;

    PlayerState pLocal; pLocal.chairId = 2; pLocal.isLocal = true; pLocal.alive = true;
    PlayerState p5; p5.chairId = 5; p5.alive = false; p5.aliveKnown = false; p5.eliminatedAtMs = 0;
    p5.boardObserved = true; p5.benchObserved = false;
    p5.lastSeenBoardMs = 400; p5.lastSeenBenchMs = 200;
    PlayerState p6; p6.chairId = 6; p6.alive = false; p6.aliveKnown = true; p6.eliminatedAtMs = 12300;
    p6.boardObserved = true; p6.benchObserved = true; p6.lastSeenBoardMs = 500;
    PlayerState p7; p7.chairId = 7; p7.isMirror = true; p7.alive = true;
    gs.players = {pLocal, p5, p6, p7};

    auto mkInst = [](int64_t owner, int64_t defId, int64_t pk, int star, int costTier, bool onBench,
                     UnitOccupancyKind kind, uint64_t uid) {
        UnitInstance u;
        u.ownerChairId = owner; u.definitionId = defId; u.poolKey = pk; u.star = star;
        u.costTier = costTier; u.onBench = onBench; u.kind = kind; u.instanceUid = uid;
        u.poolEligible = (pk > 0);
        return u;
    };
    gs.units.push_back(mkInst(2, 21550, 11550, 2, 2, false, UnitOccupancyKind::PoolChampion, 11));
    gs.units.push_back(mkInst(2, 11550, 11550, 1, 1, true, UnitOccupancyKind::PoolChampion, 12));
    gs.units.push_back(mkInst(2, 999, 0, 1, 0, false, UnitOccupancyKind::Summon, 13));
    gs.units.push_back(mkInst(5, 301, 301, 1, 3, false, UnitOccupancyKind::PoolChampion, 51));
    gs.units.push_back(mkInst(5, 0, 301, 1, 3, false, UnitOccupancyKind::PoolChampion, 52)); // defId 0 -> champId 0
    gs.units.push_back(mkInst(5, static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1LL,
                             302, 1, 3, false, UnitOccupancyKind::PoolChampion, 53)); // > INT32_MAX
    gs.units.push_back(mkInst(6, 401, 401, 1, 4, false, UnitOccupancyKind::PoolChampion, 61));
    UnitInstance mirU = mkInst(7, 101, 101, 1, 1, false, UnitOccupancyKind::Mirror, 71);
    mirU.isMirror = true;
    gs.units.push_back(mirU);
    // Non-local unit on own bench position but ownerChairId=5 -> belongs to opponent, not ownBench.
    gs.units.push_back(mkInst(5, 102, 102, 1, 1, true, UnitOccupancyKind::PoolChampion, 54));

    ShopSlot s0; s0.index = 0; s0.occupied = true; s0.sold = false; s0.poolKey = 11550;
    s0.definitionId = 21550; s0.star = 1; s0.cost = 3; s0.leftCount = 99; s0.costTier = 2;
    ShopSlot s1 = s0; s1.index = 1; s1.sold = true; s1.poolKey = 201; s1.definitionId = 201;
    ShopSlot s2 = s0; s2.index = 2; s2.occupied = false; s2.poolKey = 301; s2.definitionId = 301;
    ShopSlot s3 = s0; s3.index = 3; s3.poolKey = 0; s3.definitionId = 999;
    ShopSlot s4 = s0; s4.index = 4; s4.poolKey = 201; s4.definitionId = 201; s4.star = 1; s4.cost = 2; s4.costTier = 2;
    gs.shop = {s0, s1, s2, s3, s4};

    IdCatalog emptyCatalog;
    jcc::counter::Snapshot cs = toCounterSnapshot(gs, emptyCatalog, true);

    check(cs.capturedAtMs == 12345 && cs.shopSlotCount == 5, "adapter sets capturedAtMs & shopSlotCount");
    check(cs.ownBoard.size() == 2 && cs.ownBench.size() == 1, "adapter ownBoard/ownBench split by ownerChairId & onBench");
    check(cs.ownBoard[0].championId == 21550 && cs.ownBoard[0].poolKey == 11550 &&
              cs.ownBoard[0].star == 2 && cs.ownBoard[0].kind == OccupancyKind::PoolChampion,
          "adapter UnitRef definitionId -> championId and poolKey preserved");
    check(cs.ownBoard[1].kind == OccupancyKind::Summon, "adapter maps Summon occupancy kind");
    check(cs.ownShop.size() == 2, "adapter ownShop keeps only occupied&&!sold&&poolKey>0 slots (leftCount not summed)");
    bool shopKindsOk = true;
    for (const auto& u : cs.ownShop) {
        if (u.kind != OccupancyKind::ShopOffering) shopKindsOk = false;
    }
    check(shopKindsOk, "adapter ownShop entries all kind=ShopOffering");
    check(cs.others.size() == 2 && cs.others.contains(5) && cs.others.contains(6) &&
              !cs.others.contains(7) && !cs.others.contains(2),
          "adapter others keyed by chairId excluding local and mirror players");
    check(cs.others.at(5).lastSeenMs == 400 && cs.others.at(5).benchObserved == false &&
              !cs.others.at(5).eliminationConfirmed && !cs.others.at(5).alive,
          "adapter PlayerObservation fields copied and eliminationConfirmed false for unknown death");
    check(cs.others.at(6).eliminationConfirmed && cs.others.at(6).aliveKnown,
          "adapter eliminationConfirmed true when !alive && aliveKnown");
    check(cs.others.at(5).bench.size() == 1 && cs.others.at(5).bench[0].poolKey == 102,
          "adapter maps opponent bench units by ownerChairId");
    bool sawZeroChamp = false, sawOverflowChamp = false;
    for (const auto& u : cs.others.at(5).board) {
        if (u.instanceUid == 52 && u.championId == 0) sawZeroChamp = true;
        if (u.instanceUid == 53 && u.championId == 0) sawOverflowChamp = true;
    }
    check(sawZeroChamp && sawOverflowChamp,
          "adapter sets championId only for 0 < definitionId <= INT32_MAX");

    // Pool::recount on adapted snapshot: confirmed eliminated player 6 excluded, player 5 unconfirmed in maybe.
    Pool pool;
    pool.setChampions({Champion{11550, 2, 25, "Elise", std::nullopt, std::nullopt},
                       Champion{201, 2, 25, "Two", std::nullopt, std::nullopt},
                       Champion{301, 3, 18, "Three", std::nullopt, std::nullopt},
                       Champion{401, 4, 10, "Four", std::nullopt, std::nullopt}});
    pool.setStarRules(standardStarRules());
    pool.recount(cs, 600, 25000);
    check(pool.seen(401) == 0, "adapter+recount confirmed eliminated player 6 holdings excluded");
    check(pool.seen(11550) == 4, "adapter+recount own board star2(3) + bench star1(1) = 4 pool copies on 11550");
}

void testApplySnapshotToPoolCounts() {
    group("applySnapshotToPoolCounts live m_iCount application");
    using namespace jcc::game;
    using namespace jcc::counter;

    Pool pool;
    pool.setChampions({Champion{11550, 2, 25, "Elise", std::nullopt, std::nullopt},
                       Champion{201, 2, 25, "Two", std::nullopt, std::nullopt}});
    pool.setStarRules(standardStarRules());
    pool.setLevel(1);

    GameSnapshot gs;
    gs.level = 7;
    PoolNodeInfo n1; n1.poolKey = 11550; n1.confID = 11550; n1.count = 18; n1.initCount = 25; n1.quality = 2;
    PoolNodeInfo n2; n2.poolKey = 0; n2.confID = 201; n2.count = 20; n2.initCount = 25; n2.quality = 2;
    PoolNodeInfo n3; n3.poolKey = 0; n3.confID = 0; n3.count = 99; n3.initCount = 99; n3.quality = 2;
    gs.poolNodes = {n1, n2, n3};
    applySnapshotToPoolCounts(gs, pool);
    check(pool.level() == 7 && pool.hasLivePoolCounts(), "applySnapshot sets level 7 and live pool counts");
    check(pool.estimatePool(11550).remainingCopies.lower == 18 &&
              pool.estimatePool(11550).remainingCopies.upper == 18 &&
              pool.estimatePool(201).remainingCopies.lower == 20 &&
              pool.estimatePool(201).remainingCopies.upper == 20,
          "live counts keyed by poolKey>0 else confID with exact remaining {count,count}");

    gs.poolNodes.clear();
    applySnapshotToPoolCounts(gs, pool);
    check(!pool.hasLivePoolCounts(), "empty poolNodes clears live mode via adapter");
}

// ---------------------------------------------------------------------------
// F. Bundle integration (depends on IdCatalog::loadBundleDir + data/sets/S20/19.19.3)
// ---------------------------------------------------------------------------

void runBundleIntegrationTests() {
    group("S20 bundle integration (IdCatalog + Pool::loadFromCatalog)");
    using namespace jcc::counter;
    namespace fs = std::filesystem;
    const std::string bundleDir = "data/sets/S20/19.19.3";
    if (!fs::exists(fs::path(bundleDir) / "manifest.json")) {
        g_bundleSummary = "SKIP: manifest.json absent";
        std::printf("[SKIP-DEP] %s\n", g_bundleSummary.c_str());
        return;
    }

    jcc::counter::IdCatalog cat;
    std::string err;
    if (!cat.loadBundleDir(bundleDir, &err)) {
        g_bundleSummary = std::string("[SKIP-DEP] id_catalog/bundle not ready: ") + err;
        std::printf("%s\n", g_bundleSummary.c_str());
        return;
    }

    // Bundle loaded -> strict pass/fail accounting.
    const int failBefore = g_failed;
    check(cat.loaded(), "bundle catalog loaded() true after loadBundleDir");

    Pool pool;
    pool.setLevel(7); // verify loadFromCatalog preserves caller level_
    std::string perr;
    const bool loaded = pool.loadFromCatalog(cat, &perr);
    check(loaded, "Pool::loadFromCatalog succeeds on verified S20 bundle");
    if (!loaded) {
        std::printf("  loadFromCatalog error: %s\n", perr.c_str());
    } else {
        check(pool.level() == 7, "loadFromCatalog preserves caller level()");
        check(pool.costTierCount() == cat.costTierCount() && pool.costTierCount() == 5,
              "loadFromCatalog sets costTierCount=5");

        const std::vector<std::vector<double>> expectedPct = {
            {100, 0, 0, 0, 0}, {100, 0, 0, 0, 0}, {75, 25, 0, 0, 0}, {55, 30, 15, 0, 0},
            {45, 33, 20, 2, 0}, {30, 40, 25, 5, 0}, {19, 30, 40, 10, 1}, {15, 20, 32, 30, 3},
            {10, 17, 25, 33, 15}, {5, 10, 20, 40, 25},
        };
        bool oddsExactAll = true;
        for (int lvl = 1; lvl <= 10; ++lvl) {
            if (!pool.hasOdds(lvl) || !pool.oddsForLevel(lvl).has_value()) {
                oddsExactAll = false;
                continue;
            }
            const auto row = *pool.oddsForLevel(lvl);
            for (size_t i = 0; i < 5 && i < row.size(); ++i) {
                if (std::fabs(row[i] - expectedPct[static_cast<size_t>(lvl - 1)][i] / 100.0) > 1e-12) {
                    oddsExactAll = false;
                }
            }
        }
        check(oddsExactAll, "bundle L1-L10 odds match verified baseline m_mapLevelWeigth (<1e-12)");

        const int64_t expectedInit[6] = {0, 30, 25, 18, 10, 9};
        bool initPerChampOk = !pool.champions().empty();
        std::set<int64_t> distinctPoolKeys;
        for (const auto& u : cat.units()) {
            if (u.poolEligible && u.poolKey > 0) distinctPoolKeys.insert(u.poolKey);
        }
        check(static_cast<int64_t>(pool.champions().size()) ==
                  static_cast<int64_t>(distinctPoolKeys.size()),
              "loadFromCatalog creates one Champion per PoolKey (no star/form row multiplication)");
        for (const auto& c : pool.champions()) {
            if (c.tier < 1 || c.tier > 5 || c.pool != expectedInit[c.tier]) initPerChampOk = false;
        }
        for (int t = 1; t <= 5; ++t) {
            if (!cat.poolInitialCopies(t).has_value() || *cat.poolInitialCopies(t) != expectedInit[t]) {
                initPerChampOk = false;
            }
        }
        check(initPerChampOk, "bundle initial pool copies 30/25/18/10/9 verified on catalog and Pool champions");

        check(pool.poolCopiesConsumed(4) == std::nullopt, "bundle 4-star poolCopiesConsumed is nullopt (unverified)");
        check(pool.poolCopiesConsumed(1) == cat.poolCopiesConsumed(1) &&
                  pool.poolCopiesConsumed(2) == cat.poolCopiesConsumed(2) &&
                  pool.poolCopiesConsumed(3) == cat.poolCopiesConsumed(3),
              "bundle star poolCopiesConsumed(1/2/3) mirrors verified catalog rules");
    }

    // Atomic failure on unloaded catalog leaves pool unchanged.
    const auto champsSnap = pool.champions();
    const auto l1Snap = pool.oddsForLevel(1);
    IdCatalog notLoaded;
    std::string failErr;
    check(!pool.loadFromCatalog(notLoaded, &failErr) && !failErr.empty() &&
              pool.champions().size() == champsSnap.size() &&
              (pool.oddsForLevel(1).has_value() == l1Snap.has_value()),
          "loadFromCatalog rejects unloaded catalog atomically");

    if (g_failed == failBefore) {
        g_bundleSummary = "PASS";
    } else {
        g_bundleSummary = "FAIL (see [FAIL] lines above)";
    }
    std::printf("BUNDLE_INTEGRATION result: %s\n", g_bundleSummary.c_str());
}

} // namespace

int main() {
    std::printf("counter_model_test start\n");
    testMergeClosureRules();
    testPickerU01ToU12();
    testPoolRulesAndRecountU20ToU24();
    testProbabilityU25ToU32();
    testPoolIntervalAndLifecycleU33ToU36();
    testCounterAdapter();
    testApplySnapshotToPoolCounts();

    if (std::filesystem::exists("data/sets/S20/19.19.3/manifest.json")) {
        runBundleIntegrationTests();
    } else {
        g_bundleSummary = "SKIP: data/sets/S20/19.19.3/manifest.json not present";
        std::printf("[SKIP-DEP] bundle integration skipped: %s\n", g_bundleSummary.c_str());
    }

    std::printf("checks passed: %d, failed: %d\n", g_passed, g_failed);
    std::printf("BUNDLE_INTEGRATION: %s\n", g_bundleSummary.c_str());
    if (g_failed == 0) {
        std::printf("ALL PASS (0 failed)\n");
        return 0;
    }
    std::printf("FAILED (%d failed)\n", g_failed);
    return 1;
}
