#include "counter/pool.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace jcc::counter {
namespace {

constexpr int64_t kMaxTierPoolTotal = 1000000;
constexpr int kMaxCostTiers = 16;
constexpr int kMaxShopSlotsConfig = 32;

std::string trimCopy(const std::string& s) {
    const std::string ws = " \t\r\n";
    const size_t first = s.find_first_not_of(ws);
    if (first == std::string::npos) return {};
    const size_t last = s.find_last_not_of(ws);
    return s.substr(first, last - first + 1);
}

bool parseIntStrict(const std::string& s, int64_t& out) {
    if (s.empty()) return false;
    const char* begin = s.data();
    const char* end = s.data() + s.size();
    int64_t v = 0;
    auto res = std::from_chars(begin, end, v, 10);
    if (res.ec != std::errc{} || res.ptr != end) return false;
    out = v;
    return true;
}

bool parseDoubleStrict(const std::string& s, double& out) {
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        double v = std::stod(s, &pos);
        if (pos != s.size()) return false;
        if (!std::isfinite(v)) return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

bool validOddsVector(const std::vector<double>& p, size_t expectedSize) {
    if (p.size() != expectedSize || expectedSize == 0) return false;
    long double sum = 0.0L;
    for (double v : p) {
        if (!std::isfinite(v) || v < 0.0) return false;
        sum += static_cast<long double>(v);
    }
    return std::fabs(static_cast<double>(sum) - 1.0L) <= kOddsSumEps;
}

bool isNonPoolOccupancy(const UnitRef& u) {
    return u.isMirror || !u.poolEligible || u.kind == OccupancyKind::Summon ||
           u.kind == OccupancyKind::SkillClone || u.kind == OccupancyKind::Mirror ||
           u.kind == OccupancyKind::CarouselUnit;
}

int64_t clampNonNegative(int64_t v) { return v < 0 ? 0 : v; }

} // namespace

const char* estimateStatusName(EstimateStatus s) noexcept {
    switch (s) {
        case EstimateStatus::Ok: return "Ok";
        case EstimateStatus::PoolSizeUnverified: return "PoolSizeUnverified";
        case EstimateStatus::OddsUnavailable: return "OddsUnavailable";
        case EstimateStatus::PartialCoverage: return "PartialCoverage";
        case EstimateStatus::Inconsistent: return "Inconsistent";
        case EstimateStatus::UnsupportedMode: return "UnsupportedMode";
    }
    return "Inconsistent";
}

struct Pool::Impl {
    struct OddsRow {
        std::vector<double> probs01;
        bool verified = false;
    };

    std::vector<Champion> champs;
    std::unordered_map<int64_t, size_t> byId;
    std::map<int, OddsRow> oddsByLevel;
    int costTierCount = 5;
    int level = 1;
    PoolRulesConfig rules;
    bool consistent = true;

    std::map<int64_t, std::pair<int, int>> liveCounts;
    bool hasLive = false;

    // Pure recount aggregates (rebuilt from scratch on every recount; never incremented across calls).
    std::map<int64_t, int64_t> knownOut;            // owned known out (ownBoard/ownBench + fresh observed others)
    std::map<int64_t, int64_t> shopRes;             // ownShop reservation copies
    std::map<int64_t, int64_t> maybeOut;            // uncertain out copies (unconfirmed/stale/unobserved board)
    std::map<int64_t, int64_t> unobservedBenchExtra; // extra uncertainty allowance for unobserved benches
    std::set<int64_t> partialStarKeys;              // keys with unverified/unknown star pool consumption
    std::map<int, int64_t> unknownOutByTier;        // unknown poolKey occupancy copies by cost band
    int64_t unknownUnattributed = 0;
    int64_t unknownStarUnits = 0;
    double opponentBoardCoverage = 1.0;
    int freshScoutedOpponents = 0;
    int aliveOpponents = 0;
    std::vector<std::string> extraWarnings;

    void clearRecountState() {
        knownOut.clear();
        shopRes.clear();
        maybeOut.clear();
        unobservedBenchExtra.clear();
        partialStarKeys.clear();
        unknownOutByTier.clear();
        unknownUnattributed = 0;
        unknownStarUnits = 0;
        opponentBoardCoverage = 1.0;
        freshScoutedOpponents = 0;
        aliveOpponents = 0;
        extraWarnings.clear();
    }

    const Champion* findChamp(int64_t poolKey) const {
        auto it = byId.find(poolKey);
        if (it == byId.end()) return nullptr;
        return &champs[it->second];
    }

    int64_t shopResFactor() const { return rules.shopReturnBeforeRefresh ? 0 : 1; }

    std::map<int, IntInterval> computeTierIntervals() const {
        std::map<int, IntInterval> out;
        for (int t = 1; t <= costTierCount; ++t) {
            if (hasLive) {
                int64_t liveSum = 0;
                for (const auto& kv : liveCounts) {
                    const Champion* c = findChamp(kv.first);
                    if (c && c->tier == t && kv.second.first > 0) liveSum += kv.second.first;
                }
                out[t] = IntInterval{liveSum, liveSum};
                continue;
            }
            int64_t basePool = 0;
            int64_t sumKe = 0;
            int64_t sumMaxOut = 0;
            for (const auto& c : champs) {
                if (c.tier != t) continue;
                const int64_t init = c.pool;
                basePool += init;
                auto getMap = [](const std::map<int64_t, int64_t>& m, int64_t k) -> int64_t {
                    auto it = m.find(k);
                    return it == m.end() ? 0 : it->second;
                };
                const int64_t ko = getMap(knownOut, c.id);
                const int64_t sr = getMap(shopRes, c.id);
                const int64_t ke = ko + shopResFactor() * sr;
                const int64_t mo = getMap(maybeOut, c.id);
                const int64_t ub = getMap(unobservedBenchExtra, c.id);
                sumKe += ke;
                const int64_t room = init > ke ? (init - ke) : 0;
                const int64_t extra = (mo + ub > room) ? room : (mo + ub);
                const int64_t maxOut = ke + extra;
                sumMaxOut += maxOut > init ? init : maxOut;
            }
            auto uIt = unknownOutByTier.find(t);
            const int64_t unkTier = uIt == unknownOutByTier.end() ? 0 : uIt->second;
            int64_t thi = basePool > sumKe ? basePool - sumKe : 0;
            int64_t tlo = basePool > (sumMaxOut + unkTier) ? (basePool - sumMaxOut - unkTier) : 0;
            if (tlo > thi) tlo = thi;
            out[t] = IntInterval{tlo, thi};
        }
        return out;
    }

    ChampionPoolEstimate estimateFor(int64_t poolKey) const {
        ChampionPoolEstimate est;
        est.poolKey = poolKey;
        const Champion* c = findChamp(poolKey);
        if (!c) {
            est.status = EstimateStatus::PoolSizeUnverified;
            est.remainingCopies = IntInterval{0, 0};
            return est;
        }
        est.costTier = c->tier;
        const int64_t initStatic = c->pool;
        auto getMap = [](const std::map<int64_t, int64_t>& m, int64_t k) -> int64_t {
            auto it = m.find(k);
            return it == m.end() ? 0 : it->second;
        };
        est.shopReservationCopies = getMap(shopRes, poolKey);

        if (hasLive) {
            auto lIt = liveCounts.find(poolKey);
            if (lIt != liveCounts.end()) {
                const int64_t cnt = lIt->second.first;
                const int64_t initLive = lIt->second.second;
                est.initialCopies = initLive > 0 ? initLive : initStatic;
                est.visibleOutCopies = initLive >= cnt ? (initLive - cnt) : 0;
                const bool badLive = cnt < 0 || initLive < 0 || cnt > initLive;
                if (badLive || !consistent) {
                    est.status = EstimateStatus::Inconsistent;
                    est.remainingCopies = IntInterval{0, 0};
                    est.unknownOutUpper = 0;
                    return est;
                }
                // Live m_iCount is authoritative: never subtract owned or ownShop again.
                est.remainingCopies = IntInterval{cnt, cnt};
                est.unknownOutUpper = 0;
                est.status = EstimateStatus::Ok;
                return est;
            }
        }

        est.initialCopies = initStatic;
        est.visibleOutCopies = getMap(knownOut, poolKey);
        const int64_t ke = est.visibleOutCopies + shopResFactor() * est.shopReservationCopies;
        const int64_t mo = getMap(maybeOut, poolKey);
        const int64_t ub = getMap(unobservedBenchExtra, poolKey);
        int64_t uItVal = 0;
        auto uIt = unknownOutByTier.find(c->tier);
        if (uIt != unknownOutByTier.end()) uItVal = uIt->second;

        int64_t upper = initStatic > ke ? (initStatic - ke) : 0;
        const int64_t room = upper;
        const int64_t extraSum = (mo > room || ub > room - mo) ? room : (mo + ub);
        const int64_t maxOut = ke + extraSum;
        int64_t lower = 0;
        if (initStatic > maxOut) {
            const int64_t rem = initStatic - maxOut;
            lower = rem > uItVal ? (rem - uItVal) : 0;
        }
        if (lower > upper) lower = upper;
        est.remainingCopies = IntInterval{lower, upper};
        est.unknownOutUpper = upper - lower;

        if (!consistent) {
            est.status = EstimateStatus::Inconsistent;
            return est;
        }
        const bool tierPartial = (uItVal > 0) || (unknownUnattributed > 0);
        const bool keyPartial = partialStarKeys.count(poolKey) > 0 || mo > 0 || ub > 0;
        est.status = (tierPartial || keyPartial) ? EstimateStatus::PartialCoverage : EstimateStatus::Ok;
        return est;
    }
};

namespace {

OddsDistribution computePointDistViaPublic(const Pool& self, int64_t poolKey, int slots, int minCopies) {
    OddsDistribution d;
    const PoolRulesConfig& rules = self.rulesConfig();
    const int S = (slots == -1) ? rules.shopSlots : slots;
    d.shopSlots = S;
    d.minCopies = minCopies;
    if (!self.consistent()) {
        d.status = OddsStatus::Inconsistent;
        return d;
    }
    if (!self.hasOdds(self.level())) {
        d.status = OddsStatus::OddsUnavailable;
        return d;
    }
    const Champion* ch = self.find(poolKey);
    if (!ch || ch->tier < 1 || ch->tier > self.costTierCount()) {
        // Unknown poolKey is not silently assigned zero pool odds: report OddsUnavailable.
        d.status = OddsStatus::OddsUnavailable;
        return d;
    }
    auto odds = self.oddsForLevel(self.level());
    if (!odds.has_value()) {
        d.status = OddsStatus::OddsUnavailable;
        return d;
    }
    const int m = self.costTierCount();
    std::vector<int64_t> T(static_cast<size_t>(m), 0), R(static_cast<size_t>(m), 0);
    for (int t = 1; t <= m; ++t) {
        T[static_cast<size_t>(t - 1)] = std::max<int64_t>(0, self.tierRemaining(t));
    }
    const int64_t rPoint = std::max<int64_t>(0, static_cast<int64_t>(self.remaining(poolKey)));
    R[static_cast<size_t>(ch->tier - 1)] = rPoint;
    for (int i = 0; i < m; ++i) {
        if (T[static_cast<size_t>(i)] < R[static_cast<size_t>(i)]) {
            T[static_cast<size_t>(i)] = R[static_cast<size_t>(i)];
        }
    }
    return computeShopDistribution(*odds, T, R, S, minCopies, rules.renormalizeEmptyCostBands);
}

} // namespace

Pool::Pool() : impl_(std::make_shared<Impl>()) { impl_->rules.costTierCount = impl_->costTierCount; }

Pool::Pool(int costTierCount) : impl_(std::make_shared<Impl>()) {
    if (costTierCount >= 1 && costTierCount <= kMaxCostTiers) {
        impl_->costTierCount = costTierCount;
        impl_->rules.costTierCount = costTierCount;
    } else {
        impl_->rules.costTierCount = impl_->costTierCount;
    }
}

Pool::~Pool() = default;
Pool::Pool(const Pool& o) : impl_(o.impl_ ? std::make_shared<Impl>(*o.impl_) : std::make_shared<Impl>()) {}
Pool& Pool::operator=(const Pool& o) {
    if (this != &o) impl_ = o.impl_ ? std::make_shared<Impl>(*o.impl_) : std::make_shared<Impl>();
    return *this;
}
Pool::Pool(Pool&&) noexcept = default;
Pool& Pool::operator=(Pool&&) noexcept = default;

bool Pool::setCostTierCount(int m) {
    if (m < 1 || m > kMaxCostTiers) return false;
    impl_->costTierCount = m;
    impl_->rules.costTierCount = m;
    for (auto it = impl_->oddsByLevel.begin(); it != impl_->oddsByLevel.end();) {
        if (it->second.probs01.size() != static_cast<size_t>(m)) {
            it = impl_->oddsByLevel.erase(it);
        } else {
            ++it;
        }
    }
    return true;
}

int Pool::costTierCount() const { return impl_->costTierCount; }

bool Pool::setChampions(std::vector<Champion> champions) {
    if (champions.empty()) return false;
    std::unordered_map<int64_t, size_t> newById;
    std::map<int, int64_t> tierSum;
    const int m = impl_->costTierCount;
    for (size_t i = 0; i < champions.size(); ++i) {
        const Champion& c = champions[i];
        if (c.id <= 0) return false;
        if (trimCopy(c.name).empty()) return false;
        if (c.tier < 1 || c.tier > m) return false;
        if (c.pool < 0) return false;
        if (newById.contains(static_cast<int64_t>(c.id))) return false;
        newById.emplace(static_cast<int64_t>(c.id), i);
        tierSum[c.tier] += static_cast<int64_t>(c.pool);
        if (tierSum[c.tier] > kMaxTierPoolTotal) return false;
    }
    impl_->champs = std::move(champions);
    impl_->byId = std::move(newById);
    impl_->oddsByLevel.clear();
    impl_->consistent = true;
    impl_->clearRecountState();
    return true;
}

const std::vector<Champion>& Pool::champions() const { return impl_->champs; }

const Champion* Pool::find(int64_t poolKey) const { return impl_->findChamp(poolKey); }

bool Pool::setRulesConfig(const PoolRulesConfig& rules) {
    if (rules.costTierCount < 1 || rules.costTierCount > kMaxCostTiers) return false;
    if (rules.shopSlots < 1 || rules.shopSlots > kMaxShopSlotsConfig) return false;
    for (const auto& kv : rules.starRules) {
        if (kv.first < 1 || kv.second.star < 1) return false;
        if (kv.second.poolCopiesOut.has_value() && *kv.second.poolCopiesOut < 0) return false;
    }
    const bool mChanged = (rules.costTierCount != impl_->costTierCount);
    impl_->costTierCount = rules.costTierCount;
    impl_->rules = rules;
    impl_->rules.costTierCount = rules.costTierCount;
    if (mChanged) {
        for (auto it = impl_->oddsByLevel.begin(); it != impl_->oddsByLevel.end();) {
            if (it->second.probs01.size() != static_cast<size_t>(rules.costTierCount)) {
                it = impl_->oddsByLevel.erase(it);
            } else {
                ++it;
            }
        }
    }
    return true;
}

const PoolRulesConfig& Pool::rulesConfig() const { return impl_->rules; }

bool Pool::setStarRules(const std::map<int, StarRule>& rules) {
    for (const auto& kv : rules) {
        if (kv.first < 1 || kv.second.star < 1) return false;
        if (kv.second.poolCopiesOut.has_value() && *kv.second.poolCopiesOut < 0) return false;
    }
    impl_->rules.starRules = rules;
    return true;
}

std::optional<StarRule> Pool::starRule(int star) const {
    auto it = impl_->rules.starRules.find(star);
    if (it == impl_->rules.starRules.end()) return std::nullopt;
    return it->second;
}

std::optional<int64_t> Pool::poolCopiesConsumed(int star) const {
    auto it = impl_->rules.starRules.find(star);
    if (it == impl_->rules.starRules.end()) return std::nullopt;
    const StarRule& sr = it->second;
    if (!sr.verified || !sr.poolCopiesOut.has_value() || *sr.poolCopiesOut < 0) return std::nullopt;
    return sr.poolCopiesOut;
}

std::optional<int64_t> Pool::poolCopiesConsumed(bool poolEligible, int star) const {
    if (!poolEligible) return int64_t{0};
    return poolCopiesConsumed(star);
}

std::optional<int> Pool::mergeArity(int star) const {
    auto it = impl_->rules.starRules.find(star);
    if (it == impl_->rules.starRules.end()) return std::nullopt;
    const StarRule& sr = it->second;
    if (!sr.verified || sr.mergeArity < 2) return std::nullopt;
    return sr.mergeArity;
}

bool Pool::setOddsRow(int level, const std::vector<double>& tierProb01, bool verified) {
    if (level < 1) return false;
    if (!validOddsVector(tierProb01, static_cast<size_t>(impl_->costTierCount))) return false;
    impl_->oddsByLevel[level] = Impl::OddsRow{tierProb01, verified};
    return true;
}

bool Pool::setOddsPercent(int level, const std::vector<double>& tierPercent, bool verified) {
    if (level < 1) return false;
    if (tierPercent.size() != static_cast<size_t>(impl_->costTierCount)) return false;
    long double sum = 0.0L;
    std::vector<double> p01;
    p01.reserve(tierPercent.size());
    for (double v : tierPercent) {
        if (!std::isfinite(v) || v < 0.0) return false;
        sum += static_cast<long double>(v);
        p01.push_back(v / 100.0);
    }
    if (std::fabs(static_cast<double>(sum) - 100.0) > 0.01) return false;
    return setOddsRow(level, p01, verified);
}

bool Pool::setOdds(int level, const std::array<double, kMaxTier>& tierPercent) {
    if (impl_->costTierCount != kMaxTier) return false;
    std::vector<double> v(tierPercent.begin(), tierPercent.end());
    return setOddsPercent(level, v, true);
}

void Pool::setLevel(int level) { impl_->level = level; }

int Pool::level() const { return impl_->level; }

bool Pool::hasOdds(int level) const {
    if (level < 1) return false;
    auto it = impl_->oddsByLevel.find(level);
    if (it == impl_->oddsByLevel.end()) return false;
    if (!it->second.verified) return false;
    return validOddsVector(it->second.probs01, static_cast<size_t>(impl_->costTierCount));
}

EstimateStatus Pool::oddsStatus() const {
    return hasOdds(impl_->level) ? EstimateStatus::Ok : EstimateStatus::OddsUnavailable;
}

std::optional<std::vector<double>> Pool::oddsForLevel(int level) const {
    if (level < 1) return std::nullopt;
    auto it = impl_->oddsByLevel.find(level);
    if (it == impl_->oddsByLevel.end()) return std::nullopt;
    if (it->second.probs01.size() != static_cast<size_t>(impl_->costTierCount)) return std::nullopt;
    return it->second.probs01;
}

bool Pool::loadTable(const std::string& path, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    std::ifstream in(path);
    if (!in.is_open()) return fail("cannot open table file: " + path);

    const int m = impl_->costTierCount;
    std::vector<Champion> draftChamps;
    std::unordered_set<int64_t> draftIds;
    std::map<int, int64_t> tierSum;
    std::map<int, Impl::OddsRow> draftOdds;

    std::string rawLine;
    int lineNo = 0;
    while (std::getline(in, rawLine)) {
        ++lineNo;
        const size_t hashPos = rawLine.find('#');
        if (hashPos != std::string::npos) rawLine.erase(hashPos);
        const std::string line = trimCopy(rawLine);
        if (line.empty()) continue;

        const std::string where = "line " + std::to_string(lineNo) + ": ";
        std::istringstream iss(line);
        std::string kw;
        iss >> kw;

        if (kw == "champ") {
            std::string idTok, tierTok, poolTok;
            if (!(iss >> idTok >> tierTok >> poolTok)) return fail(where + "champ expects <id> <tier> <pool> <name>");
            std::string name;
            std::getline(iss, name);
            name = trimCopy(name);
            int64_t id = 0, tier = 0, pool = 0;
            if (!parseIntStrict(idTok, id) || !parseIntStrict(tierTok, tier) || !parseIntStrict(poolTok, pool)) {
                return fail(where + "invalid integer field in champ");
            }
            if (id <= 0 || id > std::numeric_limits<int32_t>::max()) return fail(where + "champ id out of range");
            if (tier < 1 || tier > m) return fail(where + "champ cost tier out of range");
            if (pool < 0 || pool > std::numeric_limits<int>::max()) return fail(where + "champ pool out of range");
            if (name.empty()) return fail(where + "empty champion name");
            if (draftIds.contains(id)) return fail(where + "duplicate champion id " + std::to_string(id));
            draftIds.insert(id);
            tierSum[static_cast<int>(tier)] += pool;
            if (tierSum[static_cast<int>(tier)] > kMaxTierPoolTotal) return fail(where + "tier pool total exceeds limit");
            draftChamps.push_back(Champion{static_cast<int32_t>(id), static_cast<int>(tier),
                                          static_cast<int>(pool), name, std::nullopt, std::nullopt});
        } else if (kw == "odds") {
            std::string levelTok;
            if (!(iss >> levelTok)) return fail(where + "odds expects <level> <p1%> ... <pm%>");
            int64_t level = 0;
            if (!parseIntStrict(levelTok, level) || level < 1 || level > std::numeric_limits<int>::max()) {
                return fail(where + "invalid odds level");
            }
            std::vector<std::string> tokens;
            std::string tok;
            while (iss >> tok) tokens.push_back(tok);
            if (tokens.size() != static_cast<size_t>(m)) {
                return fail(where + "odds token count " + std::to_string(tokens.size()) +
                            " != costTierCount " + std::to_string(m));
            }
            std::vector<double> probs01;
            probs01.reserve(static_cast<size_t>(m));
            long double sumPct = 0.0L;
            for (const auto& t : tokens) {
                double v = 0.0;
                if (!parseDoubleStrict(t, v) || v < 0.0) return fail(where + "invalid odds value '" + t + "'");
                sumPct += static_cast<long double>(v);
                probs01.push_back(v / 100.0);
            }
            if (std::fabs(static_cast<double>(sumPct) - 100.0) > 0.01) {
                return fail(where + "odds percent sum != 100");
            }
            if (!validOddsVector(probs01, static_cast<size_t>(m))) {
                return fail(where + "odds probability sum invalid after scaling");
            }
            draftOdds[static_cast<int>(level)] = Impl::OddsRow{std::move(probs01), true};
        } else {
            return fail(where + "unknown keyword '" + kw + "'");
        }
    }

    if (draftChamps.empty()) return fail("table contains no champ rows");

    std::unordered_map<int64_t, size_t> newById;
    for (size_t i = 0; i < draftChamps.size(); ++i) {
        newById.emplace(static_cast<int64_t>(draftChamps[i].id), i);
    }
    impl_->champs = std::move(draftChamps);
    impl_->byId = std::move(newById);
    impl_->oddsByLevel = std::move(draftOdds);
    impl_->consistent = true;
    impl_->clearRecountState();
    if (error) error->clear();
    return true;
}

bool Pool::loadFromCatalog(const IdCatalog& cat, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };
    if (!cat.loaded()) return fail("catalog is not loaded");
    if (!cat.poolInitialCopiesVerified()) return fail("catalog pool initial copies are not verified");
    const int m = cat.costTierCount();
    if (m < 1 || m > kMaxCostTiers) return fail("catalog costTierCount out of range");
    const auto oddsMap = cat.allLevelWeightsPercent();
    if (oddsMap.empty()) return fail("catalog has no verified level odds rows");

    std::map<int32_t, const UnitDefinition*> repByKey;
    for (const auto& u : cat.units()) {
        if (!u.poolEligible || u.poolKey <= 0) continue;
        auto it = repByKey.find(u.poolKey);
        if (it == repByKey.end()) {
            repByKey.emplace(u.poolKey, &u);
        } else if (it->second->star != 1 && u.star == 1) {
            it->second = &u;
        }
    }
    if (repByKey.empty()) return fail("catalog has no pool-eligible units with poolKey > 0");

    std::vector<Champion> champs;
    champs.reserve(repByKey.size());
    for (const auto& kv : repByKey) {
        const UnitDefinition& u = *kv.second;
        if (u.costTier < 1 || u.costTier > m) return fail("unit costTier outside 1..costTierCount");
        auto init = cat.poolInitialCopies(u.costTier);
        if (!init.has_value() || *init < 0 || *init > std::numeric_limits<int>::max()) {
            return fail("missing/invalid poolInitialCopies for cost tier " + std::to_string(u.costTier));
        }
        Champion c;
        c.id = u.poolKey;
        c.tier = u.costTier;
        c.pool = static_cast<int>(*init);
        c.name = u.name;
        c.shopPrice = u.shopPrice;
        c.sellGold = u.sellGold;
        champs.push_back(std::move(c));
    }

    PoolRulesConfig rc;
    rc.costTierCount = m;
    rc.shopSlots = cat.shopSlots();
    rc.renormalizeEmptyCostBands = cat.renormalizeEmptyCostBands();
    rc.shopReturnBeforeRefresh = cat.shopReturnBeforeRefresh();
    const int maxS = std::max(8, cat.maxStar());
    for (int s = 1; s <= maxS; ++s) {
        auto sr = cat.starRule(s);
        if (sr.has_value()) {
            StarRule r = *sr;
            if (r.star < 1) r.star = s;
            rc.starRules[s] = r;
        }
    }

    const int savedLevel = level();
    Pool tmp(m);
    if (!tmp.setRulesConfig(rc)) return fail("catalog rules config rejected by Pool");
    if (!tmp.setChampions(champs)) return fail("catalog champions rejected by Pool");
    for (const auto& kv : oddsMap) {
        if (!tmp.setOddsPercent(kv.first, kv.second, true)) {
            return fail("catalog odds row rejected for level " + std::to_string(kv.first));
        }
    }
    if (!tmp.setStarRules(rc.starRules)) return fail("catalog starRules rejected by Pool");
    tmp.setLevel(savedLevel);

    *impl_ = std::move(*tmp.impl_);
    impl_->level = savedLevel;
    if (error) error->clear();
    return true;
}

void Pool::setLivePoolCounts(const std::map<int64_t, std::pair<int, int>>& poolKeyToCountAndInit) {
    impl_->liveCounts = poolKeyToCountAndInit;
    impl_->hasLive = !poolKeyToCountAndInit.empty();
    if (!impl_->hasLive) {
        impl_->liveCounts.clear();
        bool ok = true;
        for (const auto& c : impl_->champs) {
            auto it = impl_->knownOut.find(c.id);
            if (it != impl_->knownOut.end() && it->second > static_cast<int64_t>(c.pool)) {
                ok = false;
                break;
            }
        }
        impl_->consistent = ok;
        return;
    }
    bool ok = true;
    for (const auto& kv : poolKeyToCountAndInit) {
        const int count = kv.second.first;
        const int initCount = kv.second.second;
        if (count < 0 || initCount < 0 || count > initCount) {
            ok = false;
            break;
        }
    }
    impl_->consistent = ok;
}

bool Pool::hasLivePoolCounts() const { return impl_->hasLive; }

namespace {

template <typename Map, typename Key>
int64_t mapValueOrZero(const Map& m, const Key& key) {
    auto it = m.find(key);
    return it == m.end() ? int64_t{0} : static_cast<int64_t>(it->second);
}

} // namespace

bool Pool::recount(const Snapshot& snapshot, int64_t nowMonoMs, int64_t opponentTtlMs) {
    const Pool* self = this;
    const int m = impl_->costTierCount;

    // Local accumulators -> single commit: recount is a pure function of (rules, table, snapshot, now, ttl).
    std::map<int64_t, int64_t> knownOut, shopRes, maybeOut, unobservedBenchExtra;
    std::map<int, int64_t> unknownOutByTier;
    std::set<int64_t> partialStarKeys;
    std::set<std::pair<int64_t, int>> warnedStarKeys;
    int64_t unknownUnattributed = 0;
    int64_t unknownStarUnits = 0;
    std::vector<std::string> warnings;

    auto recordUnknownPoolOccupancy = [&](int64_t copies, int tierHint, const Champion* knownChamp) {
        if (copies < 0) copies = 0;
        int t = tierHint;
        if ((t < 1 || t > m) && knownChamp) t = knownChamp->tier;
        if (t >= 1 && t <= m) {
            unknownOutByTier[t] += copies;
        } else {
            unknownUnattributed += copies;
        }
    };

    auto recordUnknownStar = [&](const UnitRef& u, int64_t key, const Champion& ch) {
        ++unknownStarUnits;
        partialStarKeys.insert(key);
        const auto tag = std::make_pair(key, u.star);
        if (warnedStarKeys.insert(tag).second) {
            warnings.push_back("poolKey " + std::to_string(key) + " star " + std::to_string(u.star) +
                               " poolCopiesOut unverified/unknown: PartialCoverage, interval widened");
        }
        maybeOut[key] += static_cast<int64_t>(ch.pool);
    };

    enum class OccDest { Known, Maybe };
    auto processUnit = [&](const UnitRef& u, OccDest dest) {
        if (u.championId == 0) return; // empty slot sentinel: neither pool occupancy nor unknown
        if (isNonPoolOccupancy(u)) return; // mirror / summon / skill clone / non-pool: 0 pool copies
        const int64_t key = (u.poolKey != 0) ? u.poolKey : static_cast<int64_t>(u.championId);
        const Champion* ch = impl_->findChamp(key);
        if (u.kind == OccupancyKind::UnknownKind) {
            int64_t v = self->poolCopiesConsumed(true, u.star).value_or(int64_t{1});
            if (v < 0) v = 1;
            recordUnknownPoolOccupancy(v, u.costTierHint, ch);
            return;
        }
        if (!ch) {
            int64_t v = self->poolCopiesConsumed(true, u.star).value_or(int64_t{1});
            if (v < 0) v = 1;
            recordUnknownPoolOccupancy(v, u.costTierHint, nullptr);
            return;
        }
        auto v = self->poolCopiesConsumed(true, u.star);
        if (!v.has_value()) {
            recordUnknownStar(u, key, *ch);
            return;
        }
        const int64_t copies = std::max<int64_t>(int64_t{0}, *v);
        if (dest == OccDest::Known) {
            knownOut[key] += copies;
        } else {
            maybeOut[key] += copies;
        }
    };

    // Own board + own bench: dedupe non-zero instanceUid within local holdings.
    {
        std::unordered_set<uint64_t> seenUids;
        auto runOwn = [&](const std::vector<UnitRef>& vec) {
            for (const auto& u : vec) {
                if (u.instanceUid != 0 && !seenUids.insert(u.instanceUid).second) continue;
                processUnit(u, OccDest::Known);
            }
        };
        runOwn(snapshot.ownBoard);
        runOwn(snapshot.ownBench);
    }

    // ownShop is reservation only (one UnitRef per slot; never iLeftCount copies, never owned seen).
    for (const auto& u : snapshot.ownShop) {
        if (u.championId == 0 || isNonPoolOccupancy(u)) continue;
        const int64_t key = (u.poolKey != 0) ? u.poolKey : static_cast<int64_t>(u.championId);
        const Champion* ch = impl_->findChamp(key);
        if (!ch) {
            if (!impl_->rules.shopReturnBeforeRefresh) {
                int64_t v = self->poolCopiesConsumed(true, u.star).value_or(int64_t{1});
                recordUnknownPoolOccupancy(v < 0 ? 1 : v, u.costTierHint, nullptr);
            }
            continue;
        }
        auto v = self->poolCopiesConsumed(true, u.star);
        if (!v.has_value()) {
            ++unknownStarUnits;
            partialStarKeys.insert(key);
            if (warnedStarKeys.insert(std::make_pair(key, u.star)).second) {
                warnings.push_back("ownShop poolKey " + std::to_string(key) + " star " +
                                   std::to_string(u.star) + " poolCopiesOut unverified");
            }
            if (!impl_->rules.shopReturnBeforeRefresh) maybeOut[key] += static_cast<int64_t>(ch->pool);
            continue;
        }
        shopRes[key] += std::max<int64_t>(int64_t{0}, *v);
    }

    int aliveCount = 0;
    int freshCount = 0;
    const int64_t ttl = std::max<int64_t>(int64_t{0}, opponentTtlMs);
    for (const auto& entry : snapshot.others) {
        const PlayerObservation& obs = entry.second;
        if (obs.isMirror) continue;

        if (!obs.alive && obs.eliminationConfirmed) {
            // Confirmed eliminated: holdings returned to pool, completely excluded from occupancy.
            continue;
        }

        std::unordered_set<uint64_t> seenUids;
        auto forEachUnique = [&](const std::vector<UnitRef>& vec, OccDest dest) {
            for (const auto& u : vec) {
                if (u.instanceUid != 0 && !seenUids.insert(u.instanceUid).second) continue;
                processUnit(u, dest);
            }
        };

        if (!obs.alive) {
            // Elimination not confirmed: envelope both "already returned" and "still out".
            forEachUnique(obs.board, OccDest::Maybe);
            forEachUnique(obs.bench, OccDest::Maybe);
            continue;
        }

        ++aliveCount;
        const bool stale = (nowMonoMs > 0 && obs.lastSeenMs > 0 &&
                            (nowMonoMs - obs.lastSeenMs) > ttl);
        if (!stale && obs.benchObserved && obs.boardObserved) ++freshCount;

        if (stale || !obs.benchObserved) {
            // Stale or bench-unobserved: visible holdings are uncertain (maybeOut), not precise knownOut.
            forEachUnique(obs.board, OccDest::Maybe);
            forEachUnique(obs.bench, OccDest::Maybe);
            if (!obs.benchObserved) {
                // Unobserved bench is NOT treated as empty: allow up to full initial pool per key as upper bound.
                for (const auto& c : impl_->champs) {
                    unobservedBenchExtra[c.id] += static_cast<int64_t>(c.pool);
                }
            }
        } else {
            forEachUnique(obs.board, OccDest::Known);
            forEachUnique(obs.bench, OccDest::Known);
        }
    }

    double coverage = 1.0;
    if (aliveCount > 0) coverage = static_cast<double>(freshCount) / static_cast<double>(aliveCount);
    coverage = std::max(0.0, std::min(1.0, coverage));

    bool consistent = true;
    if (impl_->hasLive) {
        for (const auto& kv : impl_->liveCounts) {
            if (kv.second.first < 0 || kv.second.second < 0 || kv.second.first > kv.second.second) {
                consistent = false;
                break;
            }
        }
    } else {
        const int64_t shopFactor = impl_->rules.shopReturnBeforeRefresh ? 0 : 1;
        for (const auto& c : impl_->champs) {
            const int64_t ko = mapValueOrZero(knownOut, c.id);
            const int64_t sr = mapValueOrZero(shopRes, c.id);
            const int64_t used = ko + shopFactor * sr;
            if (ko > static_cast<int64_t>(c.pool) || used > static_cast<int64_t>(c.pool)) {
                consistent = false;
                break;
            }
        }
    }

    impl_->knownOut = std::move(knownOut);
    impl_->shopRes = std::move(shopRes);
    impl_->maybeOut = std::move(maybeOut);
    impl_->unobservedBenchExtra = std::move(unobservedBenchExtra);
    impl_->unknownOutByTier = std::move(unknownOutByTier);
    impl_->partialStarKeys = std::move(partialStarKeys);
    impl_->unknownUnattributed = unknownUnattributed;
    impl_->unknownStarUnits = unknownStarUnits;
    impl_->opponentBoardCoverage = coverage;
    impl_->freshScoutedOpponents = freshCount;
    impl_->aliveOpponents = aliveCount;
    impl_->extraWarnings = std::move(warnings);
    impl_->consistent = consistent;
    return impl_->consistent;
}

bool Pool::consistent() const { return impl_->consistent; }

int64_t Pool::seen(int64_t poolKey) const {
    return std::max<int64_t>(int64_t{0}, mapValueOrZero(impl_->knownOut, poolKey));
}

int64_t Pool::shopReservationSeen(int64_t poolKey) const {
    return std::max<int64_t>(int64_t{0}, mapValueOrZero(impl_->shopRes, poolKey));
}

int Pool::remaining(int64_t poolKey) const {
    const IntInterval iv = remainingInterval(poolKey);
    int64_t v = std::max<int64_t>(int64_t{0}, iv.lower);
    if (v > std::numeric_limits<int>::max()) v = std::numeric_limits<int>::max();
    return static_cast<int>(v);
}

IntInterval Pool::remainingInterval(int64_t poolKey) const {
    return estimatePool(poolKey).remainingCopies;
}

int64_t Pool::tierPool(int tier) const {
    if (tier < 1 || tier > impl_->costTierCount) return 0;
    int64_t sum = 0;
    for (const auto& c : impl_->champs) {
        if (c.tier == tier) sum += static_cast<int64_t>(c.pool);
    }
    return sum;
}

int64_t Pool::tierSeen(int tier) const {
    if (tier < 1 || tier > impl_->costTierCount) return 0;
    int64_t sum = 0;
    for (const auto& c : impl_->champs) {
        if (c.tier == tier) sum += mapValueOrZero(impl_->knownOut, c.id);
    }
    sum += mapValueOrZero(impl_->unknownOutByTier, tier);
    return sum;
}

int64_t Pool::tierRemaining(int tier) const {
    if (tier < 1 || tier > impl_->costTierCount) return 0;
    if (impl_->hasLive) {
        int64_t sum = 0;
        for (const auto& kv : impl_->liveCounts) {
            const Champion* c = impl_->findChamp(kv.first);
            if (c && c->tier == tier && kv.second.first > 0) sum += static_cast<int64_t>(kv.second.first);
        }
        return sum;
    }
    return std::max<int64_t>(int64_t{0}, tierPool(tier) - tierSeen(tier));
}

ChampionPoolEstimate Pool::estimatePool(int64_t poolKey) const {
    return impl_->estimateFor(poolKey);
}

PoolEstimate Pool::buildPoolEstimate(uint64_t snapshotSeq, int64_t nowMonoMs, int shopSlots) const {
    PoolEstimate pe;
    pe.sourceSnapshotSeq = snapshotSeq;
    pe.generatedAtMonoMs = nowMonoMs;
    pe.playerLevel = impl_->level;
    pe.oddsStatus = impl_->consistent ? oddsStatus() : EstimateStatus::Inconsistent;
    if (hasOdds(impl_->level)) {
        auto odds = oddsForLevel(impl_->level);
        if (odds.has_value()) pe.effectiveTierOdds = *odds;
    }
    pe.remainingByCostTier = impl_->computeTierIntervals();
    pe.opponentBoardCoverage = impl_->opponentBoardCoverage;
    pe.freshScoutedOpponents = impl_->freshScoutedOpponents;
    pe.aliveOpponents = impl_->aliveOpponents;

    pe.modelAssumptions.push_back(
        std::string("renormalizeEmptyCostBands=") + (impl_->rules.renormalizeEmptyCostBands ? "true" : "false") +
        " (model assumption: weights redistributed over non-empty cost bands only when enabled; "
        "unverified against live client unless ruleset marks verified)");
    pe.modelAssumptions.push_back(
        std::string("shopReturnBeforeRefresh=") + (impl_->rules.shopReturnBeforeRefresh ? "true" : "false") +
        " (D13 view: base remaining excludes ownShop reservation when true, includes it when false; "
        "ownShop always reported separately in shopReservationCopies)");
    pe.modelAssumptions.push_back(
        "A1 per-slot cost-band draw with effective weights w'; A2 uniform without replacement within band "
        "across S shop slots; probability intervals are parameter envelopes, not statistical CIs");
    pe.modelAssumptions.push_back(
        "star pool consumption uses verified StarRule.poolCopiesOut only; unverified stars (e.g. 4-star) "
        "widen intervals as PartialCoverage instead of guessing 1/3/9/27");
    if (impl_->hasLive) {
        pe.modelAssumptions.push_back(
            "live mode: remainingCopies taken directly from CTAC_HeroPool.m_iCount; owned and ownShop "
            "are NOT subtracted again (TAC_BuyHero.iLeftCount mirrors m_iCount)");
    }
    for (const auto& w : impl_->extraWarnings) pe.modelAssumptions.push_back(w);

    const int S = (shopSlots == -1) ? impl_->rules.shopSlots : shopSlots;
    for (const auto& c : impl_->champs) {
        ChampionPoolEstimate est = impl_->estimateFor(c.id);
        if (impl_->consistent && hasOdds(impl_->level)) {
            est.singleSlotChance = shopChanceInterval(c.id, 1, 1);
            est.shopAtLeastOneChance = shopChanceInterval(c.id, S, 1);
        }
        pe.byChampion[c.id] = std::move(est);
    }
    return pe;
}

OddsResult Pool::slotChance(int64_t poolKey) const { return shopChance(poolKey, 1, 1); }

OddsResult Pool::shopChance(int64_t poolKey, int slots, int minCopies) const {
    OddsResult r;
    r.status = OddsStatus::OddsUnavailable;
    r.probability = std::nullopt;
    r.expectedCopies = std::nullopt;
    r.assumption =
        "A1 per-slot band weights w' independent, A2 without replacement within band; static pool point "
        "estimate; renormalizeEmptyCostBands=" +
        std::string(impl_->rules.renormalizeEmptyCostBands ? "true" : "false") +
        "; slots=" + std::to_string(slots == -1 ? impl_->rules.shopSlots : slots);

    OddsDistribution d = computePointDistViaPublic(*this, poolKey, slots, minCopies);
    r.status = d.status;
    if (d.status == OddsStatus::OddsUnavailable || d.status == OddsStatus::Inconsistent) {
        r.probability = std::nullopt;
        r.expectedCopies = std::nullopt;
    } else {
        r.probability = d.tailProbability();
        r.expectedCopies = d.hasDistribution() ? std::optional<double>(d.expectedValue) : std::nullopt;
    }
    if (d.status == OddsStatus::OddsUnavailable) {
        r.assumption += "; odds missing/unverified for exact level, unknown poolKey, or invalid size";
    }
    return r;
}

OddsDistribution Pool::shopDistribution(int64_t poolKey, int slots) const {
    return computePointDistViaPublic(*this, poolKey, slots, 1);
}

ExpectedRefreshes Pool::expectedRefreshes(int64_t poolKey, int slots) const {
    ExpectedRefreshes er;
    OddsResult r = shopChance(poolKey, slots, 1);
    er.status = r.status;
    er.assumptionLabel =
        "geometric mean 1/P(>=1) under STATIC unchanged-pool independent-refresh assumption only; "
        "not finite-budget success probability; status=" +
        std::string(oddsStatusName(r.status));
    if (r.probability.has_value() && *r.probability > 0.0) {
        er.geometricMeanRefreshes = 1.0 / (*r.probability);
    } else {
        er.geometricMeanRefreshes = std::nullopt;
    }
    return er;
}

std::optional<ProbabilityInterval> Pool::shopChanceInterval(int64_t poolKey, int slots,
                                                            int minCopies) const {
    if (!impl_->consistent || !hasOdds(impl_->level)) return std::nullopt;
    const Champion* ch = find(poolKey);
    if (!ch || ch->tier < 1 || ch->tier > impl_->costTierCount) return std::nullopt;
    auto odds = oddsForLevel(impl_->level);
    if (!odds.has_value() || odds->empty()) return std::nullopt;
    const int S = (slots == -1) ? impl_->rules.shopSlots : slots;
    if (S < 0 || minCopies < 1) return std::nullopt;

    const auto tierIv = impl_->computeTierIntervals();
    std::vector<IntInterval> T(static_cast<size_t>(impl_->costTierCount), IntInterval{0, 0});
    for (int t = 1; t <= impl_->costTierCount; ++t) {
        auto it = tierIv.find(t);
        if (it != tierIv.end()) T[static_cast<size_t>(t - 1)] = it->second;
    }
    std::vector<IntInterval> R(static_cast<size_t>(impl_->costTierCount), IntInterval{0, 0});
    R[static_cast<size_t>(ch->tier - 1)] = impl_->estimateFor(poolKey).remainingCopies;
    return computeShopHitInterval(*odds, T, R, S, minCopies, impl_->rules.renormalizeEmptyCostBands);
}

std::optional<ProbabilityInterval> computeShopHitChance(const PoolEstimate& pool, int64_t poolKey,
                                                        int n, int shopSlots) {
    auto it = pool.byChampion.find(poolKey);
    if (it == pool.byChampion.end()) return std::nullopt;
    if (pool.oddsStatus != EstimateStatus::Ok) return std::nullopt;
    if (it->second.status == EstimateStatus::Inconsistent) return std::nullopt;
    if (pool.effectiveTierOdds.empty()) return std::nullopt;

    const size_t m = pool.effectiveTierOdds.size();
    std::vector<IntInterval> T(m, IntInterval{0, 0});
    for (size_t i = 0; i < m; ++i) {
        auto tIt = pool.remainingByCostTier.find(static_cast<int>(i) + 1);
        if (tIt != pool.remainingByCostTier.end()) T[i] = tIt->second;
    }
    const int costTier = it->second.costTier;
    if (costTier < 1 || static_cast<size_t>(costTier) > m) return std::nullopt;
    std::vector<IntInterval> R(m, IntInterval{0, 0});
    R[static_cast<size_t>(costTier - 1)] = it->second.remainingCopies;
    return computeShopHitInterval(pool.effectiveTierOdds, T, R, shopSlots, n, true);
}

} // namespace jcc::counter
