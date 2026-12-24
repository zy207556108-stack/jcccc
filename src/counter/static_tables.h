// Static traits / items / augments tables for S20 19.19.3+ (pure STL, no OS/driver calls).
// Bound to a manifest with per-file SHA-256 and a canonical bindingFingerprint, and bindable to an
// IdCatalog BundleIdentity (season/mode/clientDataVersion/rulesVersion) so static tables can never be
// mixed across different season/patch versions.
//   - Traits: trait.js 108 rows aggregated by checkId into TraitDefinition entries (thresholds from numList
//     cross-checked against per-level num; type 0 -> kind "species", type 1 -> kind "class").
//   - Items: equip.js rows with components extracted from synthesis1/synthesis2; "0" means NO recipe and is
//     NEVER emitted as item/component ID 0. kind mapped from Chinese type strings (rawType preserved).
//   - Augments: hex.js rows with numeric isLegend from int is_legend, integer level parsed from level string.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/json.h"
#include "counter/id_catalog.h"

namespace jcc::counter {

struct TraitLevelInfo {
    int level = 1;
    int num = 0;          // this level's population threshold (equals thresholds[level-1] on verified cache)
    std::string desc;
};

struct TraitDefinition {
    int32_t checkId = 0;
    std::string name;     // UTF-8
    int type = 0;         // raw trait.js int type: 0 = species, 1 = class (verified against chess.js sets)
    std::string kind;     // "species" or "class"
    int maxLevel = 0;
    std::vector<int32_t> thresholds;   // sorted by level, e.g. [3,5,7,10,13,15]
    std::vector<TraitLevelInfo> levels;
};

struct ItemDefinition {
    int32_t id = 0;
    std::string name;
    std::string rawType;  // original Chinese type string from equip.js ("-1" preserved)
    std::string kind;     // Basic / Completed / Radiant / Artifact / Emblem / Support / Special / Unknown
    std::vector<int32_t> components; // recipe component IDs (empty for no-recipe; never contains 0)
    std::optional<int32_t> emblemTraitId; // fetterID (trait checkId) or nullopt

    bool hasRecipe() const noexcept { return components.size() == 2; }
    std::optional<std::array<int32_t, 2>> recipePair() const noexcept {
        if (components.size() != 2) return std::nullopt;
        return std::array<int32_t, 2>{components[0], components[1]};
    }
};

struct AugmentDefinition {
    int32_t id = 0;
    std::string name;
    int level = 0;            // 1..3 parsed from string level
    bool isLegend = false;    // bool from numeric is_legend (0/1 ints)
    int heroEnhancementType = 0; // parsed int from hero_enhancement_type (string "0" in current cache)
    std::string desc;
    std::string icon;
};

class StaticTables {
public:
    StaticTables() = default;
    ~StaticTables() = default;
    StaticTables(const StaticTables&) = default;
    StaticTables& operator=(const StaticTables&) = default;
    StaticTables(StaticTables&&) noexcept = default;
    StaticTables& operator=(StaticTables&&) noexcept = default;

    // Loads static_tables_manifest.json + files listed in its files{} map from dir.
    // Verifies file SHA-256s, canonical bindingFingerprint (same canonical string format as main bundle:
    //   "season=..\nmode=..\nclientDataVersion=..\nrulesVersion=..\n" then sorted "name=sha256lower\n"),
    // per-file embedded season/setId/version fields, identity (when expectedIdentity non-null fields non-empty),
    // counts declared in manifest, schema bounds, recipe component IDs all existing in items map (>0, never 0),
    // emblemTraitId existing in traits map when present. On ANY failure returns false, sets error naming the
    // mismatched field, and leaves previously loaded state 100% unchanged.
    bool loadFromDir(const std::string& dir, std::string* error = nullptr, const BundleIdentity* expectedIdentity = nullptr);
    bool loaded() const noexcept { return loaded_; }
    const std::string& lastError() const noexcept { return error_; }
    void clear();

    // Cross-checks against an already loaded IdCatalog (e.g. from data/sets/<season>/<ver>):
    //   - cat.loaded() and cat.identity() season/mode/clientDataVersion/rulesVersion equal this identity;
    //   - every trait ID in every cat.units()[i].traits exists in findTrait();
    //   - every poolEligible unit's costTier > 0 (sanity).
    bool validateAgainstCatalog(const IdCatalog& cat, std::string* error = nullptr) const;

    const std::vector<TraitDefinition>& traits() const noexcept { return traits_; }
    const TraitDefinition* findTrait(int32_t checkId) const noexcept;
    const std::vector<ItemDefinition>& items() const noexcept { return items_; }
    const ItemDefinition* findItem(int32_t id) const noexcept;
    const std::vector<AugmentDefinition>& augments() const noexcept { return augments_; }
    const AugmentDefinition* findAugment(int32_t id) const noexcept;

    size_t traitCount() const noexcept { return traits_.size(); }
    size_t itemCount() const noexcept { return items_.size(); }
    size_t augmentCount() const noexcept { return augments_.size(); }

    const BundleIdentity& identity() const noexcept { return identity_; }
    const std::string& bindingFingerprint() const noexcept { return fingerprint_; }
    const json::Value& sourceInfo() const noexcept { return sourceInfo_; }

    static std::string itemKindFromRawType(const std::string& rawType);
    static std::string traitKindFromType(int type); // 0 -> "species", 1 -> "class", else ""

private:
    bool loaded_ = false;
    std::string error_;
    BundleIdentity identity_;
    std::string fingerprint_;
    json::Value sourceInfo_;

    std::vector<TraitDefinition> traits_;
    std::map<int32_t, size_t> traitIndex_;
    std::vector<ItemDefinition> items_;
    std::map<int32_t, size_t> itemIndex_;
    std::vector<AugmentDefinition> augments_;
    std::map<int32_t, size_t> augmentIndex_;
};

} // namespace jcc::counter
