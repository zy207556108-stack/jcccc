// Domain GameSnapshot for the external read-only plane (docs/00 section 3.3, ADR-014/015/018).
// Pure struct definitions + JSON (de)serialization contract. No driver or OS calls in consumers.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/json.h"

namespace jcc::game {

inline uint64_t fnv1a64(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept {
    const auto* p = static_cast<const unsigned char*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
inline uint64_t fnv1a64Str(const std::string& s, uint64_t seed = 14695981039346656037ULL) noexcept {
    return fnv1a64(s.data(), s.size(), seed);
}
inline void fnv1aMix(uint64_t& h, uint64_t v) noexcept {
    h ^= v;
    h *= 1099511628211ULL;
}

enum class EvidenceSource { MemoryLogic, MemoryUI, StaticConfig, Vision, Inferred };

struct EvidenceMeta {
    EvidenceSource source = EvidenceSource::MemoryLogic;
    uint64_t observedAtMs = 0;
    uint32_t ttlMs = 0;
    float confidence = 1.0f;
};

// Mapped from live ChessTurnStateEnum (verified via dump.cs enum values):
//   3 -> Planning (TURN_START 备战环节); 2 -> Carousel (TURN_SELECT 轮抽);
//   6,7,8,1012 -> Combat; 9,1010 -> Transition (战斗结算);
//   1,4,5,10,11,14,15,16,1000,1011,1013,1014,1015 -> Transition;
//   12 -> Settlement (TURN_USER_OUT); 13 -> PostGame (GAME_END); 0 -> Loading; else Unknown.
enum class Phase {
    Loading,
    Planning,
    Combat,
    Carousel,
    PvE,
    AugmentSelect,
    Transition,
    Settlement,
    PostGame,
    Unknown,
};

inline Phase phaseFromTurnState(int turnState) noexcept {
    switch (turnState) {
        case 3: return Phase::Planning;
        case 2: return Phase::Carousel;
        case 6: case 7: case 8: case 1012: return Phase::Combat;
        case 12: return Phase::Settlement;
        case 13: return Phase::PostGame;
        case 0: return Phase::Loading;
        case 1: case 4: case 5: case 9: case 10: case 11: case 14: case 15: case 16:
        case 1000: case 1010: case 1011: case 1013: case 1014: case 1015:
            return Phase::Transition;
        default: return Phase::Unknown;
    }
}

inline bool isMatchEndTurnState(int turnState) noexcept {
    return turnState == 12 || turnState == 13; // TURN_USER_OUT / GAME_END
}

enum class UnitOccupancyKind {
    PoolChampion,
    ShopOffer,
    Summon,
    Clone,
    Mirror,
    Unknown,
};

struct ShopSlot {
    int index = 0;           // position in _vecBuyHero list
    int iPos = -1;           // TAC_BuyHero._iPos
    bool occupied = false;
    bool sold = false;
    bool lockFlag = false;   // from verified HeroShopSlotItemProxy only
    bool lockKnown = false;
    bool shopLocked = false;
    bool shopLockedKnown = false;
    int64_t definitionId = 0; // TAC_HeroEntity._iHeroConfID (UnitTemplateId)
    int64_t poolKey = 0;      // mapped canonical pool key via IdCatalog (0 = unmapped/non-pool)
    std::string name;         // UTF-8 from IdCatalog (empty if unmapped)
    int star = 0;             // star from IdCatalog (0 unknown)
    int costTier = 0;         // cost band from IdCatalog (0 unknown)
    int cost = -1;            // TAC_BuyHero._iCostMoney (actual slot cost)
    int leftCount = -1;       // TAC_BuyHero._iLeftCount (pool snapshot mirror, NOT summed into pool!)
    int32_t entityId = 0;     // TAC_HeroEntity._iEntityID
    uint64_t bhAddr = 0;      // TAC_BuyHero object VA (diagnostic)
    bool poolPriceMatch = false;
    bool poolPriceMatchKnown = false;
    int64_t poolNodeCount = -1;       // matching CTAC_HeroKuNode.m_iCount when found
    bool poolNodeCountKnown = false;
    uint64_t offerToken = 0;          // bound to sceneEpoch + shopRevision + slotIndex/iPos/confID/entityId/bhAddr

    // UI second-plane cross-check for this slot (from BuyHeroView._listHeroRoot -> HeroRoot fields, PC UI chain):
    uint64_t uiHeroRootAddr = 0;      // HeroRoot object VA when matched
    bool uiSlotMatched = false;       // UI HeroRoot linked to this logical TAC_BuyHero and slot index consistent
    uint64_t uiMoneyTextObj = 0;      // Text component VA for HeroRoot.<MoneyText>
    std::string uiMoneyText;          // raw Il2CppString content (UTF-8) when read
    int uiMoneyValue = -1;            // parsed integer from uiMoneyText (-1 if unparseable/unavailable)
    bool uiMoneyMatches = false;      // uiMoneyValue == cost (iCostMoney)
    std::string uiNameText;           // raw Il2CppString from HeroRoot.<NameText> (UTF-8) for user cross-check
};

struct UnitInstance {
    uint64_t instanceUid = 0; // derived from entityId/object address for same-round dedupe
    uint64_t objectAddr = 0;
    int32_t entityId = 0;
    int64_t definitionId = 0;
    int64_t poolKey = 0;
    int star = 1;
    int costTier = 0;
    std::string name;
    UnitOccupancyKind kind = UnitOccupancyKind::Unknown;
    bool poolEligible = false;   // static candidate AND (if live pool keys known) in live pool key set
    bool lockedForMerge = false;
    bool isMirror = false;
    int64_t ownerChairId = -1;   // owning player's chair/seat id (key in m_vecPlayer)
    bool onBench = false;        // true = bench (备战席), false = board (棋盘)
    int row = -1;
    int col = -1;
    int pos = -1;                // m_iPos / _iWaitPos linear position if available
};

struct PlayerState {
    int32_t chairId = -1;        // key in m_vecPlayer / i8ChairId
    int32_t playerId = 0;        // RealPlayerID / i16PlayerId when read (0 default)
    uint64_t objectAddr = 0;     // CPlayer* VA (diagnostic)
    bool alive = true;           // life > 0 or elimination flags when read (see aliveKnown)
    bool aliveKnown = false;
    bool isLocal = false;
    bool isMirror = false;       // always false for entries from m_vecPlayer; m_mirroPlayer excluded
    std::optional<int> hp;
    std::optional<int> level;
    std::optional<int> exp;
    std::optional<int> gold;     // only populated for local or validated mirror; opponents often unknown
    bool cryptoValidated = false;
    bool boardObserved = false;
    bool benchObserved = false;
    uint64_t lastSeenBoardMs = 0;
    uint64_t lastSeenBenchMs = 0;
    uint64_t eliminatedAtMs = 0;
    int benchCapacity = 0;
};

struct PoolNodeInfo {
    int32_t mapKey = 0;     // inner map key in m_mapQualityHeroKu
    int32_t confID = 0;     // CTAC_HeroKuNode.m_iHeroConfID (verified mapKey == confID on pool nodes)
    int32_t quality = 0;    // m_iHeroQuality (1..5 cost band)
    int32_t weight = 0;     // m_iWeight
    int32_t count = 0;      // m_iCount (shared pool remaining main plane)
    int32_t initCount = 0;  // m_iInitCount (verified 30/25/18/10/9)
    int64_t poolKey = 0;    // canonical pool key (= m_iHeroConfID for pool nodes)
};

struct PoolQualitySummary {
    int kinds = 0;
    int64_t sumCount = 0;
    int64_t sumInit = 0;
};

struct GameSnapshot {
    // Local sequence & epochs
    uint64_t localSeq = 0;
    uint64_t processEpoch = 0;
    uint64_t sceneEpoch = 0;
    uint64_t shopRevision = 0;       // increments when shop semantic fingerprint changes
    uint64_t semanticHash = 0;       // hash of shop + gold + level + root identity semantics
    uint64_t capturedAtMs = 0;       // steady_clock ms
    uint64_t captureDurationMs = 0;
    uint64_t ttlMs = 500;

    bool stale = true;
    std::string staleReason;
    bool inMatch = false;
    bool validForRead = false;       // critical logic fields read & validated & roots consistent
    bool validForAuto = false;       // all stricter gates + enableAutoEligibility; default false in Advise mode
    bool layoutVerified = false;    // critical FieldInfo offsets verified (and matched baseline if enforced)

    std::vector<std::string> conflicts; // cross-plane conflicts (e.g. UI gold != decrypted gold)
    std::vector<std::string> warnings;

    // Process identity
    uint32_t pid = 0;
    uint64_t cr3 = 0;
    uint64_t gaBase = 0;
    uint64_t processStartTime = 0;

    // Roots & phase
    uint64_t csoAddr = 0;
    uint64_t playerMgrAddr = 0;
    uint64_t localPlayerAddr = 0;
    uint64_t heroPoolAddr = 0;
    std::string csoClassName;
    int mySeatId = -1;
    int turnState = -999;
    Phase phase = Phase::Unknown;

    // Match identity (for CSoGame address reuse detection across matches)
    std::string roomId;
    std::string battleId;
    int sceneId = 0;
    int32_t gameStartTime = 0;
    std::string matchKey;            // hash/id string combining roomId/battleId/sceneId/gameStartTime/cso identity

    // Local player economy (logic main plane + crypto/mirror validation)
    int gold = -1;
    int level = -1;
    int exp = -1;
    int hp = -1;
    int goldMirror = 0;
    int expMirror = 0;
    int lifeMirror = 0;
    int levelMirror = -1;
    bool cryptoRemaindersOk = false;
    bool goldMirrorMatch = false;
    bool expMirrorMatch = false;
    bool lifeMirrorMatch = false;
    uint32_t cryptoM = 0;
    uint32_t cryptoX = 0;
    std::optional<int> refreshCost;  // CostData.CostValue via live FieldInfo when read succeeds
    bool shopLocked = false;
    bool shopLockKnown = false;
    int unitCap = -1;
    int benchCapacity = 0;

    // UI second plane for gold (CoinInfoView -> <goldCount> Text -> m_Text Il2CppString)
    bool uiGoldAvailable = false;
    std::string uiGoldText;
    int uiGoldValue = -1;
    bool uiGoldMatches = false;      // true only when uiGoldAvailable and parsed value == gold
    uint64_t coinViewAddr = 0;       // diagnostic addresses (not used across sceneEpoch)
    uint64_t goldTextAddr = 0;

    // Shop plane
    std::vector<ShopSlot> shop;
    int shopListSize = -1;           // raw _vecBuyHero _size (5 in prep, can be 0 or 5 in combat)
    std::vector<uint64_t> uiProxyAddrs;
    int uiProxiesMatched = 0;        // proxies whose _buyHeroData matches a current shop item VA

    // PC UI chain via StoreViewDynamicLoadCore.s_active -> _host -> _buyHeroViewRef (BuyHeroView)
    uint64_t buyHeroViewAddr = 0;    // cached/validated BuyHeroView instance VA (0 when not located)
    int uiShopSlotsChecked = 0;      // number of UI HeroRoot slots linked & cross-checked this snapshot
    int uiShopSlotsMatched = 0;      // number of those matching logical shop slot (pointer/iPos/cost)

    // Shared pool plane (CTAC_HeroPool of local player — primary pool m_iCount source)
    std::vector<PoolNodeInfo> poolNodes;
    std::map<int, std::array<int, 5>> levelWeightsPercent;
    std::vector<int> localLevelWeightsPercent;
    std::map<int, PoolQualitySummary> poolSummaryByQuality;
    uint64_t lastPoolReadAtMs = 0;   // steady ms when pool tree was last refreshed (0 if not in this snapshot)

    // Players (ONLY from m_vecPlayer, never m_mirroPlayer) and normalized unit table
    std::vector<PlayerState> players;
    std::vector<UnitInstance> units;
    int mVecPlayerCount = 0;         // internalCount of m_vecPlayer map
    int mirrorPlayerCount = -1;      // internalCount of m_mirroPlayer map (-1 unknown)

    // Per-capture IO budget delta
    uint64_t tickReadCalls = 0;
    uint64_t tickScatterCalls = 0;
    uint64_t tickBytesRequested = 0;

    bool isFresh(uint64_t nowMonoMs) const noexcept {
        return validForRead && !stale && nowMonoMs >= capturedAtMs &&
               (nowMonoMs - capturedAtMs) <= ttlMs;
    }
};

// Abstract snapshot source used by app::RuntimeController (allows offline scripted sources in tests).
class ISnapshotSource {
public:
    virtual ~ISnapshotSource() = default;
    virtual bool bindProcess(uint32_t pid, uint64_t expectedStartTime = 0) = 0;
    virtual void unbind() = 0;
    virtual bool isBound() const = 0;
    virtual uint32_t pid() const = 0;
    virtual GameSnapshot poll() = 0;
    virtual uint64_t sceneEpoch() const = 0;
    virtual uint64_t processEpoch() const = 0;
    virtual const std::string& lastError() const = 0;
};

std::string snapshotToJson(const GameSnapshot& snap, int indent = 2);
bool gameSnapshotFromJson(const json::Value& v, GameSnapshot& out, std::string* error = nullptr);
inline bool gameSnapshotFromJsonText(const std::string& text, GameSnapshot& out, std::string* error = nullptr) {
    auto v = json::Value::parse(text, error);
    if (!v.has_value()) return false;
    return gameSnapshotFromJson(*v, out, error);
}

} // namespace jcc::game
