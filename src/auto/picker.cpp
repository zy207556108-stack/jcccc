#include "auto/picker.h"

#include <algorithm>
#include <utility>

namespace jcc::pick {

int Picker::heldCopies(const counter::Snapshot& snap, int32_t championId) const {
    int copies = 0;
    const std::vector<counter::UnitRef>* sources[] = {&snap.ownBoard, &snap.ownBench};
    for (const auto* source : sources) {
        for (const counter::UnitRef& unit : *source) {
            if (unit.championId == championId) copies += counter::copiesForStar(unit.star);
        }
    }
    return copies;
}

bool Picker::merges(const counter::Snapshot& snap, int32_t championId) const {
    int oneStars = 0;
    const std::vector<counter::UnitRef>* sources[] = {&snap.ownBoard, &snap.ownBench};
    for (const auto* source : sources) {
        for (const counter::UnitRef& unit : *source) {
            if (unit.championId == championId && unit.star == 1 && ++oneStars >= 2) return true;
        }
    }
    return false;
}

int Picker::decide(const counter::Snapshot& snap, int gold, int benchFree) const {
    for (size_t slot = 0; slot < snap.ownShop.size(); ++slot) {
        const int32_t id = snap.ownShop[slot].championId;
        if (id == 0) continue;

        const auto& wishlist = config_.wishlist;
        if (std::find(wishlist.begin(), wishlist.end(), id) == wishlist.end()) continue;

        const counter::Champion* champion = pool_.find(id);
        if (!champion) continue; // no price known, cannot judge affordability

        if (gold - champion->tier < config_.goldFloor) continue;
        if (heldCopies(snap, id) >= kMaxCopies) continue; // already three-starred
        if (benchFree <= 0 && !merges(snap, id)) continue; // nowhere to put it

        return static_cast<int>(slot);
    }
    return -1;
}

} // namespace jcc::pick
