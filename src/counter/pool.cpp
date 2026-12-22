#include "counter/pool.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace jcc::counter {
namespace {

bool validTier(int tier) { return tier >= 1 && tier <= kMaxTier; }

std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

} // namespace

bool Pool::setChampions(std::vector<Champion> champions) {
    std::unordered_map<int32_t, size_t> index;
    std::array<int, kMaxTier> tierPool{};
    for (size_t i = 0; i < champions.size(); ++i) {
        const Champion& c = champions[i];
        if (!validTier(c.tier) || c.pool < 0) return false;
        if (!index.emplace(c.id, i).second) return false;
        tierPool[c.tier - 1] += c.pool;
    }

    champions_ = std::move(champions);
    byId_ = std::move(index);
    tierPool_ = tierPool;
    seen_.clear();
    tierSeen_.fill(0);
    return true;
}

void Pool::setOdds(int level, const std::array<double, kMaxTier>& tierPercent) {
    if (level < 1 || level >= kMaxLevel) return;
    odds_[level] = tierPercent;
    oddsDefined_[level] = std::any_of(tierPercent.begin(), tierPercent.end(),
                                      [](double v) { return v > 0.0; });
}

bool Pool::loadTable(const std::string& path, std::string* error) {
    auto fail = [&](const std::string& message) {
        if (error) *error = path + ": " + message;
        return false;
    };

    std::ifstream in(path);
    if (!in) return fail("cannot open file");

    std::vector<Champion> champions;
    std::unordered_set<int32_t> ids;
    std::string line;
    int lineNo = 0;

    while (std::getline(in, line)) {
        ++lineNo;
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);

        std::istringstream ls(line);
        std::string key;
        if (!(ls >> key)) continue;

        const std::string where = "line " + std::to_string(lineNo) + ": ";
        if (key == "champ") {
            Champion c;
            if (!(ls >> c.id >> c.tier >> c.pool)) return fail(where + "champ needs <id> <cost> <pool> <name>");
            if (!validTier(c.tier) || c.pool < 0) return fail(where + "cost must be 1..5 and pool >= 0");
            if (!ids.insert(c.id).second) return fail(where + "duplicate champion id " + std::to_string(c.id));
            std::getline(ls, c.name);
            c.name = trim(c.name);
            champions.push_back(std::move(c));
        } else if (key == "odds") {
            int level = 0;
            std::array<double, kMaxTier> odds{};
            if (!(ls >> level)) return fail(where + "odds needs <level> <t1> <t2> <t3> <t4> <t5>");
            for (double& value : odds) {
                if (!(ls >> value) || value < 0.0) return fail(where + "odds needs five non-negative numbers");
            }
            if (level < 1 || level >= kMaxLevel) return fail(where + "level must be 1..11");
            setOdds(level, odds);
        } else {
            return fail(where + "unknown key '" + key + "'");
        }
    }

    if (!setChampions(std::move(champions))) return fail("invalid champion table");
    return true;
}

void Pool::recount(const Snapshot& snapshot) {
    seen_.clear();
    tierSeen_.fill(0);

    const std::vector<UnitRef>* sources[] = {
        &snapshot.ownShop, &snapshot.ownBoard, &snapshot.ownBench, &snapshot.others};
    for (const std::vector<UnitRef>* source : sources) {
        for (const UnitRef& unit : *source) {
            if (unit.championId == 0) continue; // empty shop slot or hex
            const int copies = copiesForStar(unit.star);
            seen_[unit.championId] += copies;
            const Champion* champion = find(unit.championId);
            if (champion) tierSeen_[champion->tier - 1] += copies;
        }
    }
}

const Champion* Pool::find(int32_t id) const {
    const auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : &champions_[it->second];
}

int Pool::seen(int32_t id) const {
    const auto it = seen_.find(id);
    return it == seen_.end() ? 0 : it->second;
}

int Pool::remaining(int32_t id) const {
    const Champion* champion = find(id);
    if (!champion) return 0;
    return std::max(0, champion->pool - seen(id));
}

int Pool::tierPool(int tier) const { return validTier(tier) ? tierPool_[tier - 1] : 0; }
int Pool::tierSeen(int tier) const { return validTier(tier) ? tierSeen_[tier - 1] : 0; }
int Pool::tierRemaining(int tier) const { return std::max(0, tierPool(tier) - tierSeen(tier)); }

const std::array<double, kMaxTier>& Pool::oddsForLevel(int level) const {
    static const std::array<double, kMaxTier> none{};
    int best = 0;
    for (int l = 1; l <= level && l < kMaxLevel; ++l) {
        if (oddsDefined_[l]) best = l;
    }
    return best ? odds_[best] : none; // between defined levels, use the lower one
}

double Pool::slotChance(int32_t id) const {
    const Champion* champion = find(id);
    if (!champion) return 0.0;

    const int copiesLeft = remaining(id);
    const int tierLeft = tierRemaining(champion->tier);
    if (copiesLeft <= 0 || tierLeft <= 0) return 0.0;

    const auto& odds = oddsForLevel(level_);
    double reachableOdds = 0.0;
    for (int tier = 1; tier <= kMaxTier; ++tier) {
        if (tierRemaining(tier) > 0) reachableOdds += odds[tier - 1];
    }
    if (reachableOdds <= 0.0) return 0.0;

    return (odds[champion->tier - 1] / reachableOdds) * (static_cast<double>(copiesLeft) / tierLeft);
}

double Pool::shopChance(int32_t id, int slots) const {
    if (slots <= 0) return 0.0;
    return 1.0 - std::pow(1.0 - slotChance(id), slots);
}

double Pool::refreshesToHit(int32_t id, int slots) const {
    const double chance = shopChance(id, slots);
    return chance > 0.0 ? 1.0 / chance : std::numeric_limits<double>::infinity();
}

} // namespace jcc::counter
