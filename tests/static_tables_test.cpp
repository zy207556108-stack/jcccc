#include "counter/static_tables.h"

#include "common/json.h"
#include "common/sha256.h"
#include "counter/id_catalog.h"

#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

using jcc::counter::AugmentDefinition;
using jcc::counter::BundleIdentity;
using jcc::counter::IdCatalog;
using jcc::counter::ItemDefinition;
using jcc::counter::StaticTables;
using jcc::counter::TraitDefinition;
using jcc::crypto::sha256FileHex;
using jcc::crypto::sha256Hex;
using jcc::json::Value;
namespace fs = std::filesystem;

int g_checks = 0;
int g_failures = 0;

void check(bool ok, const std::string& msg) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::fprintf(stderr, "[FAIL] %s\n", msg.c_str());
    }
}

std::string lowerHexStr(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

long currentPid() {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

fs::path findRepoRoot() {
    std::error_code ec;
    if (fs::exists("data/sets/S20/19.19.3/static_tables_manifest.json", ec)) {
        return fs::current_path(ec);
    }
    return fs::path("D:/jcc");
}

bool writeBytes(const fs::path& p, const std::string& data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

std::string readBytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

Value loadJsonObj(const fs::path& p) {
    std::string err;
    auto v = Value::parseFile(p.string(), &err);
    if (!v.has_value()) {
        std::fprintf(stderr, "failed to parse %s: %s\n", p.string().c_str(), err.c_str());
        return Value();
    }
    return *v;
}

bool saveJsonObj(const fs::path& p, const Value& v) {
    return writeBytes(p, v.dump(2));
}

const std::vector<std::string> kStaticFiles = {
    "traits.json", "items.json", "augments.json", "static_tables_manifest.json",
};

bool copyStaticTo(const fs::path& srcDir, const fs::path& dstDir) {
    std::error_code ec;
    fs::remove_all(dstDir, ec);
    ec.clear();
    fs::create_directories(dstDir, ec);
    if (ec) return false;
    for (const std::string& name : kStaticFiles) {
        fs::copy_file(srcDir / name, dstDir / name, fs::copy_options::overwrite_existing, ec);
        if (ec) return false;
    }
    return true;
}

std::string canonicalStaticText(const Value& m) {
    std::string c;
    c += "season=" + m["season"].asString() + "\n";
    const Value& mv = m["mode"];
    c += "mode=" + (mv.isString() ? mv.asString() : std::to_string(mv.asInt64())) + "\n";
    c += "clientDataVersion=" + m["clientDataVersion"].asString() + "\n";
    c += "rulesVersion=" + m["rulesVersion"].asString() + "\n";
    for (const auto& kv : m["files"].members()) {
        c += kv.first + "=" + lowerHexStr(kv.second.asString()) + "\n";
    }
    return c;
}

bool recomputeStaticManifest(const fs::path& dir) {
    const fs::path mp = dir / "static_tables_manifest.json";
    Value m = loadJsonObj(mp);
    if (!m.isObject() || !m["files"].isObject()) return false;
    Value files = Value::object();
    for (const auto& kv : m["files"].members()) {
        const auto sha = sha256FileHex((dir / kv.first).string());
        if (!sha.has_value()) return false;
        files.set(kv.first, Value::str(lowerHexStr(*sha)));
    }
    m.set("files", files);
    m.set("bindingFingerprint", Value::str(sha256Hex(canonicalStaticText(m))));
    return saveJsonObj(mp, m);
}

struct NegativeResult {
    bool loadOk = true;
    std::string err;
};

NegativeResult runRehashedCase(const fs::path& root, const fs::path& bundleDir,
                              const std::string& caseName,
                              const std::function<void(const fs::path&, Value&)>& mutator) {
    const fs::path dir = root / caseName;
    if (!copyStaticTo(bundleDir, dir)) {
        return {true, "copy failed"};
    }
    Value manifest = loadJsonObj(dir / "static_tables_manifest.json");
    mutator(dir, manifest);
    if (!saveJsonObj(dir / "static_tables_manifest.json", manifest)) {
        return {true, "manifest write failed"};
    }
    if (!recomputeStaticManifest(dir)) {
        return {true, "rehash failed"};
    }
    StaticTables st;
    std::string err;
    const bool ok = st.loadFromDir(dir.string(), &err);
    return {ok, err};
}

struct TempDirGuard {
    fs::path p;
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

} // namespace

int main() {
    try {
        const fs::path repoRoot = findRepoRoot();
        const fs::path bundleDir = repoRoot / "data/sets/S20/19.19.3";
        const fs::path tmpRoot = repoRoot / "build" / "work_static" / ("test_tmp_" + std::to_string(currentPid()));
        {
            std::error_code ec;
            fs::remove_all(tmpRoot, ec);
            fs::create_directories(tmpRoot, ec);
        }
        TempDirGuard guard{tmpRoot};

        IdCatalog cat;
        std::string err;
        check(cat.loadBundleDir(bundleDir.string(), &err), "IdCatalog loads main bundle: " + err);
        check(cat.loaded(), "IdCatalog loaded() true");

        // 1. Real static tables load + joint validation with IdCatalog.
        StaticTables st;
        check(st.loadFromDir(bundleDir.string(), &err, &cat.identity()), "StaticTables loadFromDir succeeds: " + err);
        check(st.loaded(), "StaticTables loaded() true");
        check(st.lastError().empty(), "lastError empty after success");
        check(st.validateAgainstCatalog(cat, &err), "validateAgainstCatalog true: " + err);
        check(err.empty(), "validateAgainstCatalog clears error output");
        check(st.traitCount() == 49, "traitCount == 49");
        check(st.itemCount() == 172, "itemCount == 172");
        check(st.augmentCount() == 364, "augmentCount == 364");
        check(st.traits().size() == 49 && st.items().size() == 172 && st.augments().size() == 364,
              "vector sizes match counts");
        check(st.identity().season == cat.identity().season, "identity season equals catalog");
        check(st.identity().mode == cat.identity().mode, "identity mode equals catalog");
        check(st.identity().clientDataVersion == cat.identity().clientDataVersion,
              "identity clientDataVersion equals catalog");
        check(st.identity().rulesVersion == cat.identity().rulesVersion,
              "identity rulesVersion equals catalog");
        check(st.bindingFingerprint().size() == 64, "bindingFingerprint is 64 hex chars");
        check(st.bindingFingerprint() ==
                  "213993d484c6bb6cfa5178f2eaa9730108348f2035b83f3dc2889cb3fc42abca",
              "bindingFingerprint matches generated manifest fingerprint");
        check(st.sourceInfo().isObject(), "sourceInfo is object");
        check(st.sourceInfo().contains("tables") && st.sourceInfo()["tables"].isObject(),
              "sourceInfo contains tables object");
        check(st.sourceInfo()["tables"].contains("trait.js") &&
                  st.sourceInfo()["tables"].contains("equip.js") &&
                  st.sourceInfo()["tables"].contains("hex.js"),
              "sourceInfo tables has all three cache entries");
        check(st.sourceInfo().contains("chessJsCacheSha256"), "sourceInfo records chessJsCacheSha256");

        // pathJoin trailing slash/backslash tolerance
        StaticTables stSlash;
        check(stSlash.loadFromDir(bundleDir.string() + "/", &err, nullptr),
              "loadFromDir with trailing slash succeeds: " + err);
        check(stSlash.bindingFingerprint() == st.bindingFingerprint(), "trailing slash fingerprint identical");

        // 2. Trait spot checks + full closure.
        int speciesCount = 0, classCount = 0;
        for (const TraitDefinition& t : st.traits()) {
            if (t.kind == "species") ++speciesCount;
            if (t.kind == "class") ++classCount;
            check(t.type == (t.kind == "species" ? 0 : 1), "trait type matches kind for " + t.name);
            check(t.checkId > 0 && t.maxLevel >= 1, "trait checkId>0 and maxLevel>=1 for " + t.name);
            check(t.maxLevel == static_cast<int>(t.thresholds.size()) &&
                      t.thresholds.size() == t.levels.size(),
                  "trait maxLevel/thresholds/levels lengths consistent for " + t.name);
            check(st.findTrait(t.checkId) == &t, "findTrait returns exact vector element for " + t.name);
            for (size_t i = 0; i < t.thresholds.size(); ++i) {
                check(t.thresholds[i] > 0, "threshold positive");
                check(t.thresholds[i] == t.levels[i].num, "threshold equals levels[i].num");
                check(t.levels[i].level == static_cast<int>(i + 1), "levels[i].level == i+1");
                if (i > 0) check(t.thresholds[i] >= t.thresholds[i - 1], "thresholds non-decreasing");
            }
        }
        check(speciesCount == 35, "species trait count == 35");
        check(classCount == 14, "class trait count == 14");

        const TraitDefinition* kd = st.findTrait(507);
        check(kd != nullptr, "findTrait(507) non-null");
        if (kd) {
            check(kd->name == "K/DA", "trait 507 name == K/DA");
            check(kd->kind == "species", "trait 507 kind == species");
            check(kd->type == 0, "trait 507 type == 0");
            check(kd->thresholds == std::vector<int32_t>({3, 5, 7, 10, 13, 15}),
                  "trait 507 thresholds == {3,5,7,10,13,15}");
            check(kd->levels.size() == 6, "trait 507 levels.size() == 6");
            check(kd->levels.size() > 3 && kd->levels[3].num == 10, "trait 507 levels[3].num == 10");
            check(kd->maxLevel == 6, "trait 507 maxLevel == 6");
        }
        const TraitDefinition* someClass = nullptr;
        for (const TraitDefinition& t : st.traits()) {
            if (t.kind == "class") { someClass = &t; break; }
        }
        check(someClass != nullptr && someClass->type == 1, "class kind trait has type == 1");
        check(st.findTrait(999999) == nullptr, "findTrait(999999) == nullptr");
        check(st.findTrait(0) == nullptr, "findTrait(0) == nullptr");

        int unitTraitRefs = 0;
        std::set<int32_t> unitTraitIds;
        bool anyUnitUses507 = false;
        for (const auto& u : cat.units()) {
            for (int32_t t : u.traits) {
                ++unitTraitRefs;
                unitTraitIds.insert(t);
                if (t == 507) anyUnitUses507 = true;
                check(st.findTrait(t) != nullptr, "unit trait checkId exists in StaticTables");
            }
            if (u.poolEligible) check(u.costTier > 0, "poolEligible unit costTier > 0");
        }
        check(anyUnitUses507, "at least one unit references trait 507 (needed by case m)");
        check(unitTraitIds.size() == 49, "distinct traits referenced by units == 49");

        // 3. Item spot checks + recipe / emblem closure.
        const ItemDefinition* bf = st.findItem(1001);
        check(bf != nullptr, "findItem(1001) non-null");
        if (bf) {
            check(bf->name == "暴风之剑", "item 1001 name == 暴风之剑");
            check(bf->rawType == "基础装备", "item 1001 rawType == 基础装备");
            check(bf->kind == "Basic", "item 1001 kind == Basic");
            check(bf->components.empty(), "item 1001 components empty");
            check(!bf->hasRecipe(), "item 1001 !hasRecipe()");
            check(!bf->recipePair().has_value(), "item 1001 recipePair() nullopt");
        }
        int recipeItems = 0, noRecipeItems = 0, emblemItems = 0;
        for (const ItemDefinition& it : st.items()) {
            check(it.id > 0, "item id > 0");
            check(it.id != 0, "no item has id 0");
            check(st.findItem(it.id) == &it, "findItem returns exact vector element");
            check(it.kind == StaticTables::itemKindFromRawType(it.rawType), "item kind mapping consistent");
            if (it.hasRecipe()) {
                ++recipeItems;
                check(it.components.size() == 2, "hasRecipe components.size() == 2");
                const auto rp = it.recipePair();
                check(rp.has_value() && (*rp)[0] == it.components[0] && (*rp)[1] == it.components[1],
                      "recipePair matches components");
                for (int32_t c : it.components) {
                    check(c > 0, "component id > 0");
                    check(c != 0, "component id never 0");
                    check(st.findItem(c) != nullptr, "component id exists in item table");
                }
            } else {
                ++noRecipeItems;
                check(it.components.empty(), "!hasRecipe components empty");
                check(!it.recipePair().has_value(), "!hasRecipe recipePair nullopt");
            }
            if (it.emblemTraitId.has_value()) {
                ++emblemItems;
                check(*it.emblemTraitId > 0, "emblemTraitId > 0");
                check(st.findTrait(*it.emblemTraitId) != nullptr, "emblemTraitId exists in trait table");
            }
        }
        check(recipeItems == 55, "hasRecipe item count == 55");
        check(noRecipeItems == 117, "!hasRecipe item count == 117");
        check(emblemItems == 21, "emblem item count == 21");
        check(st.findItem(0) == nullptr, "findItem(0) == nullptr");
        check(st.findItem(999999) == nullptr, "findItem(999999) == nullptr");

        check(StaticTables::itemKindFromRawType("基础装备") == "Basic", "rawType 基础装备 -> Basic");
        check(StaticTables::itemKindFromRawType("成型装备") == "Completed", "rawType 成型装备 -> Completed");
        check(StaticTables::itemKindFromRawType("光明武器") == "Radiant", "rawType 光明武器 -> Radiant");
        check(StaticTables::itemKindFromRawType("神器装备") == "Artifact", "rawType 神器装备 -> Artifact");
        check(StaticTables::itemKindFromRawType("转职纹章") == "Emblem", "rawType 转职纹章 -> Emblem");
        check(StaticTables::itemKindFromRawType("辅助装备") == "Support", "rawType 辅助装备 -> Support");
        check(StaticTables::itemKindFromRawType("特殊装备") == "Special", "rawType 特殊装备 -> Special");
        check(StaticTables::itemKindFromRawType("-1") == "Unknown", "rawType -1 -> Unknown");
        check(StaticTables::itemKindFromRawType("其它未知类型") == "Unknown", "unknown rawType -> Unknown");
        check(StaticTables::itemKindFromRawType("") == "Unknown", "empty rawType -> Unknown");
        check(StaticTables::traitKindFromType(0) == "species", "traitKindFromType(0) == species");
        check(StaticTables::traitKindFromType(1) == "class", "traitKindFromType(1) == class");
        check(StaticTables::traitKindFromType(2).empty(), "traitKindFromType(2) empty");
        check(StaticTables::traitKindFromType(-1).empty(), "traitKindFromType(-1) empty");

        // 4. Augment spot checks.
        const AugmentDefinition* aug1002 = st.findAugment(1002);
        check(aug1002 != nullptr, "findAugment(1002) non-null");
        if (aug1002) {
            check(!aug1002->name.empty(), "augment 1002 name non-empty");
            check(aug1002->level == 2, "augment 1002 level == 2");
            check(aug1002->isLegend == false, "augment 1002 isLegend == false");
        }
        std::map<int, int> levelDist;
        int legendCount = 0;
        for (const AugmentDefinition& a : st.augments()) {
            ++levelDist[a.level];
            if (a.isLegend) ++legendCount;
            check(a.id > 0 && !a.name.empty(), "augment id>0 and non-empty name");
            check(a.heroEnhancementType == 0, "augment heroEnhancementType == 0");
            check(st.findAugment(a.id) == &a, "findAugment returns exact vector element");
        }
        check(levelDist.size() == 3 && levelDist[1] == 97 && levelDist[2] == 146 && levelDist[3] == 121,
              "augment level distribution {1:97, 2:146, 3:121}");
        check(legendCount == 0, "isLegend true count == 0");
        check(st.findAugment(999999) == nullptr, "findAugment(999999) == nullptr");

        // clear() semantics
        StaticTables cleared = st;
        cleared.clear();
        check(!cleared.loaded() && cleared.traitCount() == 0 && cleared.itemCount() == 0 &&
                  cleared.augmentCount() == 0 && cleared.findItem(1001) == nullptr &&
                  cleared.findTrait(507) == nullptr && cleared.findAugment(1002) == nullptr,
              "clear() resets loaded state and tables");
        check(cleared.bindingFingerprint().empty() && cleared.identity().season.empty(),
              "clear() resets fingerprint and identity");
        std::string clearErr = "x";
        check(!cleared.validateAgainstCatalog(cat, &clearErr) && !clearErr.empty(), "cleared tables fail validateAgainstCatalog");

        // 5. Atomicity & identity binding negatives on temp copies.
        StaticTables good;
        check(good.loadFromDir(bundleDir.string(), &err), "good baseline load ok");
        const size_t oldTraitCount = good.traitCount();
        const size_t oldItemCount = good.itemCount();
        const std::string oldFp = good.bindingFingerprint();
        const TraitDefinition* oldKdPtr = good.findTrait(507);
        const ItemDefinition* oldBfPtr = good.findItem(1001);
        const std::string oldKdName = oldKdPtr ? oldKdPtr->name : "";

        // (a) single byte flip in traits.json without updating manifest
        {
            const fs::path dirA = tmpRoot / "case_a";
            check(copyStaticTo(bundleDir, dirA), "case_a copy ok");
            fs::path tf = dirA / "traits.json";
            std::string raw = readBytes(tf);
            check(!raw.empty(), "case_a traits.json non-empty");
            size_t pos = raw.find("\"count\": 49");
            if (pos == std::string::npos) pos = 10;
            raw[pos] = (raw[pos] == '0') ? '1' : '0';
            check(writeBytes(tf, raw), "case_a write tampered traits.json");
            err.clear();
            const bool ok = good.loadFromDir(dirA.string(), &err);
            check(!ok, "(a) tampered traits.json rejected");
            check(!err.empty() && good.lastError() == err, "(a) error message set on lastError and out param");
            check(good.loaded(), "(a) failed load keeps loaded() == true");
            check(good.traitCount() == oldTraitCount && good.itemCount() == oldItemCount,
                  "(a) failed load keeps old counts unchanged");
            check(good.findTrait(507) == oldKdPtr && good.findItem(1001) == oldBfPtr,
                  "(a) failed load keeps old element pointers valid");
            check(good.findTrait(507) != nullptr && good.findTrait(507)->name == oldKdName &&
                      good.findItem(1001) != nullptr && good.findItem(1001)->name == "暴风之剑",
                  "(a) old findItem(1001)/findTrait(507) content intact");
            check(good.bindingFingerprint() == oldFp, "(a) failed load keeps old fingerprint");
        }

        // (b) flip season in static_tables_manifest.json without recomputing fingerprint
        {
            const fs::path dirB = tmpRoot / "case_b";
            check(copyStaticTo(bundleDir, dirB), "case_b copy ok");
            fs::path mf = dirB / "static_tables_manifest.json";
            std::string raw = readBytes(mf);
            const size_t pos = raw.find("\"season\": \"S20\"");
            check(pos != std::string::npos, "case_b finds season text");
            raw[pos + 11] = 'X';
            check(writeBytes(mf, raw), "case_b write tampered manifest");
            err.clear();
            const bool ok = good.loadFromDir(dirB.string(), &err);
            check(!ok, "(b) tampered manifest season rejected");
            check(!err.empty(), "(b) error non-empty");
            check(good.loaded() && good.traitCount() == oldTraitCount && good.bindingFingerprint() == oldFp,
                  "(b) old tables intact after manifest tamper");

            // Also tamper rulesVersion only -> bindingFingerprint error names bindingFingerprint
            check(copyStaticTo(bundleDir, dirB), "case_b recopy ok");
            Value m2 = loadJsonObj(dirB / "static_tables_manifest.json");
            m2.set("rulesVersion", Value::str("tampered-rules-version"));
            saveJsonObj(dirB / "static_tables_manifest.json", m2);
            err.clear();
            check(!good.loadFromDir(dirB.string(), &err) && err.find("bindingFingerprint") != std::string::npos,
                  "(b2) tampered rulesVersion fails with bindingFingerprint in error: " + err);
        }

        // (c) expectedIdentity with wrong clientDataVersion against pristine dir
        {
            BundleIdentity wrongId = cat.identity();
            wrongId.clientDataVersion = "99.0.0";
            err.clear();
            const bool ok = good.loadFromDir(bundleDir.string(), &err, &wrongId);
            check(!ok, "(c) wrong expectedIdentity clientDataVersion rejected");
            check(err.find("clientDataVersion") != std::string::npos,
                  "(c) error contains clientDataVersion: " + err);
            check(good.loaded() && good.traitCount() == oldTraitCount, "(c) old tables preserved");

            // Wildcard empty fields in expectedIdentity match
            BundleIdentity wildcard;
            wildcard.mode = "19";
            check(good.loadFromDir(bundleDir.string(), &err, &wildcard),
                  "expectedIdentity partial wildcard fields succeed");
        }

        // (d) validateAgainstCatalog with unloaded IdCatalog
        {
            IdCatalog emptyCat;
            err.clear();
            check(!st.validateAgainstCatalog(emptyCat, &err), "(d) validateAgainstCatalog with empty IdCatalog false");
            check(!err.empty(), "(d) validateAgainstCatalog error non-empty");
            err.clear();
            check(st.validateAgainstCatalog(cat, &err), "(d2) st still validates against main cat: " + err);
        }

        // validateAgainstCatalog identity mismatch (load a valid IdCatalog with different clientDataVersion)
        {
            const fs::path catDir = tmpRoot / "alt_cat_bundle";
            std::error_code ec;
            fs::copy(bundleDir, catDir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
            check(!ec, "copy full main bundle for alt identity test");
            const std::vector<std::string> dataNames = {
                "layout_baseline.json", "odds.json", "pool.json", "ruleset.json", "units.json"};
            for (const std::string& name : dataNames) {
                Value doc = loadJsonObj(catDir / name);
                if (doc.contains("version")) doc.set("version", Value::str("99.0.1"));
                saveJsonObj(catDir / name, doc);
            }
            Value cm = loadJsonObj(catDir / "manifest.json");
            cm.set("clientDataVersion", Value::str("99.0.1"));
            Value files = Value::object();
            for (const auto& kv : cm["files"].members()) {
                const auto sha = sha256FileHex((catDir / kv.first).string());
                files.set(kv.first, Value::str(sha.value_or("")));
            }
            cm.set("files", files);
            std::string canonical;
            canonical += "season=" + cm["season"].asString() + "\n";
            canonical += "mode=" + cm["mode"].asString() + "\n";
            canonical += "clientDataVersion=" + cm["clientDataVersion"].asString() + "\n";
            canonical += "rulesVersion=" + cm["rulesVersion"].asString() + "\n";
            for (const auto& kv : cm["files"].members()) {
                canonical += kv.first + "=" + kv.second.asString() + "\n";
            }
            cm.set("bundleFingerprint", Value::str(sha256Hex(canonical)));
            saveJsonObj(catDir / "manifest.json", cm);
            IdCatalog altCat;
            check(altCat.loadBundleDir(catDir.string(), &err), "alt IdCatalog with clientDataVersion 99.0.1 loads: " + err);
            err.clear();
            check(!st.validateAgainstCatalog(altCat, &err) &&
                      err.find("clientDataVersion") != std::string::npos,
                  "validateAgainstCatalog detects clientDataVersion mismatch: " + err);
        }

        // 6. Schema / closure negatives after recomputing valid hashes.
        // (e) components containing 0 -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_e",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    auto& arr = items.members().at("items").items();
                    Value compArr = Value::array();
                    compArr.push(Value::num(1002));
                    compArr.push(Value::num(0));
                    for (Value& it : arr) {
                        if (it["id"].asInt() == 1001) {
                            it.set("components", compArr);
                            break;
                        }
                    }
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk, "(e) component 0 rejected after rehash");
            check(r.err.find("components") != std::string::npos, "(e) error mentions components: " + r.err);
        }

        // (f) component not in item table -> reject (cross-row recipe closure)
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_f",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    for (Value& it : items.members().at("items").items()) {
                        if (it["components"].isArray() && it["components"].items().size() == 2) {
                            Value compArr = it["components"];
                            compArr.items().at(0) = Value::num(999999);
                            it.set("components", compArr);
                            break;
                        }
                    }
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk, "(f) missing recipe component rejected after rehash");
            check(r.err.find("components") != std::string::npos || r.err.find("recipe") != std::string::npos,
                  "(f) error mentions components/recipe: " + r.err);
        }

        // (g) emblemTraitId not in trait table -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_g",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    for (Value& it : items.members().at("items").items()) {
                        if (it["emblemTraitId"].isNumber()) {
                            it.set("emblemTraitId", Value::num(999999));
                            break;
                        }
                    }
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk, "(g) unknown emblemTraitId rejected after rehash");
            check(r.err.find("emblemTraitId") != std::string::npos, "(g) error mentions emblemTraitId: " + r.err);
        }

        // (h) duplicate item id -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_h",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    auto& arr = items.members().at("items").items();
                    const Value first = arr.at(0);
                    arr.push_back(first);
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk, "(h) duplicate item id rejected after rehash");
            check(r.err.find("duplicate") != std::string::npos, "(h) error mentions duplicate: " + r.err);
        }

        // (i) kind inconsistent with rawType -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_i",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    for (Value& it : items.members().at("items").items()) {
                        if (it["id"].asInt() == 1001) {
                            it.set("kind", Value::str("Completed"));
                            break;
                        }
                    }
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk, "(i) mismatched item kind rejected after rehash");
            check(r.err.find("kind") != std::string::npos, "(i) error mentions kind: " + r.err);
        }

        // (j) components with length 1 -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_j",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    Value oneComp = Value::array();
                    oneComp.push(Value::num(1002));
                    for (Value& it : items.members().at("items").items()) {
                        if (it["id"].asInt() != 1001) {
                            it.set("components", oneComp);
                            break;
                        }
                    }
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk, "(j) single-component recipe rejected after rehash");
            check(r.err.find("components") != std::string::npos, "(j) error mentions components: " + r.err);
        }

        // (k) isLegend as JSON number 0 instead of bool -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_k",
                [](const fs::path& dir, Value&) {
                    Value aug = loadJsonObj(dir / "augments.json");
                    auto& arr = aug.members().at("augments").items();
                    if (!arr.empty()) arr.at(0).set("isLegend", Value::num(0));
                    saveJsonObj(dir / "augments.json", aug);
                });
            check(!r.loadOk, "(k) numeric isLegend rejected after rehash");
            check(r.err.find("isLegend") != std::string::npos, "(k) error mentions isLegend: " + r.err);
        }

        // (l) wrong counts.items -> reject
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_l",
                [](const fs::path&, Value& m) {
                    Value counts = m["counts"];
                    counts.set("items", Value::num(171));
                    m.set("counts", counts);
                });
            check(!r.loadOk, "(l) wrong counts.items rejected after rehash");
            check(r.err.find("count") != std::string::npos, "(l) error mentions count: " + r.err);
        }

        // (m) drop a unit-referenced trait + matching counts.traits=48 -> load succeeds, validateAgainstCatalog fails.
        // Note: checkId 507 is also referenced by an item emblemTraitId (41908), so dropping 507 itself is
        // already caught by loadFromDir's internal emblemTraitId closure (verified separately below).
        {
            std::set<int32_t> emblemRefTraits;
            for (const ItemDefinition& it : st.items()) {
                if (it.emblemTraitId.has_value()) emblemRefTraits.insert(*it.emblemTraitId);
            }
            std::set<int32_t> unitRefTraits;
            for (const auto& u : cat.units()) {
                for (int32_t t : u.traits) unitRefTraits.insert(t);
            }
            int32_t pickCid = 0;
            for (int32_t cid : unitRefTraits) {
                if (emblemRefTraits.find(cid) == emblemRefTraits.end()) { pickCid = cid; break; }
            }
            check(pickCid > 0, "case_m found a unit-referenced non-emblem trait checkId");
            check(unitRefTraits.count(507) == 1 && emblemRefTraits.count(507) == 1,
                  "case_m confirms 507 referenced by both units and emblemTraitId");

            const fs::path dirM507 = tmpRoot / "case_m_507_emblem";
            check(copyStaticTo(bundleDir, dirM507), "case_m_507 copy ok");
            Value t507Doc = loadJsonObj(dirM507 / "traits.json");
            auto& arr507 = t507Doc.members().at("traits").items();
            for (size_t i = 0; i < arr507.size(); ++i) {
                if (arr507[i]["checkId"].asInt() == 507) {
                    arr507.erase(arr507.begin() + static_cast<std::ptrdiff_t>(i));
                    break;
                }
            }
            saveJsonObj(dirM507 / "traits.json", t507Doc);
            Value m507 = loadJsonObj(dirM507 / "static_tables_manifest.json");
            Value c507 = m507["counts"];
            c507.set("traits", Value::num(48));
            m507.set("counts", c507);
            saveJsonObj(dirM507 / "static_tables_manifest.json", m507);
            check(recomputeStaticManifest(dirM507), "case_m_507 rehash ok");
            StaticTables st507;
            err.clear();
            check(!st507.loadFromDir(dirM507.string(), &err) &&
                      err.find("emblemTraitId") != std::string::npos,
                  "removing trait 507 also rejected by internal emblemTraitId closure: " + err);

            const fs::path dirM = tmpRoot / "case_m";
            check(copyStaticTo(bundleDir, dirM), "case_m copy ok");
            Value traitsDoc = loadJsonObj(dirM / "traits.json");
            auto& arr = traitsDoc.members().at("traits").items();
            size_t removeIdx = arr.size();
            for (size_t i = 0; i < arr.size(); ++i) {
                if (arr[i]["checkId"].asInt() == pickCid) { removeIdx = i; break; }
            }
            check(removeIdx < arr.size(), "case_m found target checkId in traits.json");
            if (removeIdx < arr.size()) arr.erase(arr.begin() + static_cast<std::ptrdiff_t>(removeIdx));
            check(saveJsonObj(dirM / "traits.json", traitsDoc), "case_m wrote modified traits.json");
            Value m = loadJsonObj(dirM / "static_tables_manifest.json");
            Value counts = m["counts"];
            counts.set("traits", Value::num(48));
            m.set("counts", counts);
            check(saveJsonObj(dirM / "static_tables_manifest.json", m), "case_m wrote manifest");
            check(recomputeStaticManifest(dirM), "case_m recomputeStaticManifest ok");

            StaticTables stM;
            err.clear();
            const bool loadOk = stM.loadFromDir(dirM.string(), &err);
            check(loadOk, "(m) self-consistent 48-trait table loads successfully: " + err);
            check(stM.loaded() && stM.traitCount() == 48 && stM.findTrait(pickCid) == nullptr,
                  "(m) loaded table has 48 traits and target trait removed");
            err.clear();
            const bool valid = stM.validateAgainstCatalog(cat, &err);
            check(!valid, "(m) validateAgainstCatalog fails when unit-referenced trait missing");
            check(err.find(std::to_string(pickCid)) != std::string::npos &&
                      (err.find("trait") != std::string::npos || err.find("checkId") != std::string::npos),
                  "(m) validateAgainstCatalog error names missing trait checkId: " + err);
        }

        // Additional schema negatives: top-level version mismatch, duplicate trait checkId, string emblemTraitId.
        {
            const auto r = runRehashedCase(tmpRoot, bundleDir, "case_top_version",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    items.set("version", Value::str("19.19.4"));
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r.loadOk && r.err.find("version") != std::string::npos,
                  "top-level version mismatch rejected with field name: " + r.err);

            const auto r2 = runRehashedCase(tmpRoot, bundleDir, "case_dup_trait",
                [](const fs::path& dir, Value& m) {
                    Value t = loadJsonObj(dir / "traits.json");
                    auto& arr = t.members().at("traits").items();
                    const Value first = arr.at(0);
                    arr.push_back(first);
                    saveJsonObj(dir / "traits.json", t);
                    Value counts = m["counts"];
                    counts.set("traits", Value::num(50));
                    m.set("counts", counts);
                });
            check(!r2.loadOk && r2.err.find("checkId") != std::string::npos &&
                      r2.err.find("duplicate") != std::string::npos,
                  "duplicate checkId rejected with checkId+duplicate in error: " + r2.err);

            const auto r3 = runRehashedCase(tmpRoot, bundleDir, "case_str_emblem",
                [](const fs::path& dir, Value&) {
                    Value items = loadJsonObj(dir / "items.json");
                    for (Value& it : items.members().at("items").items()) {
                        if (it["emblemTraitId"].isNull()) {
                            it.set("emblemTraitId", Value::str("508"));
                            break;
                        }
                    }
                    saveJsonObj(dir / "items.json", items);
                });
            check(!r3.loadOk && r3.err.find("emblemTraitId") != std::string::npos,
                  "string emblemTraitId rejected: " + r3.err);

            // Manifest extra unsafe file name rejected even if nonexistent.
            const fs::path dirUnsafe = tmpRoot / "case_unsafe_name";
            check(copyStaticTo(bundleDir, dirUnsafe), "case_unsafe_name copy ok");
            Value mu = loadJsonObj(dirUnsafe / "static_tables_manifest.json");
            Value files = mu["files"];
            files.set("../escape.json", Value::str(std::string(64, 'a')));
            mu.set("files", files);
            saveJsonObj(dirUnsafe / "static_tables_manifest.json", mu);
            StaticTables stU;
            check(!stU.loadFromDir(dirUnsafe.string(), &err), "unsafe file name in files rejected");
        }

        std::printf("=== static_tables_test summary ===\n");
        std::printf("total assertions: %d, failures: %d\n", g_checks, g_failures);
        std::printf("result: %s\n", g_failures == 0 ? "PASS" : "FAIL");
        return g_failures == 0 ? 0 : 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "unhandled exception in static_tables_test: %s\n", ex.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "unhandled unknown exception in static_tables_test\n");
        return 3;
    }
}
