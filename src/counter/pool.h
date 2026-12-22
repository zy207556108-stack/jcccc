// Card pool bookkeeping: how many copies of each champion are still available
// and how likely the next shop is to show one. Pure logic, no memory access;
// the game-specific part is filling Snapshot, which the memory layer will do.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace jcc::counter {

inline constexpr int kMaxTier = 5;   // costs 1..5
inline constexpr int kMaxLevel = 12; // levels 1..11

struct Champion {
    int32_t id = 0;
    int tier = 0; // cost, 1..5
    int pool = 0; // copies in the shared pool at game start
    std::string name;
};

struct UnitRef {
    int32_t championId = 0; // 0 = empty slot
    int star = 1;
};

// Copies a unit of this star level has taken out of the pool: a two-star is
// three one-stars, a three-star is nine. Star levels outside 1..5 count as 1.
inline int copiesForStar(int star) {
    int copies = 1;
    for (int s = 1; s < star && s < 5; ++s) copies *= 3;
    return copies;
}

// Where every copy the client can see sits right now. Rebuilt on each tick and
// recounted from scratch, so no event bookkeeping can drift out of sync.
struct Snapshot {
    std::vector<UnitRef> ownShop;   // cards still on the shop, including my own
    std::vector<UnitRef> ownBoard;
    std::vector<UnitRef> ownBench;
    std::vector<UnitRef> others;    // opponents' boards and benches, only once scouted
};

class Pool {
public:
    // Rejects the whole table on a duplicate id, a tier outside 1..5 or a
    // negative pool size, and leaves the previous table in place.
    bool setChampions(std::vector<Champion> champions);

    // Shop tier odds for one player level, in percent, e.g. level 5 =
    // {45, 33, 20, 2, 0}. Any positive entry marks the level as defined.
    void setOdds(int level, const std::array<double, kMaxTier>& tierPercent);

    void setLevel(int level) { level_ = level; }
    int level() const { return level_; }

    // Reads "champ <id> <cost> <pool> <name>" and
    // "odds <level> <t1> <t2> <t3> <t4> <t5>" lines; '#' starts a comment.
    bool loadTable(const std::string& path, std::string* error = nullptr);

    void recount(const Snapshot& snapshot);

    const Champion* find(int32_t id) const;
    int seen(int32_t id) const;      // copies known to be out of the pool
    int remaining(int32_t id) const; // pool - seen, never negative
    int tierPool(int tier) const;
    int tierSeen(int tier) const;
    int tierRemaining(int tier) const;

    // Chance that one shop slot shows this champion. Draws are modelled as
    // "pick a tier by the level odds, then a copy from what is left in that
    // tier"; a tier with nothing left is skipped and the odds renormalised.
    double slotChance(int32_t id) const;

    // Chance that a shop of `slots` draws contains at least one copy.
    double shopChance(int32_t id, int slots = 5) const;

    // Expected shop refreshes until one contains it; infinity when it cannot.
    double refreshesToHit(int32_t id, int slots = 5) const;

    const std::vector<Champion>& champions() const { return champions_; }

private:
    const std::array<double, kMaxTier>& oddsForLevel(int level) const;

    std::vector<Champion> champions_;
    std::unordered_map<int32_t, size_t> byId_;
    std::unordered_map<int32_t, int> seen_;
    std::array<int, kMaxTier> tierPool_{};
    std::array<int, kMaxTier> tierSeen_{};
    std::array<std::array<double, kMaxTier>, kMaxLevel> odds_{};
    std::array<bool, kMaxLevel> oddsDefined_{};
    int level_ = 1;
};

} // namespace jcc::counter
