// Static ruleset bundle + DefinitionId -> PoolKey catalog (pure C++/STL, ADR-016, docs/04 section 3).
// Layering:
//   DefinitionId = runtime UnitTemplateId (_iHeroConfID, e.g. 11550 / 21550 / specific form row)
//   PoolKey      = canonical shared-pool form key (the 1-star pool-form key, >0; 0 = non-pool/unmapped)
// Distinct forms (different 1-star group roots, even with the same display name) NEVER share PoolKey
// unless explicitly mapped. Pool membership for a specific match is additionally gated by live
// CTAC_HeroPool.m_stHeroKuGroup keys (m_mapQualityHeroKu inner keys == m_iHeroConfID).
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/json.h"

namespace jcc::counter {

struct UnitDefinition {
    int32_t definitionId = 0;
    int32_t poolKey = 0;        // canonical 1-star form root key; 0 for non-pool (heroType!=0) or unmapped
    int star = 1;
    int costTier = 0;           // cost band from price / verified live quality (NOT inferred from ID digits)
    std::optional<int> shopPrice; // reference price from chess.js price (live slot _iCostMoney overrides)
    std::optional<int> sellGold;  // sellPrice (never used as pool copies)
    bool poolEligible = false;    // static candidate: heroType==0 && costTier in costTiers && poolKey>0
    std::string name;           // UTF-8
    int heroType = 0;
    std::vector<int32_t> traits;        // species + class pipe IDs with sentinels removed
    std::vector<int32_t> sentinelFlags; // filtered sentinel values seen (e.g. 0, -1)
    std::string picture;
    bool inKnownLivePoolKeySubset = false; // this row's poolKey appears in captured live pool node key subset
};

struct StarRule {
    int star = 1;
    int mergeArity = 3;                    // units of same star needed to merge into next star
    std::optional<int64_t> poolCopiesOut;  // shared-pool copies consumed by one unit at this star
    bool verified = false;
};

struct BundleIdentity {
    std::string season;            // e.g. "S20"
    std::string mode;              // setId / mode string e.g. "19"
    std::string clientDataVersion; // e.g. "19.19.3"
    std::string rulesVersion;      // bundle rules version string
};

class IdCatalog {
public:
    IdCatalog();
    ~IdCatalog();
    IdCatalog(const IdCatalog&);
    IdCatalog& operator=(const IdCatalog&);
    IdCatalog(IdCatalog&&) noexcept;
    IdCatalog& operator=(IdCatalog&&) noexcept;

    // Atomically loads manifest.json + data files and verifies:
    //  - manifest bundleFingerprint over canonical identity + file SHA-256 list (rejects single-byte edits
    //    to season/mode/clientDataVersion/rulesVersion/fileSha256 in manifest);
    //  - every listed file's SHA-256 matches manifest;
    //  - each data file's embedded season/setId(or mode)/version fields match manifest identity;
    //  - schema invariants (ids>0, poolKey>=0, poolKeys consistent costTier/initialCopies across rows sharing
    //    a PoolKey — conflicting initialCopies for same PoolKey rejected, no duplicate definitionId, valid odds sums);
    //  - when expected != nullptr, identity fields must equal expected values.
    // On ANY failure returns false, sets error naming the mismatched field, and leaves previous catalog unchanged.
    bool loadBundleDir(const std::string& dir, std::string* error = nullptr, const BundleIdentity* expected = nullptr);
    bool loaded() const;
    const std::string& lastError() const;
    void clear();

    const UnitDefinition* findUnit(int64_t definitionId) const;
    std::optional<int32_t> poolKeyForDefinition(int64_t definitionId) const;
    const std::vector<UnitDefinition>& units() const;

    std::optional<int64_t> poolInitialCopies(int costTier) const;
    std::optional<int64_t> poolInitialCopiesByKey(int64_t poolKey) const;
    bool poolInitialCopiesVerified() const;

    std::optional<std::vector<double>> levelWeightsPercent(int level) const; // verified rows only, exact level
    std::map<int, std::vector<double>> allLevelWeightsPercent() const;

    std::optional<StarRule> starRule(int star) const;
    std::optional<int64_t> poolCopiesConsumed(int star) const; // only verified + poolCopiesOut present
    std::optional<int64_t> poolCopiesConsumed(bool poolEligible, int star) const; // 0 when !poolEligible
    std::optional<int> mergeArity(int star) const; // only verified star rules

    const std::vector<int>& costTiers() const;
    int costTierCount() const;
    int shopSlots() const;
    int maxStar() const;
    bool renormalizeEmptyCostBands() const;
    bool renormalizeEmptyCostBandsVerified() const;
    bool shopReturnBeforeRefresh() const;
    bool shopReturnBeforeRefreshVerified() const;
    std::string poolCountPrimaryPlane() const;
    std::string eliminationReturnRule() const;

    // Verified interest bands only (empty when unverified); candidate values are display-only.
    std::vector<int> interestBands() const;
    std::vector<int> interestBandsCandidate() const;
    bool interestVerified() const;

    const BundleIdentity& identity() const;
    std::string season() const { return identity().season; }
    std::string setId() const { return identity().mode; }
    std::string clientDataVersion() const { return identity().clientDataVersion; }
    std::string rulesVersion() const { return identity().rulesVersion; }
    std::string bundleFingerprint() const;
    const std::unordered_set<int64_t>& knownLivePoolKeysSubset() const;
    uint64_t bundleIdHash() const; // FNV-1a 64 of bundleFingerprint

private:
    struct Impl;
    std::shared_ptr<Impl> impl_; // immutable snapshots shared on copy; copy-on-write in loadBundleDir
};

namespace cacheparse {
// "509|511" -> {509,511} (dedup, first-seen order). Tokens trimmed; empty tokens ignored;
// "0" (value 0) and "-1" (value -1) are excluded from returned trait IDs and appended to
// sentinelFlagsOut (deduped) when non-null (so class="0" yields sentinelFlags containing 0).
std::vector<int32_t> parsePipeIds(const std::string& s, std::vector<int32_t>* sentinelFlagsOut = nullptr);
// "0", "", "-1" -> nullopt; positive integer string -> value; invalid -> nullopt.
std::optional<int64_t> parseOptionalId(const std::string& s);
// Cache outer object: outer["d"] may be JSON-encoded string or already-parsed object/array.
// Returns unwrapped Value; returns nullopt when missing/invalid.
std::optional<json::Value> unwrapDataField(const json::Value& outer);
} // namespace cacheparse

} // namespace jcc::counter
