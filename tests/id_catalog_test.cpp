#include "counter/id_catalog.h"

#include "common/json.h"
#include "common/sha256.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

using jcc::counter::BundleIdentity;
using jcc::counter::IdCatalog;
using jcc::crypto::sha256FileHex;
using jcc::crypto::sha256Hex;
using jcc::json::Value;
namespace cacheparse = jcc::counter::cacheparse;
namespace fs = std::filesystem;

int g_checks = 0;
int g_failures = 0;
int g_groupChecks[6] = {0, 0, 0, 0, 0, 0};
int g_curGroup = 0;

void check(bool ok, const std::string& msg) {
    ++g_checks;
    if (g_curGroup >= 0 && g_curGroup < 6) ++g_groupChecks[g_curGroup];
    if (!ok) {
        ++g_failures;
        std::printf("[FAIL] %s\n", msg.c_str());
    }
}

bool nearEq(double a, double b, double eps = 1e-9) { return std::fabs(a - b) <= eps; }

std::string readBytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeBytes(const fs::path& p, const std::string& data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

fs::path findRepoRoot() {
    const char* hardCoded = "D:/jcc";
    const fs::path fallback(hardCoded);
    std::error_code ec;
    if (fs::exists(fallback / "data/sets/S20/19.19.3/manifest.json", ec) &&
        fs::exists(fallback / "src/counter/id_catalog.h", ec)) {
        return fs::absolute(fallback);
    }
    fs::path cur = fs::current_path(ec);
    for (int depth = 0; depth < 8 && !cur.empty(); ++depth) {
        if (fs::exists(cur / "data/sets/S20/19.19.3/manifest.json", ec)) return cur;
        const fs::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    return fallback;
}

std::string lowerHexStr(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string canonicalManifestText(const Value& m) {
    std::string c;
    c += "season=" + m["season"].asString() + "\n";
    const Value& mv = m["mode"];
    c += "mode=" + (mv.isString() ? mv.asString() : mv.dump()) + "\n";
    c += "clientDataVersion=" + m["clientDataVersion"].asString() + "\n";
    c += "rulesVersion=" + m["rulesVersion"].asString() + "\n";
    const auto& members = m["files"].members(); // std::map -> byte-sorted keys
    for (const auto& kv : members) {
        c += kv.first + "=" + lowerHexStr(kv.second.asString()) + "\n";
    }
    return c;
}

bool recomputeManifest(const fs::path& dir) {
    const fs::path mp = dir / "manifest.json";
    std::string jerr;
    auto mOpt = Value::parseFile(mp.string(), &jerr);
    if (!mOpt.has_value() || !mOpt->isObject()) return false;
    Value m = *mOpt;
    Value files = Value::object();
    for (const auto& kv : m["files"].members()) {
        const auto sha = sha256FileHex((dir / kv.first).string());
        if (!sha.has_value()) return false;
        files.set(kv.first, Value::str(*sha));
    }
    m.set("files", files);
    const std::string fp = sha256Hex(canonicalManifestText(m));
    m.set("bundleFingerprint", Value::str(fp));
    return writeBytes(mp, m.dump(2));
}

bool copyBundleTo(const fs::path& srcDir, const fs::path& dstDir) {
    std::error_code ec;
    fs::remove_all(dstDir, ec);
    fs::create_directories(dstDir.parent_path(), ec);
    fs::copy(srcDir, dstDir,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    return !ec && fs::exists(dstDir / "manifest.json");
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

void writeJsonObj(const fs::path& p, const Value& v) { writeBytes(p, v.dump(2)); }

uint64_t localFnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

bool rowEquals(const std::optional<std::vector<double>>& got, std::initializer_list<double> exp) {
    if (!got.has_value() || got->size() != exp.size()) return false;
    size_t i = 0;
    for (double e : exp) {
        if (!nearEq((*got)[i], e)) return false;
        ++i;
    }
    return true;
}

void verifyTamperRejectedAndNonPolluting(
    const fs::path& tamperedDir,
    const std::string& label,
    const std::string& mustContainSubstr,
    const std::string& goodBundleDir,
    const std::string& expectedFp,
    int& scenariosPassed) {
    const int beforeFails = g_failures;
    std::string err1;
    IdCatalog fresh;
    const bool okFresh = fresh.loadBundleDir(tamperedDir.string(), &err1);
    check(!okFresh, label + ": fresh loadBundleDir must return false");
    check(!fresh.loaded(), label + ": fresh catalog must remain !loaded()");
    check(!err1.empty() && !fresh.lastError().empty(), label + ": error string non-empty and lastError() set");
    if (!mustContainSubstr.empty()) {
        check(err1.find(mustContainSubstr) != std::string::npos,
              label + ": error mentions '" + mustContainSubstr + "' (got: " + err1 + ")");
    }

    IdCatalog loadedGood;
    std::string goodErr;
    check(loadedGood.loadBundleDir(goodBundleDir, &goodErr), label + ": preload good catalog ok");
    const size_t oldUnitCount = loadedGood.units().size();
    std::string err2;
    const bool okOld = loadedGood.loadBundleDir(tamperedDir.string(), &err2);
    check(!okOld, label + ": loadBundleDir on already-loaded catalog must return false");
    check(loadedGood.loaded(), label + ": previously loaded flag preserved");
    check(loadedGood.season() == "S20" && loadedGood.setId() == "19" &&
              loadedGood.clientDataVersion() == "19.19.3" &&
              loadedGood.rulesVersion() == "s20-19.19.3-verified-20261224",
          label + ": previous identity unchanged");
    check(loadedGood.bundleFingerprint() == expectedFp && !expectedFp.empty(),
          label + ": previous bundleFingerprint unchanged");
    check(loadedGood.units().size() == oldUnitCount && loadedGood.units().size() == 487,
          label + ": previous units table unchanged");
    const auto* u = loadedGood.findUnit(11550);
    check(u != nullptr && u->poolKey == 11550 && loadedGood.poolInitialCopies(1).value_or(-1) == 30,
          label + ": previous unit/pool lookups intact");
    check(loadedGood.levelWeightsPercent(10).has_value() && loadedGood.findUnit(13567) != nullptr &&
              loadedGood.findUnit(13567)->costTier == 4,
          label + ": previous odds/units data usable");
    check(err2 == loadedGood.lastError() && !loadedGood.lastError().empty(),
          label + ": lastError reflects latest failure without wiping old tables");
    if (g_failures == beforeFails) ++scenariosPassed;
}

void expectSchemaRejected(const fs::path& dir, const std::string& label,
                          const std::string& mustContainAnyA, const std::string& mustContainAnyB,
                          int& scenariosPassed) {
    const int beforeFails = g_failures;
    std::string err;
    IdCatalog cat;
    const bool ok = cat.loadBundleDir(dir.string(), &err);
    check(!ok, label + ": schema-invalid bundle must be rejected after valid manifest hashes");
    check(!cat.loaded(), label + ": failed catalog stays !loaded()");
    check(!err.empty(), label + ": error non-empty");
    if (!mustContainAnyA.empty()) {
        const bool hitA = err.find(mustContainAnyA) != std::string::npos;
        const bool hitB = !mustContainAnyB.empty() && err.find(mustContainAnyB) != std::string::npos;
        check(hitA || hitB, label + ": error names offending field (got: " + err + ")");
    }
    if (g_failures == beforeFails) ++scenariosPassed;
}

} // namespace

int main() {
    const fs::path repoRoot = findRepoRoot();
    const fs::path bundleDir = repoRoot / "data/sets/S20/19.19.3";
    std::error_code ec;
    check(fs::exists(bundleDir / "manifest.json", ec), "real bundle manifest.json exists under repo root");

    #ifdef _WIN32
    const int pid = static_cast<int>(_getpid());
    #else
    const int pid = static_cast<int>(getpid());
    #endif
    const fs::path tmpRoot = repoRoot / "build/work_ruleset" / ("test_tmp_" + std::to_string(pid));
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot, ec);

    struct CleanupGuard {
        fs::path p;
        ~CleanupGuard() {
            std::error_code e;
            fs::remove_all(p, e);
        }
    } guard{tmpRoot};

    try {
        // =====================================================================
        // 1. SHA-256 known vectors & streaming/padding boundaries
        // =====================================================================
        g_curGroup = 0;
        check(sha256Hex(std::string_view("")) ==
                  "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
              "sha256 empty vector");
        check(sha256Hex(std::string_view("abc")) ==
                  "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "sha256 abc vector");
        check(sha256Hex(std::string_view("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
                  "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
              "sha256 56-byte FIPS vector");
        const std::string millionA(1000000, 'a');
        check(sha256Hex(millionA) ==
                  "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
              "sha256 1,000,000 'a' FIPS vector");
        {
            jcc::crypto::Sha256 h;
            for (size_t off = 0; off < millionA.size(); off += 997) {
                const size_t n = (millionA.size() - off < 997) ? (millionA.size() - off) : 997;
                h.update(millionA.data() + off, n);
            }
            check(jcc::crypto::Sha256::hexOfDigest(h.finish()) ==
                      "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
                  "sha256 chunked update matches one-shot");
        }
        for (size_t len : {size_t(0), size_t(1), size_t(55), size_t(56), size_t(57), size_t(63), size_t(64),
                           size_t(65), size_t(119), size_t(120), size_t(128)}) {
            const std::string buf(len, 'x');
            jcc::crypto::Sha256 h;
            for (char c : buf) h.update(&c, 1);
            check(jcc::crypto::Sha256::hexOfDigest(h.finish()) == sha256Hex(buf),
                  "sha256 byte-by-byte update matches one-shot at len=" + std::to_string(len));
        }

        // =====================================================================
        // 2. Real bundle loading & content
        // =====================================================================
        g_curGroup = 1;
        IdCatalog cat;
        std::string err;
        const bool loadOk = cat.loadBundleDir(bundleDir.string(), &err);
        check(loadOk, "loadBundleDir real bundle ok: " + err);
        check(err.empty() && cat.lastError().empty(), "error string cleared on successful load");
        check(cat.loaded(), "cat.loaded() true");
        check(cat.season() == "S20", "season S20");
        check(cat.setId() == "19", "setId 19");
        check(cat.clientDataVersion() == "19.19.3", "clientDataVersion 19.19.3");
        check(cat.rulesVersion() == "s20-19.19.3-verified-20261224", "rulesVersion matches generated value");
        check(cat.identity().mode == "19" && cat.identity().season == "S20", "identity fields populated");
        check(cat.bundleFingerprint().size() == 64, "bundleFingerprint 64 hex chars");
        {
            const Value manifest = loadJsonObj(bundleDir / "manifest.json");
            check(manifest.isObject() && manifest["bundleFingerprint"].asString() == cat.bundleFingerprint(),
                  "loader bundleFingerprint equals manifest bundleFingerprint");
        }
        check(cat.bundleIdHash() == localFnv1a64(cat.bundleFingerprint()) && cat.bundleIdHash() != 0,
              "bundleIdHash is FNV-1a 64 of fingerprint");
        check(cat.costTierCount() == 5, "costTierCount 5");
        check(cat.costTiers() == std::vector<int>({1, 2, 3, 4, 5}), "costTiers {1..5}");
        check(cat.shopSlots() == 5, "shopSlots 5");
        check(cat.maxStar() == 4, "maxStar 4");

        check(cat.poolInitialCopiesVerified(), "poolInitialCopiesVerified true");
        const int expectedInit[5] = {30, 25, 18, 10, 9};
        for (int t = 1; t <= 5; ++t) {
            check(cat.poolInitialCopies(t).has_value() &&
                      *cat.poolInitialCopies(t) == expectedInit[t - 1],
                  "poolInitialCopies tier " + std::to_string(t));
        }
        check(!cat.poolInitialCopies(6).has_value() && !cat.poolInitialCopies(0).has_value(),
              "poolInitialCopies unmapped tiers return nullopt");
        check(cat.poolInitialCopiesByKey(11550).value_or(-1) == 30 &&
                  cat.poolInitialCopiesByKey(12557).value_or(-1) == 25 &&
                  cat.poolInitialCopiesByKey(0).has_value() == false &&
                  cat.poolInitialCopiesByKey(99999999).has_value() == false,
              "poolInitialCopiesByKey verified mappings");

        check(rowEquals(cat.levelWeightsPercent(1), {100, 0, 0, 0, 0}), "L1 weights");
        check(rowEquals(cat.levelWeightsPercent(3), {75, 25, 0, 0, 0}), "L3 weights");
        check(rowEquals(cat.levelWeightsPercent(5), {45, 33, 20, 2, 0}), "L5 weights");
        check(rowEquals(cat.levelWeightsPercent(8), {15, 20, 32, 30, 3}), "L8 weights");
        check(rowEquals(cat.levelWeightsPercent(9), {10, 17, 25, 33, 15}), "L9 weights");
        check(rowEquals(cat.levelWeightsPercent(10), {5, 10, 20, 40, 25}), "L10 weights");
        for (int lv = 1; lv <= 10; ++lv) {
            const auto w = cat.levelWeightsPercent(lv);
            double sum = 0.0;
            if (w.has_value()) {
                for (double v : *w) sum += v;
            }
            check(w.has_value() && w->size() == 5 && nearEq(sum, 100.0),
                  "weights row sum=100 and length=5 for L" + std::to_string(lv));
        }
        check(!cat.levelWeightsPercent(11).has_value() && !cat.levelWeightsPercent(0).has_value(),
              "L11 and L0 odds not exposed (unverified)");
        check(cat.allLevelWeightsPercent().size() == 10, "allLevelWeightsPercent has exactly L1..L10");

        check(cat.poolCopiesConsumed(1).value_or(-1) == 1 &&
                  cat.poolCopiesConsumed(2).value_or(-1) == 3 &&
                  cat.poolCopiesConsumed(3).value_or(-1) == 9,
              "poolCopiesConsumed 1/3/9 for stars 1..3");
        check(!cat.poolCopiesConsumed(4).has_value(), "poolCopiesConsumed(4) nullopt fail-closed");
        check(!cat.poolCopiesConsumed(0).has_value() && !cat.poolCopiesConsumed(5).has_value(),
              "poolCopiesConsumed 0/5 nullopt");
        check(cat.poolCopiesConsumed(false, 3).value_or(-1) == 0 &&
                  cat.poolCopiesConsumed(false, 4).value_or(-1) == 0 &&
                  cat.poolCopiesConsumed(true, 3).value_or(-1) == 9 &&
                  !cat.poolCopiesConsumed(true, 4).has_value(),
              "poolCopiesConsumed(poolEligible, star) semantics");
        check(cat.mergeArity(1).value_or(0) == 3 && cat.mergeArity(2).value_or(0) == 3 &&
                  cat.mergeArity(3).value_or(0) == 3,
              "mergeArity 3 for verified star rules 1..3");
        check(!cat.mergeArity(4).has_value(), "mergeArity(4) nullopt when star4 rule unverified");
        const auto sr4 = cat.starRule(4);
        check(sr4.has_value() && !sr4->verified && !sr4->poolCopiesOut.has_value(),
              "starRule(4) present but unverified with null poolCopiesOut");

        for (int64_t id : {int64_t(11550), int64_t(21550), int64_t(31550), int64_t(41550)}) {
            const auto* u = cat.findUnit(id);
            check(u != nullptr && u->poolKey == 11550 && cat.poolKeyForDefinition(id).value_or(0) == 11550,
                  "伊莉丝 form 11550 family maps to poolKey 11550: " + std::to_string(id));
        }
        {
            const auto* yuumi = cat.findUnit(13567);
            check(yuumi != nullptr, "findUnit(13567) found");
            check(yuumi && yuumi->name == "\xE6\x82\xA0\xE7\xB1\xB3", "13567 name UTF-8 悠米");
            check(yuumi && yuumi->costTier == 4 && yuumi->shopPrice.has_value() && *yuumi->shopPrice == 4,
                  "13567 costTier/shopPrice 4 from chess.js price not ID digit");
            check(yuumi && yuumi->star == 1 && yuumi->poolKey == 13567, "13567 is 1-star root of suffix 3567");
        }
        {
            const auto* k2 = cat.findUnit(22557);
            check(k2 != nullptr && k2->star == 2 && k2->costTier == 2 && k2->poolKey == 12557,
                  "22557 star=2 costTier=2 poolKey=12557");
            check(cat.poolKeyForDefinition(22557).value_or(0) == 12557, "poolKeyForDefinition(22557)==12557");
            const auto* elise2 = cat.findUnit(11565);
            check(elise2 != nullptr && elise2->poolKey == 11565 && elise2->name == "伊莉丝",
                  "11565 different suffix group same name not merged into 11550");
        }
        {
            bool foundNonPool = false;
            bool allNonPoolZeroKey = true;
            bool allTraitsClean = true;
            bool sawSentinelUnit = false;
            bool sawShopPriceNull = false;
            for (const auto& u : cat.units()) {
                if (!u.poolEligible) {
                    foundNonPool = true;
                    if (u.poolKey != 0 || cat.poolKeyForDefinition(u.definitionId).has_value()) {
                        allNonPoolZeroKey = false;
                    }
                    if (!u.shopPrice.has_value()) sawShopPriceNull = true;
                }
                for (int32_t t : u.traits) {
                    if (t == 0 || t == -1) allTraitsClean = false;
                }
                if (!u.sentinelFlags.empty()) {
                    sawSentinelUnit = true;
                    for (int32_t t : u.traits) {
                        if (t == 0 || t == -1) allTraitsClean = false;
                    }
                }
            }
            check(foundNonPool && allNonPoolZeroKey, "non-pool units have poolKey==0 and poolKeyForDefinition nullopt");
            check(allTraitsClean, "no 0/-1 sentinels in any unit traits array");
            check(sawSentinelUnit, "sentinelFlags populated for audit");
            check(sawShopPriceNull, "price=0 rows have shopPrice null");
            const auto* golem = cat.findUnit(18101);
            check(golem && !golem->poolEligible && golem->poolKey == 0 &&
                      golem->traits.empty() && golem->sentinelFlags.size() == 1 &&
                      golem->sentinelFlags[0] == -1,
                  "summon 18101 sentinel -1 captured in sentinelFlags");
            check(cat.poolKeyForDefinition(999999999).has_value() == false && cat.findUnit(0) == nullptr,
                  "unknown definitionId lookups return null");
            check(cat.poolKeyForDefinition(13567).value_or(0) == 13567, "poolKeyForDefinition(13567)==13567");
        }
        check(cat.knownLivePoolKeysSubset().size() == 63 && cat.knownLivePoolKeysSubset().count(11550) == 1,
              "knownLivePoolKeysSubset 63 keys");
        check(cat.poolCountPrimaryPlane() == "CTAC_HeroKuNode.m_iCount", "poolCountPrimaryPlane");
        check(cat.eliminationReturnRule() == "unverified_interval_envelope", "eliminationReturnRule");
        check(cat.renormalizeEmptyCostBands() && !cat.renormalizeEmptyCostBandsVerified(),
              "renormalizeEmptyCostBands value/candidate flag");
        check(cat.shopReturnBeforeRefresh() && !cat.shopReturnBeforeRefreshVerified(),
              "shopReturnBeforeRefresh value/candidate flag");
        check(!cat.interestVerified() && cat.interestBands().empty() &&
                  cat.interestBandsCandidate() == std::vector<int>({10, 20, 30, 50}),
              "interest unverified: candidate display-only, verified bands empty");

        {
            IdCatalog copyCat(cat);
            cat.clear();
            check(!cat.loaded() && cat.units().empty(), "clear() resets original catalog");
            check(copyCat.loaded() && copyCat.findUnit(11550) != nullptr &&
                      copyCat.poolInitialCopies(1).value_or(0) == 30 && copyCat.units().size() == 487,
                  "deep copy snapshot survives original clear()");

            IdCatalog assigned;
            assigned = copyCat;
            const fs::path badCopyDir = tmpRoot / "assign_indep";
            check(copyBundleTo(bundleDir, badCopyDir), "copy bundle for deep-copy assignment independence");
            Value mBad = loadJsonObj(badCopyDir / "manifest.json");
            mBad.set("season", Value::str("S21"));
            writeJsonObj(badCopyDir / "manifest.json", mBad);
            std::string aerr;
            check(!assigned.loadBundleDir(badCopyDir.string(), &aerr) && assigned.loaded() &&
                      assigned.findUnit(11550) != nullptr && copyCat.loaded() && copyCat.lastError().empty(),
                  "assignment deep-copies Impl (error state & failed load do not leak across copies)");

            IdCatalog srcMove;
            check(srcMove.loadBundleDir(bundleDir.string()), "move source load ok");
            IdCatalog dstMove(std::move(srcMove));
            check(dstMove.loaded() && dstMove.findUnit(13567) != nullptr, "move construction preserves data");
            srcMove.clear();
            check(!srcMove.loaded() && srcMove.units().empty(), "moved-from catalog clear() safe");
            std::string mvErr;
            check(!srcMove.loadBundleDir((tmpRoot / "nonexistent_bundle_dir").string(), &mvErr) &&
                      !srcMove.loaded() && !mvErr.empty(),
                  "moved-from then cleared catalog handles failed load safely");
            check(srcMove.loadBundleDir(bundleDir.string(), &mvErr) && srcMove.loaded(),
                  "reload after clear works");
        }

        // Reload cat so subsequent sections use a fresh live instance (copy test above called cat.clear()).
        check(cat.loadBundleDir(bundleDir.string(), &err) && cat.loaded(),
              "reload cat after clear/copy semantics tests");

        // =====================================================================
        // 3. U19 manifest binding, single-byte/field tamper, expected identity
        // =====================================================================
        g_curGroup = 2;
        int u19Passed = 0;
        const std::string goodFp = cat.bundleFingerprint();
        const std::string bundleDirStr = bundleDir.string();

        auto runManifestCase = [&](const std::string& caseName, const std::string& subdir,
                                   const std::function<void(fs::path)>& mut, const std::string& mustContain) {
            const fs::path d = tmpRoot / subdir;
            check(copyBundleTo(bundleDir, d), caseName + ": temp copy ok");
            mut(d);
            verifyTamperRejectedAndNonPolluting(d, caseName, mustContain, bundleDirStr, goodFp, u19Passed);
        };

        runManifestCase("U19a manifest season edit", "u19_season",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            m.set("season", Value::str("S21"));
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "bundleFingerprint");

        runManifestCase("U19b manifest mode edit", "u19_mode",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            m.set("mode", Value::str("20"));
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "mode");

        runManifestCase("U19c manifest clientDataVersion edit", "u19_cdv",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            m.set("clientDataVersion", Value::str("19.19.4"));
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "clientDataVersion");

        runManifestCase("U19d manifest rulesVersion edit", "u19_rv",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            m.set("rulesVersion", Value::str("s20-19.19.3-verified-2026122X"));
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "rulesVersion");

        runManifestCase("U19e files[units.json] hash edit", "u19_filehash",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            Value files = m["files"];
                            std::string h = files["units.json"].asString();
                            h[0] = (h[0] == 'a') ? 'b' : 'a';
                            files.set("units.json", Value::str(h));
                            m.set("files", files);
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "units.json");

        runManifestCase("U19f bundleFingerprint char edit", "u19_fp",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            std::string fp = m["bundleFingerprint"].asString();
                            fp[0] = (fp[0] == 'a') ? 'b' : 'a';
                            m.set("bundleFingerprint", Value::str(fp));
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "bundleFingerprint");

        // Raw single-byte edits (no JSON reserialization at all)
        runManifestCase("U19 raw single-byte edit in season S20", "u19_raw_season",
                        [](const fs::path& d) {
                            const fs::path mp = d / "manifest.json";
                            std::string raw = readBytes(mp);
                            const size_t pos = raw.find("\"season\"");
                            check(pos != std::string::npos, "raw find season key");
                            const size_t s20 = raw.find("S20", pos);
                            check(s20 != std::string::npos, "raw find S20 value");
                            raw[s20 + 2] = '1';
                            writeBytes(mp, raw);
                        },
                        "bundleFingerprint");

        runManifestCase("U19 raw single-byte edit in files sha256 hex", "u19_raw_sha",
                        [](const fs::path& d) {
                            const fs::path mp = d / "manifest.json";
                            std::string raw = readBytes(mp);
                            Value m = loadJsonObj(d / "manifest.json");
                            const std::string origHex = m["files"]["odds.json"].asString();
                            const size_t p = raw.find(origHex);
                            check(p != std::string::npos, "raw find odds.json hex digest");
                            const char origC = raw[p];
                            raw[p] = (origC == 'a') ? 'b' : 'a';
                            writeBytes(mp, raw);
                        },
                        "sha256");

        runManifestCase("U19 data file byte append without manifest update", "u19_units_byte",
                        [](const fs::path& d) {
                            const fs::path up = d / "units.json";
                            std::string raw = readBytes(up);
                            raw.push_back(' ');
                            writeBytes(up, raw);
                        },
                        "units.json");

        runManifestCase("U19 pool.json digit edit without manifest update", "u19_pool_byte",
                        [](const fs::path& d) {
                            const fs::path pp = d / "pool.json";
                            std::string raw = readBytes(pp);
                            const std::string needle = "\"initialCopies\": 30";
                            const size_t p = raw.find(needle);
                            check(p != std::string::npos, "find initialCopies 30 in pool.json");
                            const std::string prefix = "\"initialCopies\": ";
                            raw[p + prefix.size() + 1] = '1'; // 30 -> 31 (one digit byte edit)
                            writeBytes(pp, raw);
                        },
                        "pool.json");

        runManifestCase("U19 data file embedded season mismatch even after valid manifest rehash",
                        "u19_cross_season",
                        [](const fs::path& d) {
                            Value up = loadJsonObj(d / "pool.json");
                            up.set("season", Value::str("S21"));
                            writeJsonObj(d / "pool.json", up);
                            Value m = loadJsonObj(d / "manifest.json");
                            Value files = m["files"];
                            files.set("pool.json", Value::str(*sha256FileHex((d / "pool.json").string())));
                            m.set("files", files);
                            m.set("bundleFingerprint", Value::str(sha256Hex(canonicalManifestText(m))));
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "season");

        // expected identity checks
        {
            const int before = g_failures;
            IdCatalog c1;
            BundleIdentity exp = cat.identity();
            exp.season = "S99";
            std::string e;
            check(!c1.loadBundleDir(bundleDirStr, &e, &exp) && !c1.loaded() &&
                      e.find("season") != std::string::npos,
                  "expected.season mismatch rejected with field name");

            IdCatalog c2;
            exp = cat.identity();
            exp.mode = "20";
            check(!c2.loadBundleDir(bundleDirStr, &e, &exp) && e.find("mode") != std::string::npos,
                  "expected.mode mismatch rejected with field name");

            IdCatalog c3;
            exp = cat.identity();
            exp.clientDataVersion = "19.19.4";
            check(!c3.loadBundleDir(bundleDirStr, &e, &exp) &&
                      e.find("clientDataVersion") != std::string::npos,
                  "expected.clientDataVersion mismatch rejected");

            IdCatalog c4;
            exp = cat.identity();
            exp.rulesVersion = "other-rules";
            check(!c4.loadBundleDir(bundleDirStr, &e, &exp) && e.find("rulesVersion") != std::string::npos,
                  "expected.rulesVersion mismatch rejected");

            IdCatalog c5;
            exp = cat.identity();
            check(c5.loadBundleDir(bundleDirStr, &e, &exp) && c5.loaded() && e.empty(),
                  "expected full match accepted");
            IdCatalog c6;
            BundleIdentity partial;
            partial.season = "S20";
            partial.mode = "19";
            check(c6.loadBundleDir(bundleDirStr, &e, &partial) && c6.loaded(),
                  "expected partial (non-empty fields) match accepted");
            if (g_failures == before) u19Passed += 6;
        }

        // Path traversal & missing required file entries in manifest
        runManifestCase("manifest files missing ruleset.json key (no rehash)", "manifest_missing_key",
                        [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            Value files = m["files"];
                            files.members().erase("ruleset.json");
                            m.set("files", files);
                            writeJsonObj(d / "manifest.json", m);
                        },
                        "ruleset.json");

        // =====================================================================
        // 4. Schema-layer rejection after valid manifest SHA-256 + fingerprint
        // =====================================================================
        g_curGroup = 3;
        int u21Passed = 0;
        int otherSchemaPassed = 0;

        auto runRehashedCase = [&](const std::string& label, const std::string& subdir,
                                   const std::function<void(fs::path)>& mut,
                                   const std::string& fieldA, const std::string& fieldB,
                                   int& counter) {
            const fs::path d = tmpRoot / subdir;
            check(copyBundleTo(bundleDir, d), label + ": copy ok");
            mut(d);
            check(recomputeManifest(d), label + ": recomputeManifest ok");
            expectSchemaRejected(d, label, fieldA, fieldB, counter);
        };

        {
            const fs::path d = tmpRoot / "rehash_positive_control";
            check(copyBundleTo(bundleDir, d) && recomputeManifest(d), "positive control rehash ok");
            const Value mRe = loadJsonObj(d / "manifest.json");
            check(mRe["bundleFingerprint"].asString() == cat.bundleFingerprint(),
                  "C++ canonicalManifestText fingerprint matches Python bundleFingerprint byte-for-byte");
            IdCatalog cPos;
            std::string ePos;
            check(cPos.loadBundleDir(d.string(), &ePos) && cPos.loaded(),
                  "unmodified bundle with recomputed manifest loads cleanly");
        }

        runRehashedCase("U21 duplicate poolKey with conflicting initialCopies",
                        "u21_conflict_init", [](const fs::path& d) {
                            Value p = loadJsonObj(d / "pool.json");
                            Value entries = p["entries"];
                            Value dup = entries.items().at(0);
                            const int64_t oldInit = dup["initialCopies"].asInt64();
                            dup.set("initialCopies", Value::num(oldInit + 5));
                            entries.push(dup);
                            p.set("entries", entries);
                            writeJsonObj(d / "pool.json", p);
                        }, "poolKey", "initialCopies", u21Passed);

        runRehashedCase("U21 duplicate poolKey identical initialCopies also rejected",
                        "u21_dup_same_init", [](const fs::path& d) {
                            Value p = loadJsonObj(d / "pool.json");
                            Value entries = p["entries"];
                            entries.push(entries.items().at(0));
                            p.set("entries", entries);
                            writeJsonObj(d / "pool.json", p);
                        }, "poolKey", "duplicate", u21Passed);

        runRehashedCase("U21 entry initialCopies contradicts poolInitCountByCost",
                        "u21_vs_cost_init", [](const fs::path& d) {
                            Value p = loadJsonObj(d / "pool.json");
                            Value entries = p["entries"];
                            entries.items().at(0).set("initialCopies", Value::num(31));
                            p.set("entries", entries);
                            writeJsonObj(d / "pool.json", p);
                        }, "initialCopies", "poolKey", u21Passed);

        runRehashedCase("U21 entry costTier conflicts with units poolKey costTier",
                        "u21_entry_cost_mismatch", [](const fs::path& d) {
                            Value p = loadJsonObj(d / "pool.json");
                            Value entries = p["entries"];
                            for (auto& ev : entries.items()) {
                                if (ev["poolKey"].asInt() == 11550) {
                                    ev.set("costTier", Value::num(3));
                                }
                            }
                            p.set("entries", entries);
                            writeJsonObj(d / "pool.json", p);
                        }, "costTier", "", u21Passed);

        runRehashedCase("U21 duplicate definitionId rows rejected",
                        "schema_dup_defid", [](const fs::path& d) {
                            Value u = loadJsonObj(d / "units.json");
                            Value arr = u["units"];
                            arr.items().at(1).set("definitionId", arr.items().at(0)["definitionId"]);
                            u.set("units", arr);
                            writeJsonObj(d / "units.json", u);
                        }, "definitionId", "", u21Passed);

        runRehashedCase("U21 definitionId == 0 rejected",
                        "schema_defid_zero", [](const fs::path& d) {
                            Value u = loadJsonObj(d / "units.json");
                            Value arr = u["units"];
                            arr.items().at(0).set("definitionId", Value::num(0));
                            u.set("units", arr);
                            writeJsonObj(d / "units.json", u);
                        }, "definitionId", "", u21Passed);

        runRehashedCase("U21 empty units table rejected",
                        "schema_empty_units", [](const fs::path& d) {
                            Value u = loadJsonObj(d / "units.json");
                            u.set("units", Value::array());
                            writeJsonObj(d / "units.json", u);
                        }, "units", "", u21Passed);

        runRehashedCase("U21 same poolKey different costTier across unit rows rejected",
                        "schema_pool_cost_conflict", [](const fs::path& d) {
                            Value u = loadJsonObj(d / "units.json");
                            Value arr = u["units"];
                            arr.items().at(1).set("costTier", Value::num(3)); // 21550 normally costTier 1
                            u.set("units", arr);
                            writeJsonObj(d / "units.json", u);
                        }, "costTier", "poolKey", u21Passed);

        runRehashedCase("U21 poolEligible true with poolKey==0 rejected",
                        "schema_elig_zero_key", [](const fs::path& d) {
                            Value u = loadJsonObj(d / "units.json");
                            Value arr = u["units"];
                            arr.items().at(0).set("poolKey", Value::num(0));
                            u.set("units", arr);
                            writeJsonObj(d / "units.json", u);
                        }, "poolKey", "poolEligible", u21Passed);

        runRehashedCase("U21 odds row sum 90 rejected",
                        "u21_odds_sum90", [](const fs::path& d) {
                            Value o = loadJsonObj(d / "odds.json");
                            Value lw = o["levelWeightsPercent"];
                            Value row = lw["5"];
                            row.items().at(0) = Value::num(35); // 45 -> 35 makes sum 90
                            lw.set("5", row);
                            o.set("levelWeightsPercent", lw);
                            writeJsonObj(d / "odds.json", o);
                        }, "odds.json", "levelWeightsPercent", u21Passed);

        runRehashedCase("U21 odds negative weight rejected even when sum=100",
                        "u21_odds_negative", [](const fs::path& d) {
                            Value o = loadJsonObj(d / "odds.json");
                            Value lw = o["levelWeightsPercent"];
                            Value row = Value::array();
                            row.push(Value::num(-5));
                            row.push(Value::num(50));
                            row.push(Value::num(55));
                            row.push(Value::num(0));
                            row.push(Value::num(0));
                            lw.set("5", row);
                            o.set("levelWeightsPercent", lw);
                            writeJsonObj(d / "odds.json", o);
                        }, "odds.json", "", u21Passed);

        runRehashedCase("manifest missing required files.ruleset.json key even after fingerprint rehash",
                        "schema_missing_ruleset_key", [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            Value files = m["files"];
                            files.members().erase("ruleset.json");
                            m.set("files", files);
                            writeJsonObj(d / "manifest.json", m);
                            check(recomputeManifest(d), "rehash after deleting ruleset.json key");
                        }, "ruleset.json", "files", u21Passed);

        runRehashedCase("ruleset.json costTiers mismatch rejected",
                        "schema_ruleset_tiers", [](const fs::path& d) {
                            Value r = loadJsonObj(d / "ruleset.json");
                            Value ct = Value::array();
                            for (int i = 1; i <= 4; ++i) ct.push(Value::num(i));
                            r.set("costTiers", ct);
                            writeJsonObj(d / "ruleset.json", r);
                        }, "costTiers", "", otherSchemaPassed);

        runRehashedCase("ruleset.json shopSlots out of range rejected",
                        "schema_shop_slots", [](const fs::path& d) {
                            Value r = loadJsonObj(d / "ruleset.json");
                            r.set("shopSlots", Value::num(99));
                            writeJsonObj(d / "ruleset.json", r);
                        }, "shopSlots", "", otherSchemaPassed);

        runRehashedCase("manifest season changed and rehashed but data files disagree",
                        "schema_manifest_only_season", [](const fs::path& d) {
                            Value m = loadJsonObj(d / "manifest.json");
                            m.set("season", Value::str("S21"));
                            writeJsonObj(d / "manifest.json", m);
                        }, "season", "", otherSchemaPassed);

        // Path traversal in files key rejected before any file read outside dir
        {
            const fs::path d = tmpRoot / "path_traversal";
            check(copyBundleTo(bundleDir, d), "traversal copy ok");
            Value m = loadJsonObj(d / "manifest.json");
            Value files = m["files"];
            const Value unitsHash = files["units.json"];
            files.members().erase("units.json");
            files.set("../units.json", unitsHash);
            m.set("files", files);
            writeJsonObj(d / "manifest.json", m);
            std::string e;
            IdCatalog c;
            check(!c.loadBundleDir(d.string(), &e) && !e.empty(), "path traversal key in manifest files rejected");
        }

        // =====================================================================
        // 5. cacheparse U42 micro fixtures
        // =====================================================================
        g_curGroup = 4;
        const int u42BeforeChecks = g_checks;

        {
            auto o1 = Value::parse(R"({"k":"x","d":"{\"data\":{\"a\":1}}","t":123})");
            check(o1.has_value(), "outer1 parses");
            auto u1 = cacheparse::unwrapDataField(*o1);
            check(u1.has_value() && u1->isObject() && (*u1)["data"]["a"].isNumber() &&
                      (*u1)["data"]["a"].asInt() == 1,
                  "unwrapDataField string-encoded JSON d");

            auto o2 = Value::parse(R"({"k":"x","d":{"data":{"a":1}},"t":123})");
            auto u2 = cacheparse::unwrapDataField(*o2);
            check(u2.has_value() && (*u2)["data"]["a"].asInt() == 1,
                  "unwrapDataField already-parsed object d");

            auto oArr = Value::parse(R"({"d":"[10,20]"})");
            auto uArr = cacheparse::unwrapDataField(*oArr);
            check(uArr.has_value() && uArr->isArray() && uArr->items().size() == 2 &&
                      (*uArr)[0].asInt() == 10,
                  "unwrapDataField array string d");

            auto oArr2 = Value::parse(R"({"d":[10,20]})");
            auto uArr2 = cacheparse::unwrapDataField(*oArr2);
            check(uArr2.has_value() && uArr2->isArray() && uArr2->items().size() == 2,
                  "unwrapDataField array object d");

            auto oNum = Value::parse(R"({"d":123})");
            check(!cacheparse::unwrapDataField(*oNum).has_value(), "unwrapDataField numeric d -> nullopt");

            auto oBool = Value::parse(R"({"d":true})");
            check(!cacheparse::unwrapDataField(*oBool).has_value(), "unwrapDataField bool d -> nullopt");

            auto oBadStr = Value::parse(R"({"d":"{not-json"})");
            check(!cacheparse::unwrapDataField(*oBadStr).has_value(), "unwrapDataField bad JSON string -> nullopt");

            auto oNullStr = Value::parse(R"({"d":"null"})");
            check(!cacheparse::unwrapDataField(*oNullStr).has_value(), "unwrapDataField string 'null' -> nullopt");

            auto oMissing = Value::parse(R"({"k":"x"})");
            check(!cacheparse::unwrapDataField(*oMissing).has_value(), "unwrapDataField missing d -> nullopt");

            Value nonObj = Value::num(1);
            check(!cacheparse::unwrapDataField(nonObj).has_value(), "unwrapDataField non-object outer -> nullopt");
        }

        {
            std::vector<int32_t> s;
            const auto t1 = cacheparse::parsePipeIds("509|511", &s);
            check(t1 == std::vector<int32_t>({509, 511}) && s.empty(), "parsePipeIds 509|511");

            s.clear();
            const auto t2 = cacheparse::parsePipeIds("0", &s);
            check(t2.empty() && s == std::vector<int32_t>({0}), "parsePipeIds '0' -> traits empty sentinel {0}");

            s.clear();
            const auto t3 = cacheparse::parsePipeIds("513|0| -1 |513", &s);
            check(t3 == std::vector<int32_t>({513}) && s == std::vector<int32_t>({0, -1}),
                  "parsePipeIds dedup order & sentinel capture");

            s = {0};
            const auto t4 = cacheparse::parsePipeIds(" 509 || 511 |509|abc|0|-1|-1", &s);
            check(t4 == std::vector<int32_t>({509, 511}) && s == std::vector<int32_t>({0, -1}),
                  "parsePipeIds trim/empty/dedup with pre-seeded sentinels");

            check(cacheparse::parsePipeIds("", &s).empty(), "parsePipeIds empty string");
            check(cacheparse::parsePipeIds("0|0|-1", nullptr).empty(), "parsePipeIds null sentinel out safe");
            const auto t5 = cacheparse::parsePipeIds("99999999999999999999|509", nullptr);
            check(t5 == std::vector<int32_t>({509}), "parsePipeIds overflow token ignored");
        }

        {
            check(!cacheparse::parseOptionalId("0").has_value(), "parseOptionalId 0 nullopt");
            check(!cacheparse::parseOptionalId("").has_value(), "parseOptionalId empty nullopt");
            check(!cacheparse::parseOptionalId("-1").has_value(), "parseOptionalId -1 nullopt");
            check(!cacheparse::parseOptionalId("-2").has_value(), "parseOptionalId -2 nullopt");
            check(!cacheparse::parseOptionalId("abc").has_value() &&
                      !cacheparse::parseOptionalId("12x").has_value() &&
                      !cacheparse::parseOptionalId("0x10").has_value(),
                  "parseOptionalId non-decimal strings nullopt");
            check(!cacheparse::parseOptionalId("9223372036854775808").has_value(),
                  "parseOptionalId int64 overflow nullopt");
            check(cacheparse::parseOptionalId("1001").value_or(0) == 1001, "parseOptionalId 1001");
            check(cacheparse::parseOptionalId(" 42 ").value_or(0) == 42, "parseOptionalId trimmed 42");
        }

        {
            // U42 is_legend number vs string schema discrimination
            Value num0 = Value::num(0);
            Value num1 = Value::num(1);
            Value str0 = Value::str("0");
            check(num0.isNumber() && num0.asInt() == 0 && !num0.isString(), "Value::num(0) isNumber");
            check(num1.isNumber() && num1.asInt() == 1, "Value::num(1) isNumber");
            check(str0.isString() && !str0.isNumber() && str0.asString() == "0",
                  "Value::str('0') isString and NOT isNumber");
            const auto jNum = Value::parse(R"({"is_legend":0})");
            const auto jStr = Value::parse(R"({"is_legend":"0"})");
            check(jNum.has_value() && (*jNum)["is_legend"].isNumber() && (*jNum)["is_legend"].asInt() == 0 &&
                      jStr.has_value() && !(*jStr)["is_legend"].isNumber() &&
                      (*jStr)["is_legend"].isString(),
                  "is_legend numeric 0 vs string '0' distinguishable via isNumber()");
        }

        g_curGroup = 5;
        std::printf("=== id_catalog_test summary ===\n");
        std::printf("total assertions: %d, failures: %d\n", g_checks, g_failures);
        std::printf("U19 tamper/binding scenarios passed: %d\n", u19Passed);
        std::printf("U21 poolKey/schema scenarios passed: %d (plus %d other schema negatives)\n",
                    u21Passed, otherSchemaPassed);
        std::printf("U42 cacheparse assertions: %d\n", g_checks - u42BeforeChecks);
        std::printf("group assertion counts [sha, real, u19, schema/u21, u42, end]: %d %d %d %d %d %d\n",
                    g_groupChecks[0], g_groupChecks[1], g_groupChecks[2], g_groupChecks[3],
                    g_groupChecks[4], g_groupChecks[5]);
        std::printf("result: %s\n", g_failures == 0 ? "PASS" : "FAIL");
        return g_failures == 0 ? 0 : 1;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "unhandled exception in id_catalog_test: %s\n", ex.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "unhandled unknown exception in id_catalog_test\n");
        return 3;
    }
}
