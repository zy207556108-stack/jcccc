#include "game/counter_adapter.h"

#include <algorithm>
#include <limits>
#include <map>
#include <vector>

namespace jcc::game {
namespace {

counter::OccupancyKind mapOccupancyKind(UnitOccupancyKind k) {
    switch (k) {
        case UnitOccupancyKind::PoolChampion: return counter::OccupancyKind::PoolChampion;
        case UnitOccupancyKind::ShopOffer: return counter::OccupancyKind::ShopOffering;
        case UnitOccupancyKind::Summon: return counter::OccupancyKind::Summon;
        case UnitOccupancyKind::Clone: return counter::OccupancyKind::SkillClone;
        case UnitOccupancyKind::Mirror: return counter::OccupancyKind::Mirror;
        case UnitOccupancyKind::Unknown: return counter::OccupancyKind::UnknownKind;
    }
    return counter::OccupancyKind::UnknownKind;
}

int32_t narrowDefinitionId(int64_t definitionId) {
    if (definitionId > 0 && definitionId <= std::numeric_limits<int32_t>::max()) {
        return static_cast<int32_t>(definitionId);
    }
    return 0;
}

counter::UnitRef fromInstance(const UnitInstance& u, const counter::IdCatalog& catalog) {
    counter::UnitRef r;
    r.championId = narrowDefinitionId(u.definitionId);
    r.star = u.star;
    r.poolKey = u.poolKey;
    r.instanceUid = u.instanceUid;
    r.kind = mapOccupancyKind(u.kind);
    r.poolEligible = u.poolEligible;
    r.lockedForMerge = u.lockedForMerge;
    r.isMirror = u.isMirror;
    r.costTierHint = u.costTier;
    if (r.costTierHint <= 0 && u.definitionId > 0) {
        if (const auto* def = catalog.findUnit(u.definitionId)) r.costTierHint = def->costTier;
    }
    return r;
}

} // namespace

counter::Snapshot toCounterSnapshot(const GameSnapshot& snap,
                                    const counter::IdCatalog& catalog,
                                    bool includeOpponentBenchUnobservedAsStale) {
    (void)includeOpponentBenchUnobservedAsStale; // recount already envelopes benchObserved=false opponents
    counter::Snapshot out;
    out.capturedAtMs = snap.capturedAtMs > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                           ? std::numeric_limits<int64_t>::max()
                           : static_cast<int64_t>(snap.capturedAtMs);
    out.shopSlotCount = snap.shopListSize >= 0
                            ? snap.shopListSize
                            : (snap.shop.empty() ? 5 : static_cast<int>(snap.shop.size()));

    struct PlayerUnits {
        std::vector<const UnitInstance*> board;
        std::vector<const UnitInstance*> bench;
    };
    int64_t localChair = snap.mySeatId;
    if (localChair < 0) {
        for (const auto& p : snap.players) {
            if (p.isLocal && !p.isMirror) { localChair = p.chairId; break; }
        }
    }

    std::map<int64_t, PlayerUnits> byChair;
    for (const auto& u : snap.units) {
        if (u.isMirror) continue;
        auto& pu = byChair[u.ownerChairId];
        if (u.onBench) {
            pu.bench.push_back(&u);
        } else {
            pu.board.push_back(&u);
        }

        if (localChair >= 0 && u.ownerChairId == localChair) {
            counter::UnitRef ref = fromInstance(u, catalog);
            if (!u.onBench) {
                out.ownBoard.push_back(std::move(ref));
            } else {
                out.ownBench.push_back(std::move(ref));
            }
        }
    }

    for (const auto& s : snap.shop) {
        if (!s.occupied || s.sold || s.poolKey <= 0 || s.definitionId <= 0) continue;
        counter::UnitRef r;
        r.championId = narrowDefinitionId(s.definitionId);
        r.star = s.star;
        r.poolKey = s.poolKey;
        r.instanceUid = 0;
        r.kind = counter::OccupancyKind::ShopOffering;
        r.poolEligible = true;
        r.lockedForMerge = false;
        r.isMirror = false;
        r.costTierHint = s.costTier;
        if (r.costTierHint <= 0) {
            if (const auto* def = catalog.findUnit(s.definitionId)) r.costTierHint = def->costTier;
        }
        out.ownShop.push_back(std::move(r));
    }

    for (const auto& p : snap.players) {
        if (p.isMirror) continue;
        if (p.isLocal || (localChair >= 0 && p.chairId == localChair)) continue;

        counter::PlayerObservation obs;
        obs.playerId = p.chairId;
        obs.isMirror = p.isMirror;
        obs.alive = p.alive;
        obs.aliveKnown = p.aliveKnown;
        obs.eliminationConfirmed = (!p.alive && (p.aliveKnown || p.eliminatedAtMs != 0));
        obs.boardObserved = p.boardObserved;
        obs.benchObserved = p.benchObserved;
        const uint64_t lastSeen = std::max(p.lastSeenBoardMs, p.lastSeenBenchMs);
        obs.lastSeenMs = lastSeen > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())
                             ? std::numeric_limits<int64_t>::max()
                             : static_cast<int64_t>(lastSeen);

        auto it = byChair.find(p.chairId);
        if (it != byChair.end()) {
            for (const UnitInstance* u : it->second.board) {
                obs.board.push_back(fromInstance(*u, catalog));
            }
            for (const UnitInstance* u : it->second.bench) {
                obs.bench.push_back(fromInstance(*u, catalog));
            }
        }
        out.others[p.chairId] = std::move(obs);
    }

    return out;
}

void applySnapshotToPoolCounts(const GameSnapshot& snap, counter::Pool& pool) {
    if (snap.level >= 1) pool.setLevel(snap.level);
    std::map<int64_t, std::pair<int, int>> counts;
    for (const auto& pn : snap.poolNodes) {
        const int64_t key = pn.poolKey > 0 ? pn.poolKey : static_cast<int64_t>(pn.confID);
        if (key <= 0) continue;
        counts[key] = {static_cast<int>(pn.count), static_cast<int>(pn.initCount)};
    }
    pool.setLivePoolCounts(counts);
}

} // namespace jcc::game
