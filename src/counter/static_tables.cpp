#include "counter/static_tables.h"

#include "common/sha256.h"

#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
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

std::string_view trimAscii(std::string_view s) {
    auto isWs = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    };
    size_t a = 0, b = s.size();
    while (a < b && isWs(s[a])) ++a;
    while (b > a && isWs(s[b - 1])) --b;
    return s.substr(a, b - a);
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
    std::string d = dir;
    while (!d.empty() && (d.back() == '/' || d.back() == '\\')) d.pop_back();
    if (d.empty()) return name;
    return d + "/" + name;
}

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

std::string canonicalManifestText(const std::string& season, const std::string& mode,
                                  const std::string& clientDataVersion, const std::string& rulesVersion,
                                  const std::map<std::string, std::string>& filesLower) {
    std::string c;
    c += "season=" + season + "\n";
    c += "mode=" + mode + "\n";
    c += "clientDataVersion=" + clientDataVersion + "\n";
    c += "rulesVersion=" + rulesVersion + "\n";
    for (const auto& [name, hashLower] : filesLower) {
        c += name + "=" + hashLower + "\n";
    }
    return c;
}

} // namespace

bool StaticTables::loadFromDir(const std::string& dir, std::string* error, const BundleIdentity* expectedIdentity) {
    auto fail = [&](const std::string& msg) -> bool {
        error_ = msg;
        if (error) *error = msg;
        return false;
    };

    std::string jerr;
    const auto manifestOpt = Value::parseFile(pathJoin(dir, "static_tables_manifest.json"), &jerr);
    if (!manifestOpt.has_value() || !manifestOpt->isObject()) {
        return fail("static_tables_manifest.json parse failed or not an object: " + jerr);
    }
    const Value& m = *manifestOpt;

    if (!m["season"].isString() || trimAscii(m["season"].asString()).empty()) {
        return fail("manifest season must be a non-empty string");
    }
    const std::string season = m["season"].asString();

    const auto modeOpt = stringOrNumberText(m["mode"]);
    if (!modeOpt.has_value() || trimAscii(*modeOpt).empty()) {
        return fail("manifest mode must be a non-empty string or integer number");
    }
    const std::string mode = *modeOpt;

    if (!m["clientDataVersion"].isString() || trimAscii(m["clientDataVersion"].asString()).empty()) {
        return fail("manifest clientDataVersion must be a non-empty string");
    }
    const std::string clientDataVersion = m["clientDataVersion"].asString();

    if (!m["rulesVersion"].isString() || trimAscii(m["rulesVersion"].asString()).empty()) {
        return fail("manifest rulesVersion must be a non-empty string");
    }
    const std::string rulesVersion = m["rulesVersion"].asString();

    if (m.contains("setId") && !m["setId"].isNull()) {
        const auto setIdOpt = stringOrNumberText(m["setId"]);
        if (!setIdOpt.has_value() || *setIdOpt != mode) {
            return fail("manifest setId mismatch with mode: setId=" +
                        (setIdOpt.has_value() ? *setIdOpt : std::string("<invalid>")) + " mode=" + mode);
        }
    }

    if (!m["files"].isObject() || m["files"].members().empty()) {
        return fail("manifest files must be a non-empty object");
    }
    std::map<std::string, std::string> filesLower;
    for (const auto& [name, hashVal] : m["files"].members()) {
        if (!isSafeFileName(name)) {
            return fail("unsafe file name in manifest files: " + name);
        }
        if (!hashVal.isString() || !isHex64(hashVal.asString())) {
            return fail("manifest files[" + name + "] must be a 64-char hex sha256 string");
        }
        filesLower[name] = lowerAscii(hashVal.asString());
    }
    for (const char* req : {"traits.json", "items.json", "augments.json"}) {
        if (filesLower.find(req) == filesLower.end()) {
            return fail(std::string("manifest files missing required key ") + req);
        }
    }

    if (!m["counts"].isObject()) {
        return fail("manifest counts must be an object");
    }
    int64_t declaredTraits = 0, declaredItems = 0, declaredAugments = 0;
    if (!readInt(m["counts"]["traits"], 0, std::numeric_limits<int32_t>::max(), declaredTraits) ||
        !readInt(m["counts"]["items"], 0, std::numeric_limits<int32_t>::max(), declaredItems) ||
        !readInt(m["counts"]["augments"], 0, std::numeric_limits<int32_t>::max(), declaredAugments)) {
        return fail("manifest counts traits/items/augments must be non-negative integers");
    }

    if (!m["bindingFingerprint"].isString() || !isHex64(m["bindingFingerprint"].asString())) {
        return fail("manifest bindingFingerprint must be a 64-char hex string");
    }
    const std::string expectedFpLower = lowerAscii(m["bindingFingerprint"].asString());

    for (const auto& [name, expectedSha] : filesLower) {
        const auto actualSha = jcc::crypto::sha256FileHex(pathJoin(dir, name));
        if (!actualSha.has_value()) {
            return fail("cannot read file listed in manifest files: " + name);
        }
        if (lowerAscii(*actualSha) != expectedSha) {
            return fail("sha256 mismatch for " + name);
        }
    }

    const std::string canonical =
        canonicalManifestText(season, mode, clientDataVersion, rulesVersion, filesLower);
    const std::string calcFp = jcc::crypto::sha256Hex(canonical);
    if (calcFp != expectedFpLower) {
        return fail("bindingFingerprint mismatch (season/mode/clientDataVersion/rulesVersion/files binding failed)");
    }

    if (expectedIdentity != nullptr) {
        if (!expectedIdentity->season.empty() && expectedIdentity->season != season) {
            return fail("expected season mismatch: expected '" + expectedIdentity->season + "', manifest season '" + season + "'");
        }
        if (!expectedIdentity->mode.empty() && expectedIdentity->mode != mode) {
            return fail("expected mode mismatch: expected '" + expectedIdentity->mode + "', manifest mode '" + mode + "'");
        }
        if (!expectedIdentity->clientDataVersion.empty() && expectedIdentity->clientDataVersion != clientDataVersion) {
            return fail("expected clientDataVersion mismatch: expected '" + expectedIdentity->clientDataVersion +
                        "', manifest clientDataVersion '" + clientDataVersion + "'");
        }
        if (!expectedIdentity->rulesVersion.empty() && expectedIdentity->rulesVersion != rulesVersion) {
            return fail("expected rulesVersion mismatch: expected '" + expectedIdentity->rulesVersion +
                        "', manifest rulesVersion '" + rulesVersion + "'");
        }
    }

    std::map<std::string, Value> docs;
    for (const char* fname : {"traits.json", "items.json", "augments.json"}) {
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

    StaticTables tmp;
    constexpr int64_t kIntMax = std::numeric_limits<int32_t>::max();

    const Value& traitsArr = docs.at("traits.json")["traits"];
    if (!traitsArr.isArray() || traitsArr.items().empty()) {
        return fail("traits.json traits must be a non-empty array");
    }
    tmp.traits_.reserve(traitsArr.items().size());
    for (size_t i = 0; i < traitsArr.items().size(); ++i) {
        const Value& row = traitsArr.items()[i];
        const std::string tag = "traits.json row " + std::to_string(i);
        if (!row.isObject()) return fail(tag + " must be an object");
        int64_t checkId = 0, type = 0, maxLevel = 0;
        if (!readInt(row["checkId"], 1, kIntMax, checkId)) {
            return fail(tag + " checkId must be a positive int32");
        }
        if (!row["name"].isString() || trimAscii(row["name"].asString()).empty()) {
            return fail(tag + " name must be a non-empty string");
        }
        if (!readInt(row["type"], 0, 1, type)) {
            return fail(tag + " type must be 0 or 1 for checkId " + std::to_string(checkId));
        }
        const std::string kind = row["kind"].isString() ? row["kind"].asString() : std::string();
        if (kind.empty() || kind != traitKindFromType(static_cast<int>(type))) {
            return fail(tag + " kind mismatch with type for checkId " + std::to_string(checkId));
        }
        if (!readInt(row["maxLevel"], 1, kIntMax, maxLevel)) {
            return fail(tag + " maxLevel must be >= 1 for checkId " + std::to_string(checkId));
        }
        const Value& thArr = row["thresholds"];
        if (!thArr.isArray() || thArr.items().size() != static_cast<size_t>(maxLevel)) {
            return fail(tag + " thresholds length must equal maxLevel for checkId " + std::to_string(checkId));
        }
        TraitDefinition td;
        td.checkId = static_cast<int32_t>(checkId);
        td.name = row["name"].asString();
        td.type = static_cast<int>(type);
        td.kind = kind;
        td.maxLevel = static_cast<int>(maxLevel);
        td.thresholds.reserve(thArr.items().size());
        for (size_t k = 0; k < thArr.items().size(); ++k) {
            int64_t th = 0;
            if (!readInt(thArr.items()[k], 1, kIntMax, th)) {
                return fail(tag + " thresholds elements must be positive int32 for checkId " + std::to_string(checkId));
            }
            if (k > 0 && th < td.thresholds.back()) {
                return fail(tag + " thresholds must be non-decreasing for checkId " + std::to_string(checkId));
            }
            td.thresholds.push_back(static_cast<int32_t>(th));
        }
        const Value& lvArr = row["levels"];
        if (!lvArr.isArray() || lvArr.items().size() != td.thresholds.size()) {
            return fail(tag + " levels length must equal thresholds size for checkId " + std::to_string(checkId));
        }
        td.levels.reserve(lvArr.items().size());
        for (size_t k = 0; k < lvArr.items().size(); ++k) {
            const Value& lv = lvArr.items()[k];
            int64_t levelNum = 0, num = 0;
            if (!lv.isObject() || !readInt(lv["level"], 1, kIntMax, levelNum) ||
                levelNum != static_cast<int64_t>(k + 1)) {
                return fail(tag + " levels[i].level must equal i+1 for checkId " + std::to_string(checkId));
            }
            if (!readInt(lv["num"], 1, kIntMax, num) || num != td.thresholds[k]) {
                return fail(tag + " levels[i].num must equal thresholds[i] for checkId " + std::to_string(checkId));
            }
            TraitLevelInfo info;
            info.level = static_cast<int>(levelNum);
            info.num = static_cast<int>(num);
            if (lv.contains("desc")) {
                if (!lv["desc"].isString()) {
                    return fail(tag + " levels[i].desc must be a string for checkId " + std::to_string(checkId));
                }
                info.desc = lv["desc"].asString();
            }
            td.levels.push_back(std::move(info));
        }
        if (!tmp.traitIndex_.emplace(td.checkId, tmp.traits_.size()).second) {
            return fail("duplicate trait checkId " + std::to_string(td.checkId));
        }
        tmp.traits_.push_back(std::move(td));
    }

    const Value& itemsArr = docs.at("items.json")["items"];
    if (!itemsArr.isArray() || itemsArr.items().empty()) {
        return fail("items.json items must be a non-empty array");
    }
    tmp.items_.reserve(itemsArr.items().size());
    for (size_t i = 0; i < itemsArr.items().size(); ++i) {
        const Value& row = itemsArr.items()[i];
        const std::string tag = "items.json row " + std::to_string(i);
        if (!row.isObject()) return fail(tag + " must be an object");
        int64_t id = 0;
        if (!readInt(row["id"], 1, kIntMax, id)) {
            return fail(tag + " id must be a positive int32");
        }
        if (!row["name"].isString() || trimAscii(row["name"].asString()).empty()) {
            return fail(tag + " name must be a non-empty string for id " + std::to_string(id));
        }
        if (!row["rawType"].isString()) {
            return fail(tag + " rawType must be a string for id " + std::to_string(id));
        }
        const std::string rawType = row["rawType"].asString();
        if (!row["kind"].isString() || row["kind"].asString() != itemKindFromRawType(rawType)) {
            return fail(tag + " kind mismatch with rawType for id " + std::to_string(id));
        }
        ItemDefinition it;
        it.id = static_cast<int32_t>(id);
        it.name = row["name"].asString();
        it.rawType = rawType;
        it.kind = row["kind"].asString();
        const Value& comps = row["components"];
        if (!comps.isArray() || (comps.items().size() != 0 && comps.items().size() != 2)) {
            return fail(tag + " components array size must be 0 or 2 for id " + std::to_string(id));
        }
        for (const Value& cv : comps.items()) {
            int64_t cid = 0;
            if (!readInt(cv, 1, kIntMax, cid)) {
                return fail(tag + " components must be positive integers (never 0) for id " + std::to_string(id));
            }
            it.components.push_back(static_cast<int32_t>(cid));
        }
        if (row.contains("emblemTraitId") && row["emblemTraitId"].isNull()) {
            it.emblemTraitId = std::nullopt;
        } else {
            int64_t et = 0;
            if (!row.contains("emblemTraitId") || !readInt(row["emblemTraitId"], 1, kIntMax, et)) {
                return fail(tag + " emblemTraitId must be null or a positive int32 for id " + std::to_string(id));
            }
            it.emblemTraitId = static_cast<int32_t>(et);
        }
        if (!tmp.itemIndex_.emplace(it.id, tmp.items_.size()).second) {
            return fail("duplicate item id " + std::to_string(it.id));
        }
        tmp.items_.push_back(std::move(it));
    }

    for (const ItemDefinition& it : tmp.items_) {
        for (int32_t comp : it.components) {
            if (comp <= 0 || tmp.itemIndex_.find(comp) == tmp.itemIndex_.end()) {
                return fail("recipe components closure failed: item " + std::to_string(it.id) +
                            " references missing component " + std::to_string(comp));
            }
        }
        if (it.emblemTraitId.has_value() &&
            tmp.traitIndex_.find(*it.emblemTraitId) == tmp.traitIndex_.end()) {
            return fail("emblemTraitId closure failed: item " + std::to_string(it.id) +
                        " references missing trait checkId " + std::to_string(*it.emblemTraitId));
        }
    }

    const Value& augArr = docs.at("augments.json")["augments"];
    if (!augArr.isArray() || augArr.items().empty()) {
        return fail("augments.json augments must be a non-empty array");
    }
    tmp.augments_.reserve(augArr.items().size());
    for (size_t i = 0; i < augArr.items().size(); ++i) {
        const Value& row = augArr.items()[i];
        const std::string tag = "augments.json row " + std::to_string(i);
        if (!row.isObject()) return fail(tag + " must be an object");
        int64_t id = 0, level = 0, het = 0;
        if (!readInt(row["id"], 1, kIntMax, id)) {
            return fail(tag + " id must be a positive int32");
        }
        if (!row["name"].isString() || trimAscii(row["name"].asString()).empty()) {
            return fail(tag + " name must be a non-empty string for id " + std::to_string(id));
        }
        if (!readInt(row["level"], 1, 10, level)) {
            return fail(tag + " level must be an integer in 1..10 for id " + std::to_string(id));
        }
        if (!row["isLegend"].isBool()) {
            return fail(tag + " isLegend must be a JSON boolean for id " + std::to_string(id));
        }
        if (!readInt(row["heroEnhancementType"], 0, kIntMax, het)) {
            return fail(tag + " heroEnhancementType must be a non-negative int for id " + std::to_string(id));
        }
        if (!row["desc"].isString() || !row["icon"].isString()) {
            return fail(tag + " desc and icon must be strings for id " + std::to_string(id));
        }
        AugmentDefinition ad;
        ad.id = static_cast<int32_t>(id);
        ad.name = row["name"].asString();
        ad.level = static_cast<int>(level);
        ad.isLegend = row["isLegend"].asBool();
        ad.heroEnhancementType = static_cast<int>(het);
        ad.desc = row["desc"].asString();
        ad.icon = row["icon"].asString();
        if (!tmp.augmentIndex_.emplace(ad.id, tmp.augments_.size()).second) {
            return fail("duplicate augment id " + std::to_string(ad.id));
        }
        tmp.augments_.push_back(std::move(ad));
    }

    if (static_cast<int64_t>(tmp.traits_.size()) != declaredTraits ||
        static_cast<int64_t>(tmp.items_.size()) != declaredItems ||
        static_cast<int64_t>(tmp.augments_.size()) != declaredAugments) {
        return fail("count mismatch: manifest counts (" + std::to_string(declaredTraits) + "," +
                    std::to_string(declaredItems) + "," + std::to_string(declaredAugments) + ") vs actual (" +
                    std::to_string(tmp.traits_.size()) + "," + std::to_string(tmp.items_.size()) + "," +
                    std::to_string(tmp.augments_.size()) + ")");
    }

    tmp.identity_ = BundleIdentity{season, mode, clientDataVersion, rulesVersion};
    tmp.fingerprint_ = expectedFpLower;
    tmp.sourceInfo_ = (m.contains("source") && m["source"].isObject()) ? m["source"] : Value::object();
    tmp.error_.clear();
    tmp.loaded_ = true;

    *this = std::move(tmp);
    if (error) error->clear();
    return true;
}

void StaticTables::clear() {
    loaded_ = false;
    error_.clear();
    identity_ = BundleIdentity{};
    fingerprint_.clear();
    sourceInfo_ = Value();
    traits_.clear();
    traitIndex_.clear();
    items_.clear();
    itemIndex_.clear();
    augments_.clear();
    augmentIndex_.clear();
}

const TraitDefinition* StaticTables::findTrait(int32_t checkId) const noexcept {
    const auto it = traitIndex_.find(checkId);
    if (it == traitIndex_.end() || it->second >= traits_.size()) return nullptr;
    return &traits_[it->second];
}

const ItemDefinition* StaticTables::findItem(int32_t id) const noexcept {
    const auto it = itemIndex_.find(id);
    if (it == itemIndex_.end() || it->second >= items_.size()) return nullptr;
    return &items_[it->second];
}

const AugmentDefinition* StaticTables::findAugment(int32_t id) const noexcept {
    const auto it = augmentIndex_.find(id);
    if (it == augmentIndex_.end() || it->second >= augments_.size()) return nullptr;
    return &augments_[it->second];
}

bool StaticTables::validateAgainstCatalog(const IdCatalog& cat, std::string* error) const {
    auto fail = [&](const std::string& msg) -> bool {
        if (error) *error = msg;
        return false;
    };
    if (!loaded_) return fail("static tables not loaded");
    if (!cat.loaded()) return fail("IdCatalog not loaded");

    const BundleIdentity& ci = cat.identity();
    if (identity_.season != ci.season) {
        return fail("identity season mismatch: static tables '" + identity_.season + "' vs catalog '" + ci.season + "'");
    }
    if (identity_.mode != ci.mode) {
        return fail("identity mode mismatch: static tables '" + identity_.mode + "' vs catalog '" + ci.mode + "'");
    }
    if (identity_.clientDataVersion != ci.clientDataVersion) {
        return fail("identity clientDataVersion mismatch: static tables '" + identity_.clientDataVersion +
                    "' vs catalog '" + ci.clientDataVersion + "'");
    }
    if (identity_.rulesVersion != ci.rulesVersion) {
        return fail("identity rulesVersion mismatch: static tables '" + identity_.rulesVersion + "' vs catalog '" +
                    ci.rulesVersion + "'");
    }

    for (const UnitDefinition& u : cat.units()) {
        for (int32_t t : u.traits) {
            if (findTrait(t) == nullptr) {
                return fail("unit " + std::to_string(u.definitionId) + " references missing trait checkId " +
                            std::to_string(t));
            }
        }
        if (u.poolEligible && u.costTier <= 0) {
            return fail("poolEligible unit " + std::to_string(u.definitionId) + " has non-positive costTier " +
                        std::to_string(u.costTier));
        }
    }

    if (error) error->clear();
    return true;
}

std::string StaticTables::itemKindFromRawType(const std::string& rawType) {
    if (rawType == "基础装备") return "Basic";
    if (rawType == "成型装备") return "Completed";
    if (rawType == "光明武器") return "Radiant";
    if (rawType == "神器装备") return "Artifact";
    if (rawType == "转职纹章") return "Emblem";
    if (rawType == "辅助装备") return "Support";
    if (rawType == "特殊装备") return "Special";
    return "Unknown";
}

std::string StaticTables::traitKindFromType(int type) {
    if (type == 0) return "species";
    if (type == 1) return "class";
    return "";
}

} // namespace jcc::counter
