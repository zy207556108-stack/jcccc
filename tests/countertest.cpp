// Exercises the card counter and the buy decision on synthetic data. No game,
// no driver: the numbers below are chosen so every expectation is hand-checkable.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "auto/picker.h"
#include "counter/pool.h"

using namespace jcc;
using counter::Champion;
using counter::Snapshot;
using counter::UnitRef;

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++failures;
}

bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

std::vector<Champion> table() {
    return {
        {101, 1, 22, "OneA"}, {102, 1, 22, "OneB"}, {201, 2, 20, "TwoA"},
        {301, 3, 17, "ThreeA"}, {401, 4, 10, "FourA"}, {501, 5, 9, "FiveA"},
    };
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string tablePath = argc > 1 ? argv[1] : "data/table.sample.txt";

    // --- table validation -------------------------------------------------
    {
        counter::Pool pool;
        check(pool.setChampions(table()), "table accepted");

        auto bad = table();
        bad.push_back({101, 1, 22, "duplicate"});
        check(!pool.setChampions(bad) && pool.champions().size() == 6, "duplicate id rejected, old table kept");

        auto wrongTier = table();
        wrongTier[0].tier = 6;
        check(!pool.setChampions(wrongTier), "cost outside 1..5 rejected");

        std::string error;
        check(!pool.loadTable("data/does-not-exist.txt", &error) && !error.empty(), "missing file reported");
    }

    // --- counting ---------------------------------------------------------
    counter::Pool pool;
    pool.setChampions(table());
    pool.setOdds(1, {100, 0, 0, 0, 0});
    pool.setOdds(5, {45, 33, 20, 2, 0});
    pool.setOdds(9, {10, 20, 25, 35, 10});

    Snapshot snap;
    snap.ownShop = {{101, 1}, {101, 1}, {0, 1}, {201, 1}, {102, 1}}; // 101 x2, 201, 102
    snap.ownBoard = {{101, 2}, {0, 1}};                               // 101
    snap.ownBench = {{201, 1}};                                       // 201
    snap.others = {{102, 1}, {101, 1}, {999, 1}};                     // 102, 101, unknown
    pool.recount(snap);

    // A unit counts as the copies it consumed: a two-star is three, not one.
    check(pool.seen(101) == 6 && pool.remaining(101) == 16, "101: 6 seen, 16 left");
    check(pool.seen(201) == 2 && pool.remaining(201) == 18, "201: 2 seen, 18 left");
    check(pool.seen(999) == 1 && pool.remaining(999) == 0 && pool.find(999) == nullptr,
          "unknown id is counted but has no pool");
    check(pool.tierPool(1) == 44 && pool.tierSeen(1) == 8 && pool.tierRemaining(1) == 36,
          "tier 1: 44 pool, 8 seen, 36 left");
    check(pool.tierRemaining(2) == 18, "tier 2: 18 left");
    check(pool.tierRemaining(0) == 0 && pool.tierRemaining(6) == 0, "tier outside 1..5 is empty");

    // --- shop odds --------------------------------------------------------
    pool.setLevel(1);
    check(near(pool.slotChance(101), 16.0 / 36.0), "level 1 slot chance 16/36");
    check(near(pool.shopChance(101), 1.0 - std::pow(1.0 - 16.0 / 36.0, 5)), "level 1 shop chance");
    check(near(pool.refreshesToHit(101), 1.0 / (1.0 - std::pow(1.0 - 16.0 / 36.0, 5))),
          "level 1 refreshes to hit");
    check(pool.slotChance(201) == 0.0, "tier 2 cannot show at level 1");
    check(std::isinf(pool.refreshesToHit(201)), "unreachable champion never hits");

    pool.setLevel(5);
    // tier 1: 45% of draws, 16 of 36 copies. tier 2: 33% of draws, 18 of 18 copies.
    check(near(pool.slotChance(101), 0.45 * 16.0 / 36.0), "level 5 slot chance 101");
    check(near(pool.slotChance(201), 0.33), "level 5 slot chance 201");
    pool.setLevel(3); // no row defined for 3: fall back to level 1
    check(pool.slotChance(201) == 0.0, "undefined level falls back to the lower one");

    // An exhausted tier cannot be drawn; its odds move to the other tiers.
    Snapshot drained;
    drained.ownBoard = {{101, 3}, {101, 3}, {101, 1}, {101, 1}, {101, 1}, // 21 x 101
                        {102, 3}, {102, 3}, {102, 1}, {102, 1}};            // 20 x 102
    drained.ownShop = {{101, 1}, {102, 1}, {201, 1}, {0, 1}, {0, 1}};
    drained.others = {{102, 1}, {102, 1}};
    pool.recount(drained);
    check(pool.remaining(101) == 0 && pool.remaining(102) == 0 && pool.tierRemaining(1) == 0,
          "tier 1 drained");
    check(pool.slotChance(101) == 0.0, "drained champion never shows");
    pool.setLevel(5);
    check(near(pool.slotChance(201), 33.0 / (33.0 + 20.0 + 2.0)), "odds renormalised over tiers with stock");

    // Recounting replaces the previous count, and selling puts copies back.
    pool.recount(snap);
    check(pool.remaining(101) == 16 && pool.remaining(201) == 18, "recount starts from zero");
    Snapshot sold = snap;
    sold.ownBench.clear(); // sell the 201 on the bench
    pool.recount(sold);
    check(pool.remaining(201) == 19 && pool.remaining(101) == 16, "sold unit is back in the pool");

    // --- table file --------------------------------------------------------
    {
        counter::Pool loaded;
        std::string error;
        const bool ok = loaded.loadTable(tablePath, &error);
        if (!ok) std::printf("       loadTable: %s\n", error.c_str());
        check(ok, "sample table loads");
        if (ok) {
            const Champion* c = loaded.find(101);
            check(c && c->tier == 1 && c->pool == 22 && c->name == "SampleOneA", "champ line parsed");
            loaded.setLevel(9);
            check(near(loaded.slotChance(101), 0.10 * 22.0 / 44.0), "level 9: 10% tier odds x 22 of 44 copies");
            loaded.setLevel(5);
            check(near(loaded.slotChance(201), 0.33), "odds line parsed");
        }
    }

    // --- buy decision -------------------------------------------------------
    Snapshot shop;
    shop.ownShop = {{101, 1}, {101, 1}, {0, 1}, {201, 1}, {102, 1}};
    shop.ownBoard = {{101, 2}, {0, 1}}; // a two-star 101, bench empty
    pool.recount(shop);

    pick::Picker picker(pool);
    check(picker.heldCopies(shop, 101) == 3, "two-star counts as 3 copies");

    picker.setConfig({{101, 201}, 0});
    check(picker.decide(shop, 5, 1) == 0, "leftmost wishlist slot is taken");

    picker.setConfig({{201, 101}, 4}); // keep 4 gold
    check(picker.decide(shop, 5, 1) == 0, "floor of 4: the 2-cost is skipped, the 1-cost is taken");
    check(picker.decide(shop, 6, 1) == 0, "same at 6 gold");
    check(picker.decide(shop, 5, 0) == -1, "bench full and nothing merges: nothing bought");
    check(picker.decide(shop, 0, 1) == -1, "no gold, no purchase");

    picker.setConfig({{201}, 0});
    check(picker.decide(shop, 2, 1) == 3, "2 gold buys the 2-cost");
    check(picker.decide(shop, 1, 1) == -1, "1 gold does not");

    picker.setConfig({{101}, 0});
    Snapshot mergeSnap = shop;
    mergeSnap.ownBoard = {{101, 1}, {101, 1}, {201, 1}};
    check(picker.decide(mergeSnap, 5, 0) == 0, "bench full but two one-stars merge: buy");

    Snapshot full = shop;
    full.ownBoard = {{101, 3}};
    check(picker.heldCopies(full, 101) == 9 && picker.decide(full, 50, 5) == -1,
          "three-starred champion is skipped");

    picker.setConfig({{301}, 0});
    check(picker.decide(shop, 50, 5) == -1, "champion not in the shop is not bought");

    picker.setConfig({{999, 101}, 0});
    Snapshot unknownSnap = shop;
    unknownSnap.ownShop = {{999, 1}, {101, 1}};
    check(picker.decide(unknownSnap, 50, 5) == 1, "champion with no price is skipped");

    std::printf("%s (%d failed)\n", failures == 0 ? "ALL PASS" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
