#include "counter/id_catalog.h"

#include "common/sha256.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

namespace jcc::counter {
namespace {

using jcc::json::Value;

std::string lowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

bool isHex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}

bool isSafeFileName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) return false;
    if (name.find("..") != std::string::npos) return false;
    return true;
}

std::string pathJoin(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    const char last = dir.back();
    if (last == '/' || last == '\\') return dir + name;
    return dir + "/" + name;
}

// Strict integer token check via raw JSON number text (rejects 1.5, 1e2, strings, bools).
bool readInt(const Value& v, int64_t lo, int64_t hi, int64_t& out) {
    if (!v.isNumber()) return false;
    const std::string raw = v.dump();
    if (raw.empty()) return false;
    int64_t x = 0;
    const auto r = std::from_chars(raw.data(), raw.data() + raw.size(), x, 10);
    if (r.ec != std::errc() || r.ptr != raw.data() + raw.size()) return false;
    if (x < lo || x > hi) return false;
    out = x;
    return true;
}

bool parsePositiveLevelKey(const std::string& s, int lo, int hi, int& out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    int x = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), x, 10);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size() || x < lo || x > hi) return false;
    out = x;
    return true;
}

std::optional<std::string> stringOrNumberText(const Value& v) {
    if (v.isString()) return v.asString();
    if (v.isNumber()) {
        int64_t iv = 0;
        if (readInt(v, std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max(), iv)) {
            return std::to_string(iv);
        }
    }
    return std::nullopt;
}

bool optBool(const Value& obj, const std::string& key, bool def) {
    if (!obj.isObject() || !obj.contains(key)) return def;
    const Value& v = obj[key];
    return v.isBool() ? v.asBool() : def;
}

std::string_view trimView(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' || s[a] == '\r' || s[a] == '\v' || s[a] == '\f')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\n' || s[b - 1] == '\r' || s[b - 1] == '\v' || s[b - 1] == '\f')) --b;
    return s.substr(a, b - a);
}

bool parseStrictInt64(std::string_view s, int64_t& out) {
    if (s.empty()) return false;
    int64_t v = 0;
    const auto r = std::from_chars(s.data(), s.data() + s.size(), v, 10);
    if (r.ec != std::errc() || r.ptr != s.data() + s.size()) return false;
    out = v;
    return true;
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace

struct IdCatalog::Impl {
    bool loaded = false;
    BundleIdentity identity{};
    std::string fp, err, plane, elimRule;
    std::vector<UnitDefinition> units;
    std::unordered_map<int64_t, size_t> byDefId;
    std::unordered_map<int64_t, int> costByPoolKey;
    std::map<int, std::pair<int64_t, bool>> initialByCost;
    std::map<int64_t, std::pair<int64_t, bool>> initialByPoolKey;
    std::map<int, std::vector<double>> oddsPercent;
    std::map<int, StarRule> starRules;
    int costTierCountV = 5, shopSlotsV = 5, maxStarV = 4;
    std::vector<int> tiers;
    bool renormV = true, renormVerV = false, shopRetV = true, shopRetVerV = false;
    bool poolInitVerV = false, interestVerV = false;
    std::vector<int> interestV, interestCandV;
    std::unordered_set<int64_t> liveKeysSubset;
    uint64_t bundleIdHashV = 0;
};

IdCatalog::IdCatalog() : impl_(std::make_shared<Impl>()) {}
IdCatalog::~IdCatalog() = default;

IdCatalog::IdCatalog(const IdCatalog& other)
    : impl_(other.impl_ ? std::make_shared<Impl>(*other.impl_) : std::make_shared<Impl>()) {}

IdCatalog& IdCatalog::operator=(const IdCatalog& other) {
    if (this != &other) {
        impl_ = other.impl_ ? std::make_shared<Impl>(*other.impl_) : std::make_shared<Impl>();
    }
    return *this;
}

IdCatalog::IdCatalog(IdCatalog&&) noexcept = default;
IdCatalog& IdCatalog::operator=(IdCatalog&&) noexcept = default;

bool IdCatalog::loadBundleDir(const std::string& dir, std::string* error, const BundleIdentity* expected) {
    // Only impl_->err is touched on failure; loaded flag and all loaded tables stay untouched (U19).
    auto fail = [&](const std::string& msg) -> bool {
        if (!impl_) impl_ = std::make_shared<Impl>();
        impl_->err = msg;
        if (error) *error = msg;
        return false;
    };

    auto newImpl = std::make_shared<Impl>();

    std::string merr;
    auto manifestOpt = Value::parseFile(pathJoin(dir, "manifest.json"), &merr);
    if (!manifestOpt.has_value() || !manifestOpt->isObject()) {
        return fail("manifest.json parse failed or not an object: " + merr);
    }
    const Value& m = *manifestOpt;

    if (!m.contains("season") || !m["season"].isString() || m["season"].asString().empty()) {
        return fail("manifest season must be a non-empty string");
    }
    const std::string season = m["season"].asString();

    const auto modeOpt = stringOrNumberText(m["mode"]);
    if (!modeOpt.has_value() || modeOpt->empty()) {
        return fail("manifest mode must be a non-empty string or number");
    }
    const std::string mode = *modeOpt;

    if (m.contains("setId") && !m["setId"].isNull()) {
        const auto setIdOpt = stringOrNumberText(m["setId"]);
        if (!setIdOpt.has_value() || *setIdOpt != mode) {
            return fail("manifest setId mismatch with mode: setId=" +
                        (setIdOpt.has_value() ? *setIdOpt : std::string("<non-string/number>")) + " mode=" + mode);
        }
    }

    if (!m.contains("clientDataVersion") || !m["clientDataVersion"].isString() || m["clientDataVersion"].asString().empty()) {
        return fail("manifest clientDataVersion must be a non-empty string");
    }
    const std::string clientDataVersion = m["clientDataVersion"].asString();

    if (!m.contains("rulesVersion") || !m["rulesVersion"].isString() || m["rulesVersion"].asString().empty()) {
        return fail("manifest rulesVersion must be a non-empty string");
    }
    const std::string rulesVersion = m["rulesVersion"].asString();

    if (!m.contains("bundleFingerprint") || !m["bundleFingerprint"].isString() ||
        !isHex64(m["bundleFingerprint"].asString())) {
        return fail("manifest bundleFingerprint must be a 64-char hex string");
    }
    const std::string expectedFpLower = lowerAscii(m["bundleFingerprint"].asString());

    // Non-empty fields in expected are matched exactly; empty expected fields act as wildcards.
    if (expected != nullptr) {
        if (!expected->season.empty() && expected->season != season) {
            return fail("expected season mismatch: expected '" + expected->season + "', manifest season '" + season + "'");
        }
        if (!expected->mode.empty() && expected->mode != mode) {
            return fail("expected mode mismatch: expected '" + expected->mode + "', manifest mode '" + mode + "'");
        }
        if (!expected->clientDataVersion.empty() && expected->clientDataVersion != clientDataVersion) {
            return fail("expected clientDataVersion mismatch: expected '" + expected->clientDataVersion +
                        "', manifest clientDataVersion '" + clientDataVersion + "'");
        }
        if (!expected->rulesVersion.empty() && expected->rulesVersion != rulesVersion) {
            return fail("expected rulesVersion mismatch: expected '" + expected->rulesVersion +
                        "', manifest rulesVersion '" + rulesVersion + "'");
        }
    }

    if (!m.contains("files") || !m["files"].isObject() || m["files"].members().empty()) {
        return fail("manifest files must be a non-empty object");
    }
    const Value& filesObj = m["files"];
    static const char* kRequiredFiles[] = {
        "units.json", "pool.json", "odds.json", "ruleset.json", "layout_baseline.json"};
    for (const char* req : kRequiredFiles) {
        if (!filesObj.contains(req)) {
            return fail(std::string("manifest files missing required entry: ") + req);
        }
    }

    std::map<std::string, std::string> normFiles; // sorted byte-wise; lowercase hex values
    for (const auto& [name, val] : filesObj.members()) {
        if (!isSafeFileName(name)) {
            return fail("manifest files invalid file name (path traversal rejected): " + name);
        }
        if (!val.isString() || !isHex64(val.asString())) {
            return fail("manifest files[" + name + "] must be a 64-char hex sha256 string");
        }
        normFiles.emplace(name, lowerAscii(val.asString()));
    }

    for (const auto& [name, expectedSha] : normFiles) {
        const auto actualSha = jcc::crypto::sha256FileHex(pathJoin(dir, name));
        if (!actualSha.has_value()) {
            return fail("sha256: cannot read file listed in manifest files: " + name);
        }
        if (lowerAscii(*actualSha) != expectedSha) {
            return fail("sha256 mismatch for file " + name + " (fileSha256 / files[" + name + "] hash mismatch)");
        }
    }

    std::string canonical;
    canonical += "season=" + season + "\n";
    canonical += "mode=" + mode + "\n";
    canonical += "clientDataVersion=" + clientDataVersion + "\n";
    canonical += "rulesVersion=" + rulesVersion + "\n";
    for (const auto& [name, hashLower] : normFiles) {
        canonical += name + "=" + hashLower + "\n";
    }
    const std::string calcFp = jcc::crypto::sha256Hex(canonical);
    if (calcFp != expectedFpLower) {
        return fail("bundleFingerprint mismatch (season/mode/clientDataVersion/rulesVersion/files binding failed)");
    }

    std::map<std::string, Value> docs;
    for (const char* fname : kRequiredFiles) {
        std::string jerr;
        auto parsed = Value::parseFile(pathJoin(dir, fname), &jerr);
        if (!parsed.has_value() || !parsed->isObject()) {
            return fail(std::string(fname) + " parse failed or not an object: " + jerr);
        }
        if (!(*parsed)["season"].isString() || (*parsed)["season"].asString() != season) {
            return fail(std::string(fname) + " season mismatch (expected " + season + ")");
        }
        const auto setIdVal = stringOrNumberText((*parsed)["setId"]);
        if (!setIdVal.has_value() || *setIdVal != mode) {
            return fail(std::string(fname) + " setId mismatch (expected mode " + mode + ")");
        }
        if (!(*parsed)["version"].isString() || (*parsed)["version"].asString() != clientDataVersion) {
            return fail(std::string(fname) + " version mismatch (expected clientDataVersion " + clientDataVersion + ")");
        }
        docs.emplace(fname, std::move(*parsed));
    }

    // ---- units.json ----
    {
        const Value& udoc = docs.at("units.json");
        if (!udoc["costTiers"].isArray()) {
            return fail("units.json costTiers must be a non-empty array");
        }
        const auto& ctArr = udoc["costTiers"].items();
        if (ctArr.empty() || ctArr.size() > 16) {
            return fail("units.json costTiers must have 1..16 entries");
        }
        std::set<int> tierSet;
        for (const auto& tv : ctArr) {
            int64_t t = 0;
            if (!readInt(tv, 1, 100, t) || !tierSet.insert(static_cast<int>(t)).second) {
                return fail("units.json costTiers entries must be unique positive integers");
            }
            newImpl->tiers.push_back(static_cast<int>(t));
        }
        const int tierCount = static_cast<int>(newImpl->tiers.size());
        newImpl->costTierCountV = tierCount;

        if (!udoc["units"].isArray() || udoc["units"].items().empty()) {
            return fail("units.json units must be a non-empty array");
        }
        newImpl->units.reserve(udoc["units"].items().size());
        for (const auto& uv : udoc["units"].items()) {
            if (!uv.isObject()) return fail("units.json units entry must be an object");
            int64_t defId = 0, poolKey = 0, star = 0, costTier = 0, heroType = 0;
            if (!readInt(uv["definitionId"], 1, std::numeric_limits<int32_t>::max(), defId)) {
                return fail("units.json definitionId invalid (must be integer > 0)");
            }
            if (newImpl->byDefId.find(defId) != newImpl->byDefId.end()) {
                return fail("units.json duplicate definitionId " + std::to_string(defId));
            }
            if (!readInt(uv["poolKey"], 0, std::numeric_limits<int32_t>::max(), poolKey)) {
                return fail("units.json poolKey invalid for definitionId " + std::to_string(defId));
            }
            if (!readInt(uv["star"], 1, 16, star)) {
                return fail("units.json star invalid for definitionId " + std::to_string(defId));
            }
            // Non-pool rows (price="0") legitimately carry costTier=0 outside costTiers;
            // poolEligible rows are required below to have costTier in costTiers.
            if (!readInt(uv["costTier"], 0, 100, costTier)) {
                return fail("units.json costTier invalid integer for definitionId " + std::to_string(defId));
            }
            if (!uv["name"].isString() || uv["name"].asString().empty()) {
                return fail("units.json name must be non-empty string for definitionId " + std::to_string(defId));
            }
            if (!readInt(uv["heroType"], std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max(), heroType)) {
                return fail("units.json heroType invalid for definitionId " + std::to_string(defId));
            }
            if (!uv["poolEligible"].isBool()) {
                return fail("units.json poolEligible must be bool for definitionId " + std::to_string(defId));
            }

            UnitDefinition u;
            u.definitionId = static_cast<int32_t>(defId);
            u.poolKey = static_cast<int32_t>(poolKey);
            u.star = static_cast<int>(star);
            u.costTier = static_cast<int>(costTier);
            u.heroType = static_cast<int>(heroType);
            u.name = uv["name"].asString();
            u.poolEligible = uv["poolEligible"].asBool();

            if (u.poolEligible && tierSet.find(u.costTier) == tierSet.end()) {
                return fail("units.json costTier not in costTiers for poolEligible definitionId " + std::to_string(defId));
            }
            if (u.poolEligible && u.poolKey <= 0) {
                return fail("units.json poolEligible true requires poolKey > 0 for definitionId " + std::to_string(defId));
            }
            if (u.poolKey == 0 && u.poolEligible) {
                return fail("units.json poolKey==0 requires poolEligible=false for definitionId " + std::to_string(defId));
            }

            if (uv.contains("shopPrice") && !uv["shopPrice"].isNull()) {
                int64_t sp = 0;
                if (!readInt(uv["shopPrice"], 1, std::numeric_limits<int32_t>::max(), sp)) {
                    return fail("units.json shopPrice must be integer >= 1 or null for definitionId " + std::to_string(defId));
                }
                u.shopPrice = static_cast<int>(sp);
            } else {
                u.shopPrice = std::nullopt;
            }

            if (uv.contains("sellGold") && !uv["sellGold"].isNull()) {
                int64_t sg = 0;
                if (!readInt(uv["sellGold"], 0, std::numeric_limits<int32_t>::max(), sg)) {
                    return fail("units.json sellGold must be integer >= 0 or null for definitionId " + std::to_string(defId));
                }
                u.sellGold = static_cast<int>(sg);
            } else {
                u.sellGold = std::nullopt;
            }

            if (uv.contains("traits")) {
                if (!uv["traits"].isArray()) return fail("units.json traits must be array");
                for (const auto& tv : uv["traits"].items()) {
                    int64_t tid = 0;
                    if (!readInt(tv, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max(), tid)) {
                        return fail("units.json traits element must be int32");
                    }
                    u.traits.push_back(static_cast<int32_t>(tid));
                }
            }
            if (uv.contains("sentinelFlags")) {
                if (!uv["sentinelFlags"].isArray()) return fail("units.json sentinelFlags must be array");
                for (const auto& sv : uv["sentinelFlags"].items()) {
                    int64_t sid = 0;
                    if (!readInt(sv, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max(), sid)) {
                        return fail("units.json sentinelFlags element must be int32");
                    }
                    u.sentinelFlags.push_back(static_cast<int32_t>(sid));
                }
            }
            if (uv.contains("picture")) {
                if (!uv["picture"].isString()) return fail("units.json picture must be string");
                u.picture = uv["picture"].asString();
            }
            u.inKnownLivePoolKeySubset = optBool(uv, "inKnownLivePoolKeySubset", false);

            if (u.poolKey > 0) {
                const int64_t pk = u.poolKey;
                auto itC = newImpl->costByPoolKey.find(pk);
                if (itC != newImpl->costByPoolKey.end() && itC->second != u.costTier) {
                    return fail("costTier conflict for poolKey " + std::to_string(pk));
                }
                newImpl->costByPoolKey[pk] = u.costTier;
            }

            newImpl->byDefId.emplace(defId, newImpl->units.size());
            newImpl->units.push_back(std::move(u));
        }

        // Verify poolEligible consistency per poolKey across rows.
        std::unordered_map<int64_t, bool> poolEligByKey;
        for (const auto& u : newImpl->units) {
            if (u.poolKey <= 0) continue;
            auto it = poolEligByKey.find(u.poolKey);
            if (it != poolEligByKey.end() && it->second != u.poolEligible) {
                return fail("poolEligible conflict for poolKey " + std::to_string(u.poolKey));
            }
            poolEligByKey[u.poolKey] = u.poolEligible;
        }
    }

    // ---- pool.json ----
    {
        const Value& pdoc = docs.at("pool.json");
        if (!pdoc["poolInitCountByCost"].isObject()) {
            return fail("pool.json poolInitCountByCost must be an object");
        }
        const Value& picObj = pdoc["poolInitCountByCost"];
        if (pdoc.contains("poolInitCountVerified") && !pdoc["poolInitCountVerified"].isBool()) {
            return fail("pool.json poolInitCountVerified must be bool");
        }
        newImpl->poolInitVerV = optBool(pdoc, "poolInitCountVerified", false);
        std::map<int, int64_t> costCopies;
        for (int t : newImpl->tiers) {
            const std::string key = std::to_string(t);
            int64_t copies = 0;
            if (!picObj.contains(key) || !readInt(picObj[key], 1, 100000, copies)) {
                return fail("pool.json poolInitCountByCost missing or invalid positive count for costTier " + key);
            }
            costCopies[t] = copies;
            newImpl->initialByCost[t] = {copies, newImpl->poolInitVerV};
        }

        newImpl->plane = pdoc["poolCountPrimaryPlane"].stringOr("");
        if (newImpl->plane.empty()) newImpl->plane = "CTAC_HeroKuNode.m_iCount";

        if (pdoc.contains("knownLivePoolKeysSubset")) {
            if (!pdoc["knownLivePoolKeysSubset"].isArray()) {
                return fail("pool.json knownLivePoolKeysSubset must be an array");
            }
            for (const auto& kv : pdoc["knownLivePoolKeysSubset"].items()) {
                int64_t pk = 0;
                if (!readInt(kv, 1, std::numeric_limits<int32_t>::max(), pk)) {
                    return fail("pool.json knownLivePoolKeysSubset element must be positive int");
                }
                newImpl->liveKeysSubset.insert(pk);
            }
        }

        if (!pdoc["entries"].isArray()) {
            return fail("pool.json entries must be an array");
        }
        for (const auto& ev : pdoc["entries"].items()) {
            if (!ev.isObject()) return fail("pool.json entries element must be object");
            int64_t pk = 0, ct = 0, initCopies = 0;
            if (!readInt(ev["poolKey"], 1, std::numeric_limits<int32_t>::max(), pk)) {
                return fail("pool.json entries poolKey invalid (must be positive int32)");
            }
            if (!readInt(ev["costTier"], 1, 100, ct) || costCopies.find(static_cast<int>(ct)) == costCopies.end()) {
                return fail("pool.json entries costTier invalid for poolKey " + std::to_string(pk));
            }
            if (!readInt(ev["initialCopies"], 0, 1000000, initCopies)) {
                return fail("pool.json initialCopies invalid for poolKey " + std::to_string(pk));
            }
            const bool ver = optBool(ev, "verified", false);

            auto itExist = newImpl->initialByPoolKey.find(pk);
            if (itExist != newImpl->initialByPoolKey.end()) {
                if (itExist->second.first != initCopies) {
                    return fail("initialCopies conflict for duplicate poolKey " + std::to_string(pk) +
                                ": " + std::to_string(itExist->second.first) + " vs " + std::to_string(initCopies));
                }
                return fail("duplicate poolKey entry in pool.json entries: " + std::to_string(pk));
            }

            auto itUnitCost = newImpl->costByPoolKey.find(pk);
            if (itUnitCost != newImpl->costByPoolKey.end() && itUnitCost->second != static_cast<int>(ct)) {
                return fail("pool.json entries costTier mismatch with units for poolKey " + std::to_string(pk));
            }
            if (newImpl->poolInitVerV && initCopies != costCopies.at(static_cast<int>(ct))) {
                return fail("pool.json initialCopies conflicts with poolInitCountByCost for poolKey " + std::to_string(pk));
            }

            newImpl->initialByPoolKey.emplace(pk, std::make_pair(initCopies, ver));
        }
    }

    // ---- odds.json ----
    {
        const Value& odoc = docs.at("odds.json");
        if (!odoc["levelWeightsPercent"].isObject()) {
            return fail("odds.json levelWeightsPercent must be an object");
        }
        bool fileOddsVerified = true;
        if (odoc.contains("verified")) {
            if (!odoc["verified"].isBool()) return fail("odds.json verified must be bool");
            fileOddsVerified = odoc["verified"].asBool();
        }
        const size_t expectedWidth = newImpl->tiers.size();
        for (const auto& [k, arr] : odoc["levelWeightsPercent"].members()) {
            int level = 0;
            if (!parsePositiveLevelKey(k, 1, 100000, level)) {
                return fail("odds.json levelWeightsPercent invalid level key: " + k);
            }
            if (!arr.isArray() || arr.items().size() != expectedWidth) {
                return fail("odds.json levelWeightsPercent row length mismatch for level " + k);
            }
            std::vector<double> row;
            row.reserve(expectedWidth);
            double sum = 0.0;
            for (const auto& ev : arr.items()) {
                if (!ev.isNumber()) return fail("odds.json levelWeightsPercent element must be number for level " + k);
                const double d = ev.asDouble();
                if (!std::isfinite(d) || d < 0.0) {
                    return fail("odds.json levelWeightsPercent element must be finite >= 0 for level " + k);
                }
                row.push_back(d);
                sum += d;
            }
            if (std::fabs(sum - 100.0) > 0.01) {
                return fail("odds.json levelWeightsPercent sum must be 100 for level " + k +
                            " (sum=" + std::to_string(sum) + ")");
            }
            if (fileOddsVerified) {
                newImpl->oddsPercent[level] = std::move(row);
            }
        }
    }

    // ---- ruleset.json ----
    {
        const Value& rdoc = docs.at("ruleset.json");
        if (!rdoc["costTiers"].isArray()) {
            return fail("ruleset.json costTiers must be an array");
        }
        std::vector<int> rsTiers;
        std::set<int> rsSet;
        for (const auto& tv : rdoc["costTiers"].items()) {
            int64_t t = 0;
            if (!readInt(tv, 1, 100, t) || !rsSet.insert(static_cast<int>(t)).second) {
                return fail("ruleset.json costTiers entries must be unique positive integers");
            }
            rsTiers.push_back(static_cast<int>(t));
        }
        std::set<int> unitTierSet(newImpl->tiers.begin(), newImpl->tiers.end());
        if (rsTiers.size() != newImpl->tiers.size() || rsSet != unitTierSet) {
            return fail("ruleset.json costTiers mismatch with units.json costTiers");
        }
        if (rdoc.contains("costTierCount")) {
            int64_t declaredCount = 0;
            if (!readInt(rdoc["costTierCount"], 1, 16, declaredCount) ||
                declaredCount != static_cast<int64_t>(newImpl->tiers.size())) {
                return fail("ruleset.json costTiers costTierCount mismatch with costTiers size");
            }
        }

        newImpl->shopSlotsV = 5;
        if (rdoc.contains("shopSlots")) {
            int64_t ss = 0;
            if (!readInt(rdoc["shopSlots"], 1, 32, ss)) {
                return fail("ruleset.json shopSlots out of range (must be 1..32)");
            }
            newImpl->shopSlotsV = static_cast<int>(ss);
        }
        newImpl->maxStarV = 4;
        if (rdoc.contains("maxStar")) {
            int64_t ms = 0;
            if (!readInt(rdoc["maxStar"], 1, 64, ms)) {
                return fail("ruleset.json maxStar invalid (must be >= 1)");
            }
            newImpl->maxStarV = static_cast<int>(ms);
        }

        if (rdoc.contains("starRules")) {
            if (!rdoc["starRules"].isObject()) return fail("ruleset.json starRules must be object");
            for (const auto& [k, sv] : rdoc["starRules"].members()) {
                int star = 0;
                if (!parsePositiveLevelKey(k, 1, 64, star) || !sv.isObject()) {
                    return fail("ruleset.json starRules invalid key/entry: " + k);
                }
                int64_t mergeArity = 0;
                if (!readInt(sv["mergeArity"], 2, 64, mergeArity)) {
                    return fail("ruleset.json starRules mergeArity invalid for star " + k);
                }
                std::optional<int64_t> poolCopiesOpt;
                if (sv.contains("poolCopiesOut") && !sv["poolCopiesOut"].isNull()) {
                    int64_t pc = 0;
                    if (!readInt(sv["poolCopiesOut"], 0, 1000000000, pc)) {
                        return fail("ruleset.json starRules poolCopiesOut invalid for star " + k);
                    }
                    poolCopiesOpt = pc;
                }
                StarRule sr;
                sr.star = star;
                sr.mergeArity = static_cast<int>(mergeArity);
                sr.poolCopiesOut = poolCopiesOpt;
                sr.verified = optBool(sv, "verified", false);
                newImpl->starRules[star] = sr;
            }
        }

        newImpl->renormV = optBool(rdoc, "renormalizeEmptyCostBands", true);
        newImpl->renormVerV = optBool(rdoc, "renormalizeEmptyCostBandsVerified", false);
        newImpl->shopRetV = optBool(rdoc, "shopReturnBeforeRefresh", true);
        newImpl->shopRetVerV = optBool(rdoc, "shopReturnBeforeRefreshVerified", false);

        const std::string rsPlane = rdoc["poolCountPrimaryPlane"].stringOr("");
        if (!rsPlane.empty()) newImpl->plane = rsPlane;
        newImpl->elimRule = rdoc["eliminationReturnRule"].stringOr("unverified_interval_envelope");
        if (newImpl->elimRule.empty()) newImpl->elimRule = "unverified_interval_envelope";

        newImpl->interestVerV = optBool(rdoc, "interestVerified", false);
        if (rdoc.contains("interestBands")) {
            if (!rdoc["interestBands"].isArray()) return fail("ruleset.json interestBands must be array");
            if (newImpl->interestVerV) {
                for (const auto& iv : rdoc["interestBands"].items()) {
                    int64_t v = 0;
                    if (!readInt(iv, 0, std::numeric_limits<int32_t>::max(), v)) {
                        return fail("ruleset.json interestBands element invalid");
                    }
                    newImpl->interestV.push_back(static_cast<int>(v));
                }
            }
        }
        if (rdoc.contains("interestBandsCandidate")) {
            if (!rdoc["interestBandsCandidate"].isArray()) return fail("ruleset.json interestBandsCandidate must be array");
            for (const auto& iv : rdoc["interestBandsCandidate"].items()) {
                int64_t v = 0;
                if (!readInt(iv, 0, std::numeric_limits<int32_t>::max(), v)) {
                    return fail("ruleset.json interestBandsCandidate element invalid");
                }
                newImpl->interestCandV.push_back(static_cast<int>(v));
            }
        }
    }

    newImpl->identity = BundleIdentity{season, mode, clientDataVersion, rulesVersion};
    newImpl->fp = expectedFpLower;
    newImpl->bundleIdHashV = fnv1a64(newImpl->fp);
    newImpl->loaded = true;
    newImpl->err.clear();

    impl_ = std::move(newImpl);
    if (error) error->clear();
    return true;
}

bool IdCatalog::loaded() const { return impl_ != nullptr && impl_->loaded; }

const std::string& IdCatalog::lastError() const {
    static const std::string kEmpty;
    return impl_ ? impl_->err : kEmpty;
}

void IdCatalog::clear() { impl_ = std::make_shared<Impl>(); }

const UnitDefinition* IdCatalog::findUnit(int64_t definitionId) const {
    if (!impl_) return nullptr;
    const auto it = impl_->byDefId.find(definitionId);
    if (it == impl_->byDefId.end()) return nullptr;
    return &impl_->units[it->second];
}

// Returns nullopt for non-pool/unmapped (poolKey==0); callers wanting sentinel 0 use .value_or(0).
std::optional<int32_t> IdCatalog::poolKeyForDefinition(int64_t definitionId) const {
    const UnitDefinition* u = findUnit(definitionId);
    if (u != nullptr && u->poolKey > 0) return std::optional<int32_t>(u->poolKey);
    return std::nullopt;
}

const std::vector<UnitDefinition>& IdCatalog::units() const {
    static const std::vector<UnitDefinition> kEmpty;
    return impl_ ? impl_->units : kEmpty;
}

std::optional<int64_t> IdCatalog::poolInitialCopies(int costTier) const {
    if (!impl_ || !impl_->poolInitVerV) return std::nullopt;
    const auto it = impl_->initialByCost.find(costTier);
    if (it == impl_->initialByCost.end() || !it->second.second) return std::nullopt;
    return it->second.first;
}

std::optional<int64_t> IdCatalog::poolInitialCopiesByKey(int64_t poolKey) const {
    if (!impl_ || poolKey <= 0) return std::nullopt;
    const auto it = impl_->initialByPoolKey.find(poolKey);
    if (it != impl_->initialByPoolKey.end()) {
        if (it->second.second || impl_->poolInitVerV) return it->second.first;
        return std::nullopt;
    }
    const auto itCost = impl_->costByPoolKey.find(poolKey);
    if (itCost != impl_->costByPoolKey.end()) {
        return poolInitialCopies(itCost->second);
    }
    return std::nullopt;
}

bool IdCatalog::poolInitialCopiesVerified() const { return impl_ != nullptr && impl_->poolInitVerV; }

std::optional<std::vector<double>> IdCatalog::levelWeightsPercent(int level) const {
    if (!impl_) return std::nullopt;
    const auto it = impl_->oddsPercent.find(level);
    if (it == impl_->oddsPercent.end()) return std::nullopt;
    return it->second;
}

std::map<int, std::vector<double>> IdCatalog::allLevelWeightsPercent() const {
    return impl_ ? impl_->oddsPercent : std::map<int, std::vector<double>>{};
}

std::optional<StarRule> IdCatalog::starRule(int star) const {
    if (!impl_) return std::nullopt;
    const auto it = impl_->starRules.find(star);
    if (it == impl_->starRules.end()) return std::nullopt;
    return it->second;
}

std::optional<int64_t> IdCatalog::poolCopiesConsumed(int star) const {
    const auto sr = starRule(star);
    if (sr.has_value() && sr->verified && sr->poolCopiesOut.has_value()) return sr->poolCopiesOut;
    return std::nullopt;
}

std::optional<int64_t> IdCatalog::poolCopiesConsumed(bool poolEligible, int star) const {
    if (!poolEligible) return std::optional<int64_t>(int64_t(0));
    return poolCopiesConsumed(star);
}

std::optional<int> IdCatalog::mergeArity(int star) const {
    const auto sr = starRule(star);
    if (sr.has_value() && sr->verified && sr->mergeArity >= 2) return sr->mergeArity;
    return std::nullopt;
}

const std::vector<int>& IdCatalog::costTiers() const {
    static const std::vector<int> kEmpty;
    return impl_ ? impl_->tiers : kEmpty;
}

int IdCatalog::costTierCount() const { return impl_ ? static_cast<int>(impl_->tiers.size()) : 0; }

int IdCatalog::shopSlots() const { return impl_ ? impl_->shopSlotsV : 5; }

int IdCatalog::maxStar() const { return impl_ ? impl_->maxStarV : 4; }

bool IdCatalog::renormalizeEmptyCostBands() const { return impl_ ? impl_->renormV : true; }

bool IdCatalog::renormalizeEmptyCostBandsVerified() const { return impl_ != nullptr && impl_->renormVerV; }

bool IdCatalog::shopReturnBeforeRefresh() const { return impl_ ? impl_->shopRetV : true; }

bool IdCatalog::shopReturnBeforeRefreshVerified() const { return impl_ != nullptr && impl_->shopRetVerV; }

std::string IdCatalog::poolCountPrimaryPlane() const { return impl_ ? impl_->plane : std::string{}; }

std::string IdCatalog::eliminationReturnRule() const { return impl_ ? impl_->elimRule : std::string{}; }

std::vector<int> IdCatalog::interestBands() const {
    if (!impl_ || !impl_->interestVerV) return {};
    return impl_->interestV;
}

std::vector<int> IdCatalog::interestBandsCandidate() const {
    return impl_ ? impl_->interestCandV : std::vector<int>{};
}

bool IdCatalog::interestVerified() const { return impl_ != nullptr && impl_->interestVerV; }

const BundleIdentity& IdCatalog::identity() const {
    static const BundleIdentity kEmpty{};
    return impl_ ? impl_->identity : kEmpty;
}

std::string IdCatalog::bundleFingerprint() const { return impl_ ? impl_->fp : std::string{}; }

const std::unordered_set<int64_t>& IdCatalog::knownLivePoolKeysSubset() const {
    static const std::unordered_set<int64_t> kEmpty;
    return impl_ ? impl_->liveKeysSubset : kEmpty;
}

uint64_t IdCatalog::bundleIdHash() const { return impl_ ? impl_->bundleIdHashV : 0; }

namespace cacheparse {

std::vector<int32_t> parsePipeIds(const std::string& s, std::vector<int32_t>* sentinelFlagsOut) {
    std::vector<int32_t> out;
    std::vector<int32_t> localSentinels;
    std::vector<int32_t>& sentDst = sentinelFlagsOut ? *sentinelFlagsOut : localSentinels;

    size_t pos = 0;
    while (true) {
        const size_t bar = s.find('|', pos);
        const std::string_view rawTok =
            (bar == std::string::npos) ? std::string_view(s).substr(pos) : std::string_view(s).substr(pos, bar - pos);
        const std::string_view tok = trimView(rawTok);
        if (!tok.empty()) {
            int64_t val = 0;
            if (parseStrictInt64(tok, val) && val >= std::numeric_limits<int32_t>::min() &&
                val <= std::numeric_limits<int32_t>::max()) {
                const int32_t v = static_cast<int32_t>(val);
                if (v == 0 || v == -1) {
                    if (std::find(sentDst.begin(), sentDst.end(), v) == sentDst.end()) {
                        sentDst.push_back(v);
                    }
                } else {
                    if (std::find(out.begin(), out.end(), v) == out.end()) {
                        out.push_back(v);
                    }
                }
            }
        }
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    return out;
}

std::optional<int64_t> parseOptionalId(const std::string& s) {
    const std::string_view t = trimView(s);
    if (t.empty()) return std::nullopt;
    for (char c : t) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    uint64_t val = 0;
    const auto r = std::from_chars(t.data(), t.data() + t.size(), val, 10);
    if (r.ec != std::errc() || r.ptr != t.data() + t.size()) return std::nullopt;
    if (val == 0 || val > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return std::nullopt;
    return static_cast<int64_t>(val);
}

std::optional<json::Value> unwrapDataField(const json::Value& outer) {
    if (!outer.isObject() || !outer.contains("d")) return std::nullopt;
    const auto& d = outer["d"];
    if (d.isString()) {
        auto parsed = json::Value::parse(d.asString());
        if (parsed.has_value() && !parsed->isNull()) return parsed;
        return std::nullopt;
    }
    if (d.isObject() || d.isArray()) {
        return std::optional<json::Value>(d);
    }
    return std::nullopt;
}

} // namespace cacheparse
} // namespace jcc::counter
