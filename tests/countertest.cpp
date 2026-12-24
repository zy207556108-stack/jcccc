// Offline regression tests for Pool table/odds atomicity, exact level odds, and basic recount views.
// Links only jcc_counter (pure STL). Working directory is repository root (CTest sets it).
#include "counter/pool.h"
#include "auto/picker.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {

int g_failed = 0;
int g_passed = 0;

void check(bool cond, const char* msg) {
    if (cond) {
        ++g_passed;
    } else {
        ++g_failed;
        std::printf("[FAIL] %s\n", msg);
    }
}

void group(const char* title) {
    std::printf("== %s ==\n", title);
}

bool approx(double a, double b, double eps = 1e-12) {
    return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= eps;
}

bool vecApprox(const std::vector<double>& a, const std::vector<double>& b, double eps = 1e-12) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!approx(a[i], b[i], eps)) return false;
    }
    return true;
}

bool optVecEqual(const std::optional<std::vector<double>>& a,
                 const std::optional<std::vector<double>>& b) {
    if (a.has_value() != b.has_value()) return false;
    if (!a.has_value()) return true;
    return *a == *b;
}

std::vector<jcc::counter::Champion> makeChamps6() {
    using jcc::counter::Champion;
    return {
        Champion{101, 1, 30, "OneA", std::nullopt, std::nullopt},
        Champion{102, 1, 30, "OneB", std::nullopt, std::nullopt},
        Champion{201, 2, 25, "TwoA", std::nullopt, std::nullopt},
        Champion{301, 3, 18, "ThreeA", std::nullopt, std::nullopt},
        Champion{401, 4, 10, "FourA", std::nullopt, std::nullopt},
        Champion{501, 5, 9, "FiveA", std::nullopt, std::nullopt},
    };
}

void installStandardStarRules(jcc::counter::Pool& p) {
    std::map<int, jcc::counter::StarRule> sr;
    sr[1] = jcc::counter::StarRule{1, 3, int64_t{1}, true};
    sr[2] = jcc::counter::StarRule{2, 3, int64_t{3}, true};
    sr[3] = jcc::counter::StarRule{3, 3, int64_t{9}, true};
    sr[4] = jcc::counter::StarRule{4, 3, std::nullopt, false}; // 4-star pool consumption unverified
    p.setStarRules(sr);
}

jcc::counter::UnitRef unit1(int32_t champId, int star, uint64_t uid) {
    jcc::counter::UnitRef u;
    u.championId = champId;
    u.star = star;
    u.poolKey = champId;
    u.instanceUid = uid;
    u.kind = jcc::counter::OccupancyKind::PoolChampion;
    u.poolEligible = true;
    return u;
}

bool sameChampions(const std::vector<jcc::counter::Champion>& a,
                   const std::vector<jcc::counter::Champion>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].tier != b[i].tier || a[i].pool != b[i].pool ||
            a[i].name != b[i].name) {
            return false;
        }
    }
    return true;
}

void testSampleTable(const std::string& samplePath) {
    group("sample loadTable verified S20 parameters");
    using namespace jcc::counter;
    Pool p;
    std::string err;
    check(p.loadTable(samplePath, &err), "loadTable(sample) succeeds");
    if (!err.empty()) std::printf("  loadTable err: %s\n", err.c_str());
    check(p.champions().size() == 6, "sample has 6 fixture champions");
    check(p.find(101) && p.find(101)->pool == 30 && p.find(101)->tier == 1, "101 tier1 pool 30");
    check(p.find(102) && p.find(102)->pool == 30, "102 tier1 pool 30");
    check(p.find(201) && p.find(201)->pool == 25 && p.find(201)->tier == 2, "201 tier2 pool 25");
    check(p.find(301) && p.find(301)->pool == 18 && p.find(301)->tier == 3, "301 tier3 pool 18");
    check(p.find(401) && p.find(401)->pool == 10 && p.find(401)->tier == 4, "401 tier4 pool 10");
    check(p.find(501) && p.find(501)->pool == 9 && p.find(501)->tier == 5, "501 tier5 pool 9");
    check(p.tierPool(1) == 60 && p.tierPool(2) == 25 && p.tierPool(3) == 18 &&
          p.tierPool(4) == 10 && p.tierPool(5) == 9, "tierPool sums 60/25/18/10/9");

    check(p.oddsForLevel(8).has_value() &&
              vecApprox(*p.oddsForLevel(8), {0.15, 0.20, 0.32, 0.30, 0.03}),
          "L8 odds match verified 15/20/32/30/3");
    check(p.oddsForLevel(9).has_value() &&
              vecApprox(*p.oddsForLevel(9), {0.10, 0.17, 0.25, 0.33, 0.15}),
          "L9 odds match verified 10/17/25/33/15");
    check(p.oddsForLevel(1).has_value() && vecApprox(*p.oddsForLevel(1), {1, 0, 0, 0, 0}),
          "L1 odds 100% tier1");
    check(p.oddsForLevel(10).has_value() &&
              vecApprox(*p.oddsForLevel(10), {0.05, 0.10, 0.20, 0.40, 0.25}),
          "L10 odds match verified 5/10/20/40/25");
    check(!p.hasOdds(11) && p.oddsForLevel(11) == std::nullopt, "unverified L11 absent");

    p.setLevel(8);
    check(p.hasOdds(8) && p.oddsStatus() == EstimateStatus::Ok, "level 8 odds status Ok");
    std::string errMissing;
    check(!p.loadTable("data/does_not_exist_counter_table.txt", &errMissing) && !errMissing.empty(),
          "missing table file fails with error");
    check(p.hasOdds(8) && p.champions().size() == 6, "missing file leaves table untouched");
}

void testOddsAndChampionsValidation() {
    group("U13/U15/U16/U17/U18 atomic table & odds rules");
    using namespace jcc::counter;
    Pool p;
    check(p.setChampions(makeChamps6()), "initial setChampions ok");
    check(p.setOddsPercent(1, {100, 0, 0, 0, 0}), "set level 1 odds ok");
    check(p.setOddsPercent(2, {75, 25, 0, 0, 0}), "set level 2 odds ok");
    check(p.setOddsPercent(5, {45, 33, 20, 2, 0}), "set level 5 odds ok");
    installStandardStarRules(p);
    p.setLevel(1);
    Snapshot snap;
    snap.ownBoard.push_back(unit1(101, 1, 11));
    p.recount(snap);

    // Replaces legacy countertest fallback expectation: undefined level 3 must NEVER fall back to L2/L1.
    p.setLevel(3);
    check(!p.hasOdds(3), "undefined level 3 hasOdds==false (no fallback)");
    check(p.oddsForLevel(3) == std::nullopt, "undefined level 3 oddsForLevel==nullopt");
    check(p.oddsStatus() == EstimateStatus::OddsUnavailable, "undefined level 3 oddsStatus OddsUnavailable");
    OddsResult sc3 = p.shopChance(101);
    check(sc3.status == OddsStatus::OddsUnavailable && sc3.probability == std::nullopt,
          "undefined level 3 shopChance OddsUnavailable + nullopt");

    p.setLevel(2);
    check(p.hasOdds(2) && p.oddsForLevel(2).has_value(), "exact level 2 still present");
    p.setLevel(1);
    check(!p.hasOdds(3), "level 3 remains undefined");

    // U15 second shape: only level 5 defined, setLevel(1) -> OddsUnavailable.
    Pool only5;
    only5.setChampions(makeChamps6());
    installStandardStarRules(only5);
    only5.setOddsPercent(5, {45, 33, 20, 2, 0});
    only5.setLevel(1);
    check(only5.oddsStatus() == EstimateStatus::OddsUnavailable && only5.slotChance(101).probability == std::nullopt,
          "U15 only L5 defined, level 1 OddsUnavailable");
    only5.setLevel(5);
    check(only5.oddsStatus() == EstimateStatus::Ok, "U15 exact level 5 Ok");

    // U13 setChampions clears old odds; failed setChampions preserves table & odds.
    Pool u13;
    u13.setChampions(makeChamps6());
    installStandardStarRules(u13);
    u13.setOddsPercent(9, {10, 17, 25, 33, 15});
    u13.setLevel(9);
    check(u13.hasOdds(9), "U13 pre-change level 9 odds set");
    std::vector<Champion> nextChamps = makeChamps6();
    nextChamps[0].name = "NextSeasonOneA";
    check(u13.setChampions(nextChamps), "U13 new champions accepted");
    u13.setLevel(9);
    check(u13.oddsStatus() == EstimateStatus::OddsUnavailable && !u13.hasOdds(9) &&
              u13.oddsForLevel(9) == std::nullopt,
          "U13 setChampions cleared level 9 odds");
    check(u13.slotChance(101).status == OddsStatus::OddsUnavailable &&
              u13.slotChance(101).probability == std::nullopt,
          "U13 shopChance nullopt after odds cleared");

    // U16 dynamic levels 12 and 15; reject level 0 and negative.
    check(p.setOddsPercent(12, {10, 20, 30, 25, 15}) && p.hasOdds(12), "U16 level 12 accepted");
    check(p.setOddsPercent(15, {5, 10, 15, 30, 40}) && p.hasOdds(15), "U16 level 15 accepted");
    p.setLevel(12);
    check(p.oddsStatus() == EstimateStatus::Ok && p.oddsForLevel(12).has_value() &&
              vecApprox(*p.oddsForLevel(12), {0.10, 0.20, 0.30, 0.25, 0.15}),
          "U16 level 12 exact row");
    check(!p.setOddsRow(0, {1, 0, 0, 0, 0}) && !p.setOddsRow(-1, {1, 0, 0, 0, 0}) &&
              !p.setOddsPercent(0, {100, 0, 0, 0, 0}),
          "U16 level 0/-1 rejected by odds setters");
    const std::array<double, 5> legacyArr{15, 20, 32, 30, 3};
    check(p.setOdds(8, legacyArr), "legacy array percent wrapper works at m==5");
    check(p.oddsForLevel(8).has_value() && vecApprox(*p.oddsForLevel(8), {0.15, 0.20, 0.32, 0.30, 0.03}),
          "legacy array wrapper exact values");

    // U17 invalid odds rejected and previous level 7 row preserved.
    check(p.setOddsPercent(7, {50, 20, 10, 10, 10}), "U17 baseline level 7 row");
    const double nanV = std::numeric_limits<double>::quiet_NaN();
    const double infV = std::numeric_limits<double>::infinity();
    check(!p.setOddsPercent(7, {-10, 50, 60, 0, 0}), "U17 negative odds rejected");
    check(!p.setOddsRow(7, {nanV, 0.5, 0.5, 0.0, 0.0}) && !p.setOddsPercent(7, {nanV, 50, 25, 15, 10}),
          "U17 NaN odds rejected");
    check(!p.setOddsRow(7, {infV, 0.0, 0.0, 0.0, 0.0}) && !p.setOddsPercent(7, {infV, 0, 0, 0, 0}),
          "U17 Inf odds rejected");
    check(!p.setOddsPercent(7, {90, 0, 0, 0, 0}) && !p.setOddsRow(7, {0.9, 0, 0, 0, 0}),
          "U17 sum=90% rejected");
    check(!p.setOddsRow(7, {0, 0, 0, 0, 0}) && !p.setOddsPercent(7, {0, 0, 0, 0, 0}),
          "U17 all-zero row rejected");
    check(!p.setOddsRow(7, {0.5, 0.5}), "U17 wrong width row rejected");
    check(p.oddsForLevel(7).has_value() &&
              vecApprox(*p.oddsForLevel(7), {0.5, 0.2, 0.1, 0.1, 0.1}) && p.hasOdds(7),
          "U17 prior level 7 row unchanged after all rejections");

    check(p.setOddsRow(20, {1, 0, 0, 0, 0}, false), "unverified odds row can be stored");
    check(!p.hasOdds(20), "unverified row hasOdds==false");
    p.setLevel(20);
    check(p.oddsStatus() == EstimateStatus::OddsUnavailable, "unverified row oddsStatus OddsUnavailable");

    // U18 invalid champion tables rejected atomically (table AND odds unchanged).
    const auto champsBefore = p.champions();
    const auto l7Before = p.oddsForLevel(7);
    auto expectBadChamps = [&](std::vector<Champion> bad, const char* label) {
        const bool ok = p.setChampions(std::move(bad));
        check(!ok, label);
        check(sameChampions(p.champions(), champsBefore) && optVecEqual(p.oddsForLevel(7), l7Before),
              "U18 failed setChampions leaves old table and odds unchanged");
    };
    {
        auto v = makeChamps6(); v[0].id = 0;
        expectBadChamps(v, "U18 id=0 rejected");
        v = makeChamps6(); v[0].id = -5;
        expectBadChamps(v, "U18 id=-5 rejected");
        v = makeChamps6(); v[1].id = v[0].id;
        expectBadChamps(v, "U18 duplicate id rejected");
        v = makeChamps6(); v[0].name = "";
        expectBadChamps(v, "U18 empty name rejected");
        v = makeChamps6(); v[0].name = "   ";
        expectBadChamps(v, "U18 whitespace-only name rejected");
        v = makeChamps6(); v[0].tier = 0;
        expectBadChamps(v, "U18 tier=0 rejected");
        v = makeChamps6(); v[0].tier = 6;
        expectBadChamps(v, "U18 tier>costTierCount rejected");
        v = makeChamps6(); v[0].pool = -1;
        expectBadChamps(v, "U18 negative pool rejected");
        v = makeChamps6();
        v[0].pool = std::numeric_limits<int>::max();
        v[1].pool = std::numeric_limits<int>::max();
        expectBadChamps(v, "U18 INT_MAX two same-tier pool overflow/cap rejected");
        expectBadChamps({}, "U18 empty champion vector rejected");
    }

    // Deep copy semantics: copying Pool then mutating copy does not mutate original.
    Pool copyP = p;
    check(copyP.setChampions(makeChamps6()) && copyP.setOddsPercent(4, {55, 30, 15, 0, 0}),
          "deep-copied Pool mutable");
    check(sameChampions(p.champions(), champsBefore) && optVecEqual(p.oddsForLevel(7), l7Before) &&
              !p.hasOdds(4),
          "copy mutation does not affect original Pool");

    // setCostTierCount width filtering and bounds.
    Pool m3(3);
    check(m3.costTierCount() == 3, "Pool(3) costTierCount 3");
    check(!m3.setCostTierCount(0) && !m3.setCostTierCount(17) && m3.costTierCount() == 3,
          "setCostTierCount invalid bounds rejected");
    m3.setOddsRow(1, {0.5, 0.5, 0.0});
    check(m3.hasOdds(1), "width-3 odds row stored");
    check(m3.setCostTierCount(5) && !m3.hasOdds(1) && m3.oddsForLevel(1) == std::nullopt,
          "costTierCount change drops mismatched odds width");
}

void writeFile(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

void testLoadTableAtomicity() {
    group("U14 loadTable draft atomic rollback");
    using namespace jcc::counter;

    const std::filesystem::path dir = std::filesystem::path("build") / "test_tmp_counter";
    std::filesystem::create_directories(dir);

    const std::string goodA =
        "# table A\n"
        "champ 101 1 30 Alpha # inline comment\n"
        "champ 201 2 25 Beta Two\n"
        "odds 1 100 0 0 0 0\n"
        "odds 2 50 50 0 0 0\n"
        "odds 3 40 30 30 0 0\n";
    const auto pathA = dir / "table_A_valid.txt";
    writeFile(pathA, goodA);

    Pool p;
    std::string err;
    check(p.loadTable(pathA.string(), &err), "U14 load valid table A");
    check(p.setOddsPercent(4, {55, 30, 15, 0, 0}), "U14 pre-existing level 4 outside file A");
    installStandardStarRules(p);
    p.setLevel(2);
    Snapshot snap;
    snap.ownBoard.push_back(unit1(101, 1, 1));
    p.recount(snap);

    const auto champsBefore = p.champions();
    std::map<int, std::optional<std::vector<double>>> oddsBefore;
    std::map<int, bool> hasBefore;
    for (int l = 1; l <= 15; ++l) {
        oddsBefore[l] = p.oddsForLevel(l);
        hasBefore[l] = p.hasOdds(l);
    }
    const auto scBefore = p.shopChance(101).probability;

    auto verifyUnchanged = [&](const char* label) {
        bool sameOdds = true;
        for (int l = 1; l <= 15; ++l) {
            if (!optVecEqual(p.oddsForLevel(l), oddsBefore[l]) || p.hasOdds(l) != hasBefore[l]) {
                sameOdds = false;
            }
        }
        check(sameChampions(p.champions(), champsBefore), label);
        check(sameOdds, "U14 all level odds rows identical after failed load");
        const auto scAfter = p.shopChance(101).probability;
        check(scBefore.has_value() == scAfter.has_value() &&
                  (!scBefore.has_value() || *scBefore == *scAfter),
              "U14 runtime shopChance identical after failed load");
    };

    const std::map<std::string, std::string> badFiles = {
        {"unknown_keyword",
         "odds 1 10 20 30 20 20\nodds 2 20 20 20 20 20\nbanana 3 40 30 30 0\n"},
        {"duplicate_champ_id",
         "odds 1 10 20 30 20 20\nchamp 101 1 30 First\nchamp 101 2 25 DupIdLine3\n"},
        {"duplicate_id_clean",
         "odds 1 10 20 30 20 20\nchamp 101 1 30 NewName\nchamp 101 2 25 DupAgain\n"},
        {"nan_odds",
         "odds 1 10 20 30 20 20\nchamp 301 3 18 Gamma\nodds 3 50 nan 25 0 25\n"},
        {"inf_odds",
         "odds 1 10 20 30 20 20\nodds 2 20 20 20 20 20\nodds 3 50 inf 25 25 0\n"},
        {"extra_trailing_token",
         "odds 1 10 20 30 20 20\nchamp 301 3 18 Gamma\nodds 3 40 30 30 0 0 0\n"},
        {"bad_sum_90",
         "odds 1 10 20 30 20 20\nodds 2 20 20 20 20 20\nodds 3 90 0 0 0 0\n"},
        {"trailing_garbage_number",
         "odds 1 10 20 30 20 20\nodds 2 50abc 50 0 0 0\nchamp 101 1 30 A\n"},
        {"no_champ_rows",
         "odds 1 10 20 30 20 20\nodds 2 20 20 20 20 20\nodds 3 40 30 30 0 0\n"},
        {"bad_tier",
         "champ 101 6 30 BadTier\nodds 1 100 0 0 0 0\n"},
    };

    for (const auto& kv : badFiles) {
        const auto bp = dir / (kv.first + ".txt");
        writeFile(bp, kv.second);
        err.clear();
        const bool ok = p.loadTable(bp.string(), &err);
        check(!ok && !err.empty(), "U14 malformed table B rejected with error");
        verifyUnchanged("U14 champions unchanged after rejected B");
    }

    // Empty file also rejected atomically.
    const auto emptyPath = dir / "empty_table.txt";
    writeFile(emptyPath, "# only comments\n\n");
    check(!p.loadTable(emptyPath.string(), &err), "U14 empty champ table rejected");
    verifyUnchanged("U14 champions unchanged after empty table");

    // Valid reload still works and keeps current level_ (preserved level policy).
    check(p.loadTable(pathA.string(), &err), "U14 valid reload works after failures");
    check(p.level() == 2 && !p.hasOdds(4) && p.hasOdds(1) && p.hasOdds(3),
          "U14 valid reload swaps odds atomically and preserves level");
}

void testRecountHandComputed(const std::string& samplePath) {
    group("recount hand-computed pool / shop reservation / odds statuses");
    using namespace jcc::counter;
    Pool p;
    std::string err;
    check(p.loadTable(samplePath, &err), "hand-calc loads sample table");
    installStandardStarRules(p);

    p.setOddsPercent(1, {100, 0, 0, 0, 0});
    p.setOddsPercent(7, {19, 30, 40, 10, 1});
    p.setLevel(1);

    Snapshot snap;
    // 101 (pool 30, tier 1):
    //   ownBoard: 2x star1 (2 copies) + 1x star2 (3 copies) = 5; ownBench: 1x star1 (1) -> knownOut = 6.
    //   ownShop:  2x star1 offerings (shop reservation only, iLeftCount NOT used; here UnitRef has no count).
    //   other tier1 102: 0 held.
    //   -> seen(101)=6, shopReservationSeen(101)=2.
    //   With shopReturnBeforeRefresh=true: remaining(101) = 30 - 6 = 24 (shop NOT deducted).
    //   tierPool(1)=60 (30+30), tierSeen(1)=6, tierRemaining(1)=60-6=54.
    //   201 (pool 25, tier 2): ownBoard 1x star1 -> seen(201)=1, remaining(201)=24, tierRemaining(2)=24.
    snap.ownBoard.push_back(unit1(101, 1, 101));
    snap.ownBoard.push_back(unit1(101, 1, 102));
    snap.ownBoard.push_back(unit1(101, 2, 103));
    snap.ownBench.push_back(unit1(101, 1, 104));
    snap.ownBoard.push_back(unit1(201, 1, 201));

    UnitRef shopA = unit1(101, 1, 0);
    shopA.kind = OccupancyKind::ShopOffering;
    UnitRef shopB = unit1(101, 1, 0);
    shopB.kind = OccupancyKind::ShopOffering;
    snap.ownShop.push_back(shopA);
    snap.ownShop.push_back(shopB);

    check(p.recount(snap, 10000, 25000), "healthy recount returns true");
    check(p.consistent(), "pool consistent after normal recount");
    check(p.seen(101) == 6, "seen(101)==6 owned known copies (excludes shop)");
    check(p.shopReservationSeen(101) == 2, "shopReservationSeen(101)==2");
    check(p.remaining(101) == 24, "remaining(101)==24 with shopReturnBeforeRefresh=true");
    check(p.remainingInterval(101).lower == 24 && p.remainingInterval(101).upper == 24,
          "full-info interval collapses to {24,24}");
    check(p.tierPool(1) == 60 && p.tierSeen(1) == 6 && p.tierRemaining(1) == 54,
          "tier1 pool/seen/remaining = 60/6/54");
    check(p.tierPool(2) == 25 && p.tierSeen(2) == 1 && p.tierRemaining(2) == 24,
          "tier2 pool/seen/remaining = 25/1/24");
    check(p.remaining(99999) == 0 && p.remainingInterval(99999).lower == 0 &&
              p.remainingInterval(99999).upper == 0,
          "unknown poolKey remaining is 0");

    // D13 toggle: shopReturnBeforeRefresh=false -> base view deducts shop reservation (30-6-2=22).
    PoolRulesConfig rc = p.rulesConfig();
    rc.shopReturnBeforeRefresh = false;
    check(p.setRulesConfig(rc), "setRulesConfig toggles shopReturnBeforeRefresh");
    p.recount(snap, 10000, 25000);
    check(p.remaining(101) == 22, "shopReturnBeforeRefresh=false deducts 2 shop copies -> 22");
    check(p.seen(101) == 6 && p.shopReservationSeen(101) == 2,
          "owned seen and shop reservation stay separated fields");
    rc.shopReturnBeforeRefresh = true;
    check(p.setRulesConfig(rc), "restore shopReturnBeforeRefresh=true");
    p.recount(snap, 10000, 25000);

    // Repeated recount idempotency.
    for (int i = 0; i < 3; ++i) p.recount(snap, 10000, 25000);
    check(p.seen(101) == 6 && p.remaining(101) == 24 && p.tierSeen(1) == 6,
          "recount is idempotent across repeated calls");

    // Point probabilities: level 1 w={1,0,0,0,0}; tier1 T=54, target 101 R=24 -> S=1 marginal 24/54.
    OddsResult one = p.slotChance(101);
    check(one.status == OddsStatus::Ok && one.probability.has_value() &&
              approx(*one.probability, 24.0 / 54.0, 1e-12),
          "slotChance(101) S=1 exact marginal 24/54");
    check(p.shopChance(101, 1, 1).probability.has_value() &&
              approx(*p.shopChance(101, 1, 1).probability, *one.probability, 1e-12),
          "slotChance equals shopChance(...,1,1)");

    // U30: 5-cost hero 501 at level 1 (tier5 weight 0, R>0) -> UnreachableAtThisLevel with exact 0.0.
    OddsResult unreachable = p.shopChance(501);
    check(unreachable.status == OddsStatus::UnreachableAtThisLevel &&
              unreachable.probability.has_value() && *unreachable.probability == 0.0,
          "U30 weight 0 on target band -> UnreachableAtThisLevel + 0.0");
    check(p.expectedRefreshes(501).geometricMeanRefreshes == std::nullopt &&
              p.expectedRefreshes(501).status == OddsStatus::UnreachableAtThisLevel,
          "unreachable expectedRefreshes nullopt mean, keeps status (not OddsUnavailable)");

    // TargetOutOfPool: target remaining R=0 with T>0 -> 0.0 + TargetOutOfPool.
    Pool outP;
    outP.setChampions({Champion{101, 1, 10, "A", std::nullopt, std::nullopt},
                       Champion{102, 1, 10, "B", std::nullopt, std::nullopt}});
    installStandardStarRules(outP);
    outP.setOddsPercent(1, {100, 0, 0, 0, 0});
    outP.setLevel(1);
    Snapshot s2;
    for (int i = 0; i < 10; ++i) s2.ownBoard.push_back(unit1(101, 1, static_cast<uint64_t>(1000 + i)));
    outP.recount(s2);
    OddsResult outR = outP.shopChance(101);
    check(outR.status == OddsStatus::TargetOutOfPool && outR.probability.has_value() &&
              *outR.probability == 0.0,
          "TargetOutOfPool -> exact 0.0 + status, distinct from OddsUnavailable");
    check(outP.expectedRefreshes(101).status == OddsStatus::TargetOutOfPool &&
              outP.expectedRefreshes(101).geometricMeanRefreshes == std::nullopt,
          "TargetOutOfPool expectedRefreshes has no geometric mean");

    // PoolDrained: all bands T=0.
    Pool drained;
    drained.setChampions({Champion{101, 1, 2, "A", std::nullopt, std::nullopt}});
    installStandardStarRules(drained);
    drained.setOddsPercent(1, {100, 0, 0, 0, 0});
    drained.setLevel(1);
    Snapshot sd;
    sd.ownBoard.push_back(unit1(101, 1, 1));
    sd.ownBoard.push_back(unit1(101, 1, 2));
    drained.recount(sd);
    OddsResult dr = drained.shopChance(101);
    check(dr.status == OddsStatus::PoolDrained && dr.probability.has_value() && *dr.probability == 0.0,
          "PoolDrained -> 0.0 + PoolDrained, no NaN");

    // Live m_iCount direct mode: never subtract owned or ownShop again.
    Pool liveP = p;
    liveP.setLivePoolCounts({{101, {17, 30}}, {201, {20, 25}}});
    check(liveP.hasLivePoolCounts(), "hasLivePoolCounts true after non-empty set");
    liveP.recount(snap, 10000, 25000);
    ChampionPoolEstimate le = liveP.estimatePool(101);
    check(le.remainingCopies.lower == 17 && le.remainingCopies.upper == 17 &&
              le.status == EstimateStatus::Ok,
          "live estimatePool uses m_iCount directly {17,17} without owned/shop double deduction");
    check(liveP.remaining(101) == 17 && liveP.tierRemaining(1) == 17,
          "live remaining and tierRemaining reflect m_iCount");
    check(le.initialCopies.has_value() && *le.initialCopies == 30, "live initialCopies from m_iInitCount");
    check(liveP.estimatePool(102).remainingCopies.lower + liveP.estimatePool(102).remainingCopies.upper >= 0,
          "non-live-listed key still has ordered interval");
    // Bad live count (> initCount) -> Inconsistent and probabilities nullopt.
    liveP.setLivePoolCounts({{101, {31, 30}}});
    liveP.recount(snap, 10000, 25000);
    check(!liveP.consistent() && liveP.estimatePool(101).status == EstimateStatus::Inconsistent &&
              liveP.slotChance(101).probability == std::nullopt &&
              liveP.slotChance(101).status == OddsStatus::Inconsistent,
          "bad live count -> Inconsistent + nullopt probabilities");
    liveP.setLivePoolCounts({});
    check(!liveP.hasLivePoolCounts() && liveP.consistent(),
          "empty live map clears live mode and restores consistency");

    // buildPoolEstimate and computeShopHitChance plumbing.
    PoolEstimate pe = p.buildPoolEstimate(42, 10000, 5);
    check(pe.sourceSnapshotSeq == 42 && pe.playerLevel == 1 &&
              pe.oddsStatus == EstimateStatus::Ok && pe.effectiveTierOdds.size() == 5,
          "buildPoolEstimate fills meta and effectiveTierOdds");
    check(pe.byChampion.count(101) > 0 && pe.byChampion.at(101).singleSlotChance.has_value() &&
              pe.byChampion.at(101).shopAtLeastOneChance.has_value(),
          "buildPoolEstimate computes per-champion interval chances");
    auto chViaFree = computeShopHitChance(pe, 101, 1, 5);
    check(chViaFree.has_value() && chViaFree->lower >= 0.0 && chViaFree->upper <= 1.0 &&
              chViaFree->lower <= chViaFree->upper,
          "computeShopHitChance returns ordered probability interval");
    check(computeShopHitChance(pe, 999999, 1, 5) == std::nullopt,
          "computeShopHitChance unknown poolKey nullopt");
}

void testPickerLegacyCounterCases() {
    group("legacy countertest picker expectations corrected");
    using namespace jcc::counter;
    using namespace jcc::pick;

    Pool pool;
    pool.setChampions(makeChamps6());
    installStandardStarRules(pool);

    Config cfg;
    cfg.wishlist = {201, 101};
    cfg.goldFloor = 0;
    cfg.targetStar = 3;
    cfg.fullBenchBuyRule = FullBenchBuyRule::NeverAllow;
    Picker picker(pool);
    check(picker.setConfig(cfg), "picker config accepted");

    PickContext ctx;
    ctx.gold = 20;
    ctx.benchFree = 3;
    ctx.capturedAtMs = 0;
    ctx.nowMonoMs = 0;
    PickShopSlot s0;
    s0.slotIndex = 0; s0.poolKey = 101; s0.definitionId = 101; s0.star = 1; s0.shopCost = 1;
    s0.availability = SlotAvailability::Available; s0.offerToken = 9001;
    PickShopSlot s1 = s0; s1.slotIndex = 1; s1.poolKey = 301; s1.shopCost = 3;
    PickShopSlot s2 = s0; s2.slotIndex = 2; s2.poolKey = 401; s2.shopCost = 4;
    PickShopSlot s3 = s0; s3.slotIndex = 3; s3.poolKey = 201; s3.shopCost = 2;
    s3.offerToken = 9004;
    ctx.shopSlots = {s0, s1, s2, s3};

    // Replaces legacy "leftmost wishlist slot is taken" assertion: wishlist priority beats slot order.
    BuyDecision d1 = picker.evaluate(ctx);
    check(d1.buy && d1.slotIndex == 3 && d1.reason == HoldReason::None && d1.unlockShop == false &&
              d1.offerToken == 9004,
          "wishlist {201,101} picks slot 3 (201), not leftmost slot 0");

    // goldFloor filter falls through to next wish: 2-cost 201 leaves 5-2=3 < 4, 1-cost 101 leaves 5-1=4 >= 4.
    ctx.gold = 5;
    cfg.goldFloor = 4;
    check(picker.setConfig(cfg), "goldFloor=4 config accepted");
    BuyDecision d2 = picker.evaluate(ctx);
    check(d2.buy && d2.slotIndex == 0 && d2.expectedCost == 1,
          "goldFloor=4 skips 201 (would leave 3) and buys 101 in slot 0");
}

} // namespace

int main(int argc, char** argv) {
    const std::string samplePath = (argc > 1 && argv[1] != nullptr) ? argv[1] : "data/table.sample.txt";
    std::printf("countertest sample=%s\n", samplePath.c_str());
    testSampleTable(samplePath);
    testOddsAndChampionsValidation();
    testLoadTableAtomicity();
    testRecountHandComputed(samplePath);
    testPickerLegacyCounterCases();

    if (g_failed == 0) {
        std::printf("ALL PASS (0 failed)\n");
        std::printf("checks passed: %d\n", g_passed);
        return 0;
    }
    std::printf("FAILED (%d failed)\n", g_failed);
    return 1;
}
