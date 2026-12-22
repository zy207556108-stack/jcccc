// Buy decision for the auto-pick: which shop slot, if any, to take this tick.
// Pure logic; the caller performs the purchase and feeds back a fresh Snapshot.
#pragma once

#include <cstdint>
#include <vector>

#include "counter/pool.h"

namespace jcc::pick {

inline constexpr int kMaxCopies = 9; // one-star equivalents in a three-star unit

struct Config {
    std::vector<int32_t> wishlist; // champion ids to take whenever they appear
    int goldFloor = 0;             // never spend below this much gold
};

class Picker {
public:
    explicit Picker(const counter::Pool& pool) : pool_(pool) {}

    void setConfig(Config config) { config_ = std::move(config); }
    const Config& config() const { return config_; }

    // Index into snap.ownShop of the slot to buy, left to right, or -1.
    // gold and benchFree describe the player at the moment of the decision.
    int decide(const counter::Snapshot& snap, int gold, int benchFree) const;

    // One-star equivalents of this champion on own board and bench.
    int heldCopies(const counter::Snapshot& snap, int32_t championId) const;

private:
    // True when buying one more copy completes a two-star, which frees the bench.
    bool merges(const counter::Snapshot& snap, int32_t championId) const;

    const counter::Pool& pool_;
    Config config_;
};

} // namespace jcc::pick
