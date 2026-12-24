// Pure exact shop probability engine (no game/driver/OS dependencies; docs/04 section 4, U25-U32).
// Model assumptions (explicitly labeled, never hidden):
//   A1: each of S shop slots independently draws a cost band according to effective band weights w'.
//   A2: within a cost band, cards are drawn uniformly WITHOUT replacement across the S slots.
// Status semantics:
//   Ok: probability computed normally.
//   TargetOutOfPool: target remaining sum == 0 -> probability 0.0 (has value, status explains).
//   UnreachableAtThisLevel: target remaining > 0 but effective weight on bands holding target is 0 -> 0.0.
//   PoolDrained: all reachable band totals T_t are 0 -> 0.0 with PoolDrained status (no NaN).
//   OddsUnavailable: missing/unverified/invalid odds or unsupported size -> probability == nullopt, pmf empty.
//   Inconsistent: negative stock, targetR > T, or pool invariant violation -> nullopt, pmf empty.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace jcc::counter {

inline constexpr double kOddsSumEps = 1e-4; // tolerance on sum of probabilities in [0,1]

struct IntInterval {
    int64_t lower = 0;
    int64_t upper = 0;
};

struct ProbabilityInterval {
    double lower = 0.0;
    double upper = 0.0;
};

enum class OddsStatus {
    Ok,
    OddsUnavailable,
    TargetOutOfPool,
    UnreachableAtThisLevel,
    PoolDrained,
    Inconsistent,
};

const char* oddsStatusName(OddsStatus s) noexcept;

struct OddsResult {
    OddsStatus status = OddsStatus::OddsUnavailable;
    std::optional<double> probability;     // P(X >= minCopies); populated for Ok/TargetOutOfPool/Unreachable/PoolDrained
    std::optional<double> expectedCopies;  // E[X] = S * marginal when odds valid
    std::string assumption;
};

struct OddsDistribution {
    OddsStatus status = OddsStatus::OddsUnavailable;
    int shopSlots = 0;
    int minCopies = 1;
    std::vector<double> pmf;               // P(X=k) for k=0..shopSlots (size shopSlots+1) when computed
    std::vector<double> tierOddsEffective; // w'_t used (size m)
    double expectedValue = 0.0;            // sum k*P(X=k)

    bool hasDistribution() const noexcept { return !pmf.empty(); }
    double tailProbability() const noexcept;   // P(X >= minCopies), 0 when pmf empty
    double probabilityAt(int k) const noexcept; // P(X=k), 0 out of range
};

// tierProb01: length m, finite >=0, sum in 1 +- kOddsSumEps.
// tierRemaining: length m band totals T_t >= 0.
// targetRemainingByTier: length m target copies R_t in each band with 0 <= R_t <= T_t (0 on bands without target).
// shopSlots S >= 0 (S == 0 yields pmf={1}, probability 0 for minCopies>=1). minCopies >= 1.
// Returns OddsDistribution with full pmf and tail value accessible via tailProbability().
OddsDistribution computeShopDistribution(
    const std::vector<double>& tierProb01,
    const std::vector<int64_t>& tierRemaining,
    const std::vector<int64_t>& targetRemainingByTier,
    int shopSlots,
    int minCopies = 1,
    bool renormalizeEmptyCostBands = true);

// Parameter uncertainty envelope [L,U] for R_t and [Tlo,Thi] for T_t (integer intervals, 0<=L<=U).
// Enumerates "band empty vs non-empty" boolean scenarios for any band whose interval crosses 0 with w_t>0
// when renormalizeEmptyCostBands=true, and corner combinations inside each scenario (clamping T_t >= R_t),
// returning min/max over all scenario results. Returns nullopt on invalid intervals/odds/slots.
std::optional<ProbabilityInterval> computeShopHitInterval(
    const std::vector<double>& tierProb01,
    const std::vector<IntInterval>& tierRemainingIntervals,
    const std::vector<IntInterval>& targetRemainingIntervals,
    int shopSlots,
    int minCopies = 1,
    bool renormalizeEmptyCostBands = true);

// Static-pool independent-refresh finite-budget approximation 1-(1-p)^R_max (assumption label required by caller).
// p must be finite in [0,1], maxRefreshes >= 0; nullopt on invalid arguments.
std::optional<double> budgetHitProbability(double pPerShop, int maxRefreshes);

} // namespace jcc::counter
