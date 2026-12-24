#include "game/snapshot_types.h"

#include <charconv>
#include <string>
#include <utility>

namespace jcc::game {
namespace {

using json::Value;

const char* phaseName(Phase p) noexcept {
    switch (p) {
        case Phase::Loading: return "Loading";
        case Phase::Planning: return "Planning";
        case Phase::Combat: return "Combat";
        case Phase::Carousel: return "Carousel";
        case Phase::PvE: return "PvE";
        case Phase::AugmentSelect: return "AugmentSelect";
        case Phase::Transition: return "Transition";
        case Phase::Settlement: return "Settlement";
        case Phase::PostGame: return "PostGame";
        case Phase::Unknown: return "Unknown";
    }
    return "Unknown";
}

Phase phaseFromName(const std::string& s) noexcept {
    if (s == "Loading") return Phase::Loading;
    if (s == "Planning") return Phase::Planning;
    if (s == "Combat") return Phase::Combat;
    if (s == "Carousel") return Phase::Carousel;
    if (s == "PvE") return Phase::PvE;
    if (s == "AugmentSelect") return Phase::AugmentSelect;
    if (s == "Transition") return Phase::Transition;
    if (s == "Settlement") return Phase::Settlement;
    if (s == "PostGame") return Phase::PostGame;
    return Phase::Unknown;
}

Phase phaseFromCode(int code) noexcept {
    if (code < static_cast<int>(Phase::Loading) || code > static_cast<int>(Phase::Unknown)) return Phase::Unknown;
    return static_cast<Phase>(code);
}

const char* unitKindName(UnitOccupancyKind k) noexcept {
    switch (k) {
        case UnitOccupancyKind::PoolChampion: return "PoolChampion";
        case UnitOccupancyKind::ShopOffer: return "ShopOffer";
        case UnitOccupancyKind::Summon: return "Summon";
        case UnitOccupancyKind::Clone: return "Clone";
        case UnitOccupancyKind::Mirror: return "Mirror";
        case UnitOccupancyKind::Unknown: return "Unknown";
    }
    return "Unknown";
}

UnitOccupancyKind unitKindFromName(const std::string& s) noexcept {
    if (s == "PoolChampion") return UnitOccupancyKind::PoolChampion;
    if (s == "ShopOffer") return UnitOccupancyKind::ShopOffer;
    if (s == "Summon") return UnitOccupancyKind::Summon;
    if (s == "Clone") return UnitOccupancyKind::Clone;
    if (s == "Mirror") return UnitOccupancyKind::Mirror;
    return UnitOccupancyKind::Unknown;
}

UnitOccupancyKind unitKindFromCode(int code) noexcept {
    if (code < static_cast<int>(UnitOccupancyKind::PoolChampion) ||
        code > static_cast<int>(UnitOccupancyKind::Unknown)) {
        return UnitOccupancyKind::Unknown;
    }
    return static_cast<UnitOccupancyKind>(code);
}

void setU64(Value& o, const char* k, uint64_t v) { o.set(k, Value::numU(v)); }
void setI64(Value& o, const char* k, int64_t v) { o.set(k, Value::num(v)); }
void setInt(Value& o, const char* k, int v) { o.set(k, Value::num(static_cast<int64_t>(v))); }
void setBool(Value& o, const char* k, bool v) { o.set(k, Value::boolean(v)); }
void setStr(Value& o, const char* k, const std::string& v) { o.set(k, Value::str(v)); }

void setOptInt(Value& o, const char* k, const std::optional<int>& v) {
    o.set(k, v.has_value() ? Value::num(static_cast<int64_t>(*v)) : Value());
}

Value strArray(const std::vector<std::string>& v) {
    Value a = Value::array();
    for (const auto& s : v) a.push(Value::str(s));
    return a;
}

Value intArray(const std::vector<int>& v) {
    Value a = Value::array();
    for (int x : v) a.push(Value::num(static_cast<int64_t>(x)));
    return a;
}

int iField(const Value& o, const char* k, int cur) {
    return (o.contains(k) && o[k].isNumber()) ? o[k].asInt(cur) : cur;
}
int32_t i32Field(const Value& o, const char* k, int32_t cur) {
    return (o.contains(k) && o[k].isNumber()) ? static_cast<int32_t>(o[k].asInt(static_cast<int>(cur))) : cur;
}
int64_t i64Field(const Value& o, const char* k, int64_t cur) {
    return (o.contains(k) && o[k].isNumber()) ? o[k].asInt64(cur) : cur;
}
uint64_t u64Field(const Value& o, const char* k, uint64_t cur) {
    return (o.contains(k) && o[k].isNumber()) ? o[k].asUint64(cur) : cur;
}
bool bField(const Value& o, const char* k, bool cur) {
    return (o.contains(k) && o[k].isBool()) ? o[k].asBool(cur) : cur;
}
std::string sField(const Value& o, const char* k, const std::string& cur) {
    return (o.contains(k) && o[k].isString()) ? o[k].asString() : cur;
}
std::optional<int> optIntField(const Value& o, const char* k, const std::optional<int>& cur) {
    if (!o.contains(k)) return cur;
    if (o[k].isNull()) return std::nullopt;
    if (o[k].isNumber()) return o[k].asInt();
    return cur;
}

bool readStrVec(const Value& o, const char* k, std::vector<std::string>& dst, std::string* err) {
    if (!o.contains(k)) return true;
    if (!o[k].isArray()) {
        if (err) *err = std::string("field '") + k + "' must be an array";
        return false;
    }
    std::vector<std::string> out;
    for (const auto& it : o[k].items()) {
        if (it.isString()) out.push_back(it.asString());
    }
    dst = std::move(out);
    return true;
}

bool readObjVec(const Value& o, const char* k, std::vector<Value>& dst, std::string* err) {
    if (!o.contains(k)) return true;
    if (!o[k].isArray()) {
        if (err) *err = std::string("field '") + k + "' must be an array";
        return false;
    }
    dst.clear();
    size_t idx = 0;
    for (const auto& it : o[k].items()) {
        if (!it.isObject()) {
            if (err) *err = std::string("field '") + k + "' element [" + std::to_string(idx) + "] must be an object";
            return false;
        }
        dst.push_back(it);
        ++idx;
    }
    return true;
}

Value shopSlotToJson(const ShopSlot& s) {
    Value o = Value::object();
    setInt(o, "index", s.index);
    setInt(o, "iPos", s.iPos);
    setBool(o, "occupied", s.occupied);
    setBool(o, "sold", s.sold);
    setBool(o, "lockFlag", s.lockFlag);
    setBool(o, "lockKnown", s.lockKnown);
    setBool(o, "shopLocked", s.shopLocked);
    setBool(o, "shopLockedKnown", s.shopLockedKnown);
    setI64(o, "definitionId", s.definitionId);
    setI64(o, "poolKey", s.poolKey);
    setStr(o, "name", s.name);
    setInt(o, "star", s.star);
    setInt(o, "costTier", s.costTier);
    setInt(o, "cost", s.cost);
    setInt(o, "leftCount", s.leftCount);
    setInt(o, "entityId", s.entityId);
    setU64(o, "bhAddr", s.bhAddr);
    setBool(o, "poolPriceMatch", s.poolPriceMatch);
    setBool(o, "poolPriceMatchKnown", s.poolPriceMatchKnown);
    setI64(o, "poolNodeCount", s.poolNodeCount);
    setBool(o, "poolNodeCountKnown", s.poolNodeCountKnown);
    setU64(o, "offerToken", s.offerToken);
    setU64(o, "uiHeroRootAddr", s.uiHeroRootAddr);
    setBool(o, "uiSlotMatched", s.uiSlotMatched);
    setU64(o, "uiMoneyTextObj", s.uiMoneyTextObj);
    setStr(o, "uiMoneyText", s.uiMoneyText);
    setInt(o, "uiMoneyValue", s.uiMoneyValue);
    setBool(o, "uiMoneyMatches", s.uiMoneyMatches);
    setStr(o, "uiNameText", s.uiNameText);
    return o;
}

ShopSlot shopSlotFromJson(const Value& o) {
    ShopSlot s;
    s.index = iField(o, "index", s.index);
    s.iPos = iField(o, "iPos", s.iPos);
    s.occupied = bField(o, "occupied", s.occupied);
    s.sold = bField(o, "sold", s.sold);
    s.lockFlag = bField(o, "lockFlag", s.lockFlag);
    s.lockKnown = bField(o, "lockKnown", s.lockKnown);
    s.shopLocked = bField(o, "shopLocked", s.shopLocked);
    s.shopLockedKnown = bField(o, "shopLockedKnown", s.shopLockedKnown);
    s.definitionId = i64Field(o, "definitionId", s.definitionId);
    s.poolKey = i64Field(o, "poolKey", s.poolKey);
    s.name = sField(o, "name", s.name);
    s.star = iField(o, "star", s.star);
    s.costTier = iField(o, "costTier", s.costTier);
    s.cost = iField(o, "cost", s.cost);
    s.leftCount = iField(o, "leftCount", s.leftCount);
    s.entityId = i32Field(o, "entityId", s.entityId);
    s.bhAddr = u64Field(o, "bhAddr", s.bhAddr);
    s.poolPriceMatch = bField(o, "poolPriceMatch", s.poolPriceMatch);
    s.poolPriceMatchKnown = bField(o, "poolPriceMatchKnown", s.poolPriceMatchKnown);
    s.poolNodeCount = i64Field(o, "poolNodeCount", s.poolNodeCount);
    s.poolNodeCountKnown = bField(o, "poolNodeCountKnown", s.poolNodeCountKnown);
    s.offerToken = u64Field(o, "offerToken", s.offerToken);
    s.uiHeroRootAddr = u64Field(o, "uiHeroRootAddr", s.uiHeroRootAddr);
    s.uiSlotMatched = bField(o, "uiSlotMatched", s.uiSlotMatched);
    s.uiMoneyTextObj = u64Field(o, "uiMoneyTextObj", s.uiMoneyTextObj);
    s.uiMoneyText = sField(o, "uiMoneyText", s.uiMoneyText);
    s.uiMoneyValue = iField(o, "uiMoneyValue", s.uiMoneyValue);
    s.uiMoneyMatches = bField(o, "uiMoneyMatches", s.uiMoneyMatches);
    s.uiNameText = sField(o, "uiNameText", s.uiNameText);
    return s;
}

Value unitToJson(const UnitInstance& u) {
    Value o = Value::object();
    setU64(o, "instanceUid", u.instanceUid);
    setU64(o, "objectAddr", u.objectAddr);
    setInt(o, "entityId", u.entityId);
    setI64(o, "definitionId", u.definitionId);
    setI64(o, "poolKey", u.poolKey);
    setInt(o, "star", u.star);
    setInt(o, "costTier", u.costTier);
    setStr(o, "name", u.name);
    setStr(o, "kind", unitKindName(u.kind));
    setBool(o, "poolEligible", u.poolEligible);
    setBool(o, "lockedForMerge", u.lockedForMerge);
    setBool(o, "isMirror", u.isMirror);
    setI64(o, "ownerChairId", u.ownerChairId);
    setBool(o, "onBench", u.onBench);
    setInt(o, "row", u.row);
    setInt(o, "col", u.col);
    setInt(o, "pos", u.pos);
    return o;
}

UnitInstance unitFromJson(const Value& o) {
    UnitInstance u;
    u.instanceUid = u64Field(o, "instanceUid", u.instanceUid);
    u.objectAddr = u64Field(o, "objectAddr", u.objectAddr);
    u.entityId = i32Field(o, "entityId", u.entityId);
    u.definitionId = i64Field(o, "definitionId", u.definitionId);
    u.poolKey = i64Field(o, "poolKey", u.poolKey);
    u.star = iField(o, "star", u.star);
    u.costTier = iField(o, "costTier", u.costTier);
    u.name = sField(o, "name", u.name);
    if (o.contains("kind")) {
        if (o["kind"].isString()) u.kind = unitKindFromName(o["kind"].asString());
        else if (o["kind"].isNumber()) u.kind = unitKindFromCode(o["kind"].asInt());
    } else if (o.contains("kindCode") && o["kindCode"].isNumber()) {
        u.kind = unitKindFromCode(o["kindCode"].asInt());
    }
    u.poolEligible = bField(o, "poolEligible", u.poolEligible);
    u.lockedForMerge = bField(o, "lockedForMerge", u.lockedForMerge);
    u.isMirror = bField(o, "isMirror", u.isMirror);
    u.ownerChairId = i64Field(o, "ownerChairId", u.ownerChairId);
    u.onBench = bField(o, "onBench", u.onBench);
    u.row = iField(o, "row", u.row);
    u.col = iField(o, "col", u.col);
    u.pos = iField(o, "pos", u.pos);
    return u;
}

Value playerToJson(const PlayerState& p) {
    Value o = Value::object();
    setInt(o, "chairId", p.chairId);
    setInt(o, "playerId", p.playerId);
    setU64(o, "objectAddr", p.objectAddr);
    setBool(o, "alive", p.alive);
    setBool(o, "aliveKnown", p.aliveKnown);
    setBool(o, "isLocal", p.isLocal);
    setBool(o, "isMirror", p.isMirror);
    setOptInt(o, "hp", p.hp);
    setOptInt(o, "level", p.level);
    setOptInt(o, "exp", p.exp);
    setOptInt(o, "gold", p.gold);
    setBool(o, "cryptoValidated", p.cryptoValidated);
    setBool(o, "boardObserved", p.boardObserved);
    setBool(o, "benchObserved", p.benchObserved);
    setU64(o, "lastSeenBoardMs", p.lastSeenBoardMs);
    setU64(o, "lastSeenBenchMs", p.lastSeenBenchMs);
    setU64(o, "eliminatedAtMs", p.eliminatedAtMs);
    setInt(o, "benchCapacity", p.benchCapacity);
    return o;
}

PlayerState playerFromJson(const Value& o) {
    PlayerState p;
    p.chairId = i32Field(o, "chairId", p.chairId);
    p.playerId = i32Field(o, "playerId", p.playerId);
    p.objectAddr = u64Field(o, "objectAddr", p.objectAddr);
    p.alive = bField(o, "alive", p.alive);
    p.aliveKnown = bField(o, "aliveKnown", p.aliveKnown);
    p.isLocal = bField(o, "isLocal", p.isLocal);
    p.isMirror = bField(o, "isMirror", p.isMirror);
    p.hp = optIntField(o, "hp", p.hp);
    p.level = optIntField(o, "level", p.level);
    p.exp = optIntField(o, "exp", p.exp);
    p.gold = optIntField(o, "gold", p.gold);
    p.cryptoValidated = bField(o, "cryptoValidated", p.cryptoValidated);
    p.boardObserved = bField(o, "boardObserved", p.boardObserved);
    p.benchObserved = bField(o, "benchObserved", p.benchObserved);
    p.lastSeenBoardMs = u64Field(o, "lastSeenBoardMs", p.lastSeenBoardMs);
    p.lastSeenBenchMs = u64Field(o, "lastSeenBenchMs", p.lastSeenBenchMs);
    p.eliminatedAtMs = u64Field(o, "eliminatedAtMs", p.eliminatedAtMs);
    p.benchCapacity = iField(o, "benchCapacity", p.benchCapacity);
    return p;
}

Value poolNodeToJson(const PoolNodeInfo& n) {
    Value o = Value::object();
    setInt(o, "mapKey", n.mapKey);
    setInt(o, "confID", n.confID);
    setInt(o, "quality", n.quality);
    setInt(o, "weight", n.weight);
    setInt(o, "count", n.count);
    setInt(o, "initCount", n.initCount);
    setI64(o, "poolKey", n.poolKey);
    return o;
}

PoolNodeInfo poolNodeFromJson(const Value& o) {
    PoolNodeInfo n;
    n.mapKey = i32Field(o, "mapKey", n.mapKey);
    n.confID = i32Field(o, "confID", n.confID);
    n.quality = i32Field(o, "quality", n.quality);
    n.weight = i32Field(o, "weight", n.weight);
    n.count = i32Field(o, "count", n.count);
    n.initCount = i32Field(o, "initCount", n.initCount);
    n.poolKey = i64Field(o, "poolKey", n.poolKey);
    return n;
}

} // namespace

std::string snapshotToJson(const GameSnapshot& s, int indent) {
    Value o = Value::object();
    setInt(o, "schema", 1);

    setU64(o, "localSeq", s.localSeq);
    setU64(o, "processEpoch", s.processEpoch);
    setU64(o, "sceneEpoch", s.sceneEpoch);
    setU64(o, "shopRevision", s.shopRevision);
    setU64(o, "semanticHash", s.semanticHash);
    setU64(o, "capturedAtMs", s.capturedAtMs);
    setU64(o, "captureDurationMs", s.captureDurationMs);
    setU64(o, "ttlMs", s.ttlMs);

    setBool(o, "stale", s.stale);
    setStr(o, "staleReason", s.staleReason);
    setBool(o, "inMatch", s.inMatch);
    setBool(o, "validForRead", s.validForRead);
    setBool(o, "validForAuto", s.validForAuto);
    setBool(o, "layoutVerified", s.layoutVerified);

    o.set("conflicts", strArray(s.conflicts));
    o.set("warnings", strArray(s.warnings));

    setInt(o, "pid", static_cast<int64_t>(s.pid));
    setU64(o, "cr3", s.cr3);
    setU64(o, "gaBase", s.gaBase);
    setU64(o, "processStartTime", s.processStartTime);

    setU64(o, "csoAddr", s.csoAddr);
    setU64(o, "playerMgrAddr", s.playerMgrAddr);
    setU64(o, "localPlayerAddr", s.localPlayerAddr);
    setU64(o, "heroPoolAddr", s.heroPoolAddr);
    setStr(o, "csoClassName", s.csoClassName);
    setInt(o, "mySeatId", s.mySeatId);
    setInt(o, "turnState", s.turnState);
    setStr(o, "phase", phaseName(s.phase));
    setInt(o, "phaseCode", static_cast<int>(s.phase));

    setStr(o, "roomId", s.roomId);
    setStr(o, "battleId", s.battleId);
    setInt(o, "sceneId", s.sceneId);
    setInt(o, "gameStartTime", s.gameStartTime);
    setStr(o, "matchKey", s.matchKey);

    setInt(o, "gold", s.gold);
    setInt(o, "level", s.level);
    setInt(o, "exp", s.exp);
    setInt(o, "hp", s.hp);
    setInt(o, "goldMirror", s.goldMirror);
    setInt(o, "expMirror", s.expMirror);
    setInt(o, "lifeMirror", s.lifeMirror);
    setInt(o, "levelMirror", s.levelMirror);
    setBool(o, "cryptoRemaindersOk", s.cryptoRemaindersOk);
    setBool(o, "goldMirrorMatch", s.goldMirrorMatch);
    setBool(o, "expMirrorMatch", s.expMirrorMatch);
    setBool(o, "lifeMirrorMatch", s.lifeMirrorMatch);
    setU64(o, "cryptoM", s.cryptoM);
    setU64(o, "cryptoX", s.cryptoX);
    setOptInt(o, "refreshCost", s.refreshCost);
    setBool(o, "shopLocked", s.shopLocked);
    setBool(o, "shopLockKnown", s.shopLockKnown);
    setInt(o, "unitCap", s.unitCap);
    setInt(o, "benchCapacity", s.benchCapacity);

    setBool(o, "uiGoldAvailable", s.uiGoldAvailable);
    setStr(o, "uiGoldText", s.uiGoldText);
    setInt(o, "uiGoldValue", s.uiGoldValue);
    setBool(o, "uiGoldMatches", s.uiGoldMatches);
    setU64(o, "coinViewAddr", s.coinViewAddr);
    setU64(o, "goldTextAddr", s.goldTextAddr);

    Value shop = Value::array();
    for (const auto& slot : s.shop) shop.push(shopSlotToJson(slot));
    o.set("shop", std::move(shop));
    setInt(o, "shopListSize", s.shopListSize);

    Value proxies = Value::array();
    for (uint64_t p : s.uiProxyAddrs) proxies.push(Value::numU(p));
    o.set("uiProxyAddrs", std::move(proxies));
    setInt(o, "uiProxiesMatched", s.uiProxiesMatched);

    setU64(o, "buyHeroViewAddr", s.buyHeroViewAddr);
    setInt(o, "uiShopSlotsChecked", s.uiShopSlotsChecked);
    setInt(o, "uiShopSlotsMatched", s.uiShopSlotsMatched);

    Value nodes = Value::array();
    for (const auto& n : s.poolNodes) nodes.push(poolNodeToJson(n));
    o.set("poolNodes", std::move(nodes));

    Value lw = Value::object();
    for (const auto& [level, arr] : s.levelWeightsPercent) {
        Value row = Value::array();
        for (int v : arr) row.push(Value::num(static_cast<int64_t>(v)));
        lw.set(std::to_string(level), std::move(row));
    }
    o.set("levelWeightsPercent", std::move(lw));
    o.set("localLevelWeightsPercent", intArray(s.localLevelWeightsPercent));

    Value psum = Value::object();
    for (const auto& [q, sum] : s.poolSummaryByQuality) {
        Value row = Value::object();
        setInt(row, "kinds", sum.kinds);
        setI64(row, "sumCount", sum.sumCount);
        setI64(row, "sumInit", sum.sumInit);
        psum.set(std::to_string(q), std::move(row));
    }
    o.set("poolSummaryByQuality", std::move(psum));
    setU64(o, "lastPoolReadAtMs", s.lastPoolReadAtMs);

    Value players = Value::array();
    for (const auto& p : s.players) players.push(playerToJson(p));
    o.set("players", std::move(players));

    Value units = Value::array();
    for (const auto& u : s.units) units.push(unitToJson(u));
    o.set("units", std::move(units));

    setInt(o, "mVecPlayerCount", s.mVecPlayerCount);
    setInt(o, "mirrorPlayerCount", s.mirrorPlayerCount);

    setU64(o, "tickReadCalls", s.tickReadCalls);
    setU64(o, "tickScatterCalls", s.tickScatterCalls);
    setU64(o, "tickBytesRequested", s.tickBytesRequested);

    return o.dump(indent);
}

bool gameSnapshotFromJson(const Value& v, GameSnapshot& out, std::string* error) {
    if (error) error->clear();
    auto fail = [&](const std::string& msg) -> bool {
        if (error) *error = msg;
        return false;
    };
    if (!v.isObject()) return fail("GameSnapshot JSON root must be an object");
    if (v.contains("schema") && v["schema"].asInt(1) != 1) {
        return fail("unsupported GameSnapshot schema: " + std::to_string(v["schema"].asInt(-1)));
    }

    GameSnapshot s;

    std::vector<Value> shopRaw, unitRaw, playerRaw, poolRaw;
    if (!readObjVec(v, "shop", shopRaw, error)) return false;
    if (!readObjVec(v, "units", unitRaw, error)) return false;
    if (!readObjVec(v, "players", playerRaw, error)) return false;
    if (!readObjVec(v, "poolNodes", poolRaw, error)) return false;
    if (!readStrVec(v, "conflicts", s.conflicts, error)) return false;
    if (!readStrVec(v, "warnings", s.warnings, error)) return false;

    if (v.contains("levelWeightsPercent") && !v["levelWeightsPercent"].isObject()) {
        return fail("field 'levelWeightsPercent' must be an object");
    }
    if (v.contains("poolSummaryByQuality") && !v["poolSummaryByQuality"].isObject()) {
        return fail("field 'poolSummaryByQuality' must be an object");
    }
    if (v.contains("localLevelWeightsPercent") && !v["localLevelWeightsPercent"].isArray()) {
        return fail("field 'localLevelWeightsPercent' must be an array");
    }
    if (v.contains("uiProxyAddrs") && !v["uiProxyAddrs"].isArray()) {
        return fail("field 'uiProxyAddrs' must be an array");
    }

    s.localSeq = u64Field(v, "localSeq", s.localSeq);
    s.processEpoch = u64Field(v, "processEpoch", s.processEpoch);
    s.sceneEpoch = u64Field(v, "sceneEpoch", s.sceneEpoch);
    s.shopRevision = u64Field(v, "shopRevision", s.shopRevision);
    s.semanticHash = u64Field(v, "semanticHash", s.semanticHash);
    s.capturedAtMs = u64Field(v, "capturedAtMs", s.capturedAtMs);
    s.captureDurationMs = u64Field(v, "captureDurationMs", s.captureDurationMs);
    s.ttlMs = u64Field(v, "ttlMs", s.ttlMs);

    s.stale = bField(v, "stale", s.stale);
    s.staleReason = sField(v, "staleReason", s.staleReason);
    s.inMatch = bField(v, "inMatch", s.inMatch);
    s.validForRead = bField(v, "validForRead", s.validForRead);
    s.validForAuto = bField(v, "validForAuto", s.validForAuto);
    s.layoutVerified = bField(v, "layoutVerified", s.layoutVerified);

    s.pid = static_cast<uint32_t>(u64Field(v, "pid", s.pid));
    s.cr3 = u64Field(v, "cr3", s.cr3);
    s.gaBase = u64Field(v, "gaBase", s.gaBase);
    s.processStartTime = u64Field(v, "processStartTime", s.processStartTime);

    s.csoAddr = u64Field(v, "csoAddr", s.csoAddr);
    s.playerMgrAddr = u64Field(v, "playerMgrAddr", s.playerMgrAddr);
    s.localPlayerAddr = u64Field(v, "localPlayerAddr", s.localPlayerAddr);
    s.heroPoolAddr = u64Field(v, "heroPoolAddr", s.heroPoolAddr);
    s.csoClassName = sField(v, "csoClassName", s.csoClassName);
    s.mySeatId = iField(v, "mySeatId", s.mySeatId);
    s.turnState = iField(v, "turnState", s.turnState);
    if (v.contains("phase")) {
        if (v["phase"].isString()) s.phase = phaseFromName(v["phase"].asString());
        else if (v["phase"].isNumber()) s.phase = phaseFromCode(v["phase"].asInt());
    } else if (v.contains("phaseCode") && v["phaseCode"].isNumber()) {
        s.phase = phaseFromCode(v["phaseCode"].asInt());
    }

    s.roomId = sField(v, "roomId", s.roomId);
    s.battleId = sField(v, "battleId", s.battleId);
    s.sceneId = iField(v, "sceneId", s.sceneId);
    s.gameStartTime = i32Field(v, "gameStartTime", s.gameStartTime);
    s.matchKey = sField(v, "matchKey", s.matchKey);

    s.gold = iField(v, "gold", s.gold);
    s.level = iField(v, "level", s.level);
    s.exp = iField(v, "exp", s.exp);
    s.hp = iField(v, "hp", s.hp);
    s.goldMirror = iField(v, "goldMirror", s.goldMirror);
    s.expMirror = iField(v, "expMirror", s.expMirror);
    s.lifeMirror = iField(v, "lifeMirror", s.lifeMirror);
    s.levelMirror = iField(v, "levelMirror", s.levelMirror);
    s.cryptoRemaindersOk = bField(v, "cryptoRemaindersOk", s.cryptoRemaindersOk);
    s.goldMirrorMatch = bField(v, "goldMirrorMatch", s.goldMirrorMatch);
    s.expMirrorMatch = bField(v, "expMirrorMatch", s.expMirrorMatch);
    s.lifeMirrorMatch = bField(v, "lifeMirrorMatch", s.lifeMirrorMatch);
    s.cryptoM = static_cast<uint32_t>(u64Field(v, "cryptoM", s.cryptoM));
    s.cryptoX = static_cast<uint32_t>(u64Field(v, "cryptoX", s.cryptoX));
    s.refreshCost = optIntField(v, "refreshCost", s.refreshCost);
    s.shopLocked = bField(v, "shopLocked", s.shopLocked);
    s.shopLockKnown = bField(v, "shopLockKnown", s.shopLockKnown);
    s.unitCap = iField(v, "unitCap", s.unitCap);
    s.benchCapacity = iField(v, "benchCapacity", s.benchCapacity);

    s.uiGoldAvailable = bField(v, "uiGoldAvailable", s.uiGoldAvailable);
    s.uiGoldText = sField(v, "uiGoldText", s.uiGoldText);
    s.uiGoldValue = iField(v, "uiGoldValue", s.uiGoldValue);
    s.uiGoldMatches = bField(v, "uiGoldMatches", s.uiGoldMatches);
    s.coinViewAddr = u64Field(v, "coinViewAddr", s.coinViewAddr);
    s.goldTextAddr = u64Field(v, "goldTextAddr", s.goldTextAddr);

    s.shop.clear();
    s.shop.reserve(shopRaw.size());
    for (const auto& e : shopRaw) s.shop.push_back(shopSlotFromJson(e));
    s.shopListSize = iField(v, "shopListSize", s.shopListSize);

    s.uiProxyAddrs.clear();
    if (v.contains("uiProxyAddrs")) {
        for (const auto& e : v["uiProxyAddrs"].items()) {
            if (e.isNumber()) s.uiProxyAddrs.push_back(e.asUint64());
        }
    }
    s.uiProxiesMatched = iField(v, "uiProxiesMatched", s.uiProxiesMatched);

    s.buyHeroViewAddr = u64Field(v, "buyHeroViewAddr", s.buyHeroViewAddr);
    s.uiShopSlotsChecked = iField(v, "uiShopSlotsChecked", s.uiShopSlotsChecked);
    s.uiShopSlotsMatched = iField(v, "uiShopSlotsMatched", s.uiShopSlotsMatched);

    s.poolNodes.clear();
    s.poolNodes.reserve(poolRaw.size());
    for (const auto& e : poolRaw) s.poolNodes.push_back(poolNodeFromJson(e));

    s.levelWeightsPercent.clear();
    if (v.contains("levelWeightsPercent")) {
        for (const auto& [ks, arr] : v["levelWeightsPercent"].members()) {
            if (!arr.isArray()) return fail("levelWeightsPercent['" + ks + "'] must be an array");
            int lv = 0;
            const auto r = std::from_chars(ks.data(), ks.data() + ks.size(), lv);
            if (r.ec != std::errc() || r.ptr != ks.data() + ks.size()) continue;
            std::array<int, 5> row{0, 0, 0, 0, 0};
            size_t i = 0;
            for (const auto& item : arr.items()) {
                if (i >= 5) break;
                if (item.isNumber()) row[i] = item.asInt(0);
                ++i;
            }
            s.levelWeightsPercent[lv] = row;
        }
    }

    s.localLevelWeightsPercent.clear();
    if (v.contains("localLevelWeightsPercent")) {
        for (const auto& item : v["localLevelWeightsPercent"].items()) {
            if (item.isNumber()) s.localLevelWeightsPercent.push_back(item.asInt(0));
        }
    }

    s.poolSummaryByQuality.clear();
    if (v.contains("poolSummaryByQuality")) {
        for (const auto& [ks, row] : v["poolSummaryByQuality"].members()) {
            if (!row.isObject()) return fail("poolSummaryByQuality['" + ks + "'] must be an object");
            int q = 0;
            const auto r = std::from_chars(ks.data(), ks.data() + ks.size(), q);
            if (r.ec != std::errc() || r.ptr != ks.data() + ks.size()) continue;
            PoolQualitySummary sum;
            sum.kinds = iField(row, "kinds", 0);
            sum.sumCount = i64Field(row, "sumCount", 0);
            sum.sumInit = i64Field(row, "sumInit", 0);
            s.poolSummaryByQuality[q] = sum;
        }
    }
    s.lastPoolReadAtMs = u64Field(v, "lastPoolReadAtMs", s.lastPoolReadAtMs);

    s.players.clear();
    s.players.reserve(playerRaw.size());
    for (const auto& e : playerRaw) s.players.push_back(playerFromJson(e));

    s.units.clear();
    s.units.reserve(unitRaw.size());
    for (const auto& e : unitRaw) s.units.push_back(unitFromJson(e));

    s.mVecPlayerCount = iField(v, "mVecPlayerCount", s.mVecPlayerCount);
    s.mirrorPlayerCount = iField(v, "mirrorPlayerCount", s.mirrorPlayerCount);

    s.tickReadCalls = u64Field(v, "tickReadCalls", s.tickReadCalls);
    s.tickScatterCalls = u64Field(v, "tickScatterCalls", s.tickScatterCalls);
    s.tickBytesRequested = u64Field(v, "tickBytesRequested", s.tickBytesRequested);

    out = std::move(s);
    return true;
}

} // namespace jcc::game
