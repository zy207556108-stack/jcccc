// Pure adapter GameSnapshot -> counter input view (docs/00 section 3.4, docs/04 D10-D13).
// No driver/OS calls. Excludes mirrors, non-pool units, stale opponent holdings handled by Pool::recount.
#pragma once

#include <cstdint>

#include "counter/id_catalog.h"
#include "counter/pool.h"
#include "game/snapshot_types.h"

namespace jcc::game {

// Converts normalized snapshot units/shop into counter::Snapshot:
//  - ownBoard / ownBench from snap.units where ownerChairId == snap.mySeatId (isLocal) and !isMirror
//  - ownShop from snap.shop (occupied offers with poolKey>0; leftCount NOT added as copies — each slot is
//    an offer entry; Pool treats ownShop as separate reservation view per D13)
//  - others keyed by player chairId/playerId from snap.players (excluding isMirror / local); units mapped
//    by ownerChairId into board/bench; alive/aliveKnown/benchObserved/boardObserved/lastSeen timestamps copied
//  - UnitRef fields: championId = (int32_t)definitionId, poolKey = unit.poolKey, star = unit.star,
//    instanceUid = unit.instanceUid, kind mapped (PoolChampion/ShopOffering/Summon/SkillClone/Mirror/UnknownKind),
//    poolEligible = unit.poolEligible, isMirror = unit.isMirror.
counter::Snapshot toCounterSnapshot(const GameSnapshot& snap,
                                    const counter::IdCatalog& catalog,
                                    bool includeOpponentBenchUnobservedAsStale = true);

// Populates an already-loaded Pool with level and live CTAC_HeroPool m_iCount direct counts from snapshot:
//  - pool.setLevel(snap.level) when snap.level >= 1
//  - builds map poolKey -> {count, initCount} from snap.poolNodes (poolKey = poolNodes[i].poolKey or confID)
//    and calls pool.setLivePoolCounts(...) (empty vector clears live counts)
void applySnapshotToPoolCounts(const GameSnapshot& snap, counter::Pool& pool);

} // namespace jcc::game
