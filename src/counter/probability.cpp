#include "counter/probability.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <limits>

namespace jcc::counter {
namespace {

constexpr long double kCombVectorLimit = 500000.0L;
constexpr int kMaxShopSlotsExact = 24;

long double binom(int64_t n, int64_t k) {
    if (n < 0 || k < 0 || k > n) return 0.0L;
    if (k > n - k) k = n - k;
    long double res = 1.0L;
    for (int64_t i = 0; i < k; ++i) {
        res = res * static_cast<long double>(n - i) / static_cast<long double>(i + 1);
    }
    return res;
}

bool combVectorCountWithinLimit(size_t m, int shopSlots) {
    if (shopSlots < 0 || m < 1) return false;
    if (shopSlots == 0 || m == 1) return true;
    const int k = static_cast<int>(std::min<size_t>(m - 1, static_cast<size_t>(shopSlots)));
    const int64_t n = static_cast<int64_t>(shopSlots) + static_cast<int64_t>(m) - 1;
    long double res = 1.0L;
    for (int i = 0; i < k; ++i) {
        res = res * static_cast<long double>(n - i) / static_cast<long double>(i + 1);
        if (res > kCombVectorLimit) return false;
    }
    return true;
}

bool validWeights(const std::vector<double>& w) {
    if (w.empty()) return false;
    long double sum = 0.0L;
    for (double v : w) {
        if (!std::isfinite(v) || v < 0.0) return false;
        sum += static_cast<long double>(v);
    }
    return std::fabs(static_cast<double>(sum) - 1.0) <= kOddsSumEps;
}

std::vector<double> computeEffectiveWeights(const std::vector<double>& w,
                                            const std::vector<int64_t>& t,
                                            bool renormalize, bool* ok) {
    std::vector<double> out(w.size(), 0.0);
    if (ok) *ok = true;
    if (!renormalize) {
        std::copy(w.begin(), w.end(), out.begin());
        return out;
    }
    long double wSum = 0.0L;
    for (size_t i = 0; i < w.size(); ++i) {
        if (t[i] > 0) wSum += static_cast<long double>(w[i]);
    }
    if (wSum <= 0.0L) {
        if (ok) *ok = false;
        return out;
    }
    long double norm = 0.0L;
    for (size_t i = 0; i < w.size(); ++i) {
        if (t[i] > 0) {
            out[i] = static_cast<double>(static_cast<long double>(w[i]) / wSum);
            norm += static_cast<long double>(out[i]);
        }
    }
    if (norm > 0.0L) {
        for (double& v : out) v = static_cast<double>(static_cast<long double>(v) / norm);
    }
    return out;
}

OddsDistribution degenerateDistribution(OddsStatus status, const std::vector<double>& wEff,
                                        int shopSlots, int minCopies) {
    OddsDistribution d;
    d.status = status;
    d.shopSlots = shopSlots;
    d.minCopies = minCopies;
    d.pmf.assign(static_cast<size_t>(shopSlots) + 1, 0.0);
    d.pmf[0] = 1.0;
    d.tierOddsEffective = wEff;
    d.expectedValue = 0.0;
    return d;
}

std::vector<long double> hypergeometricPmf(int64_t T, int64_t R, int k, int maxX) {
    std::vector<long double> out(static_cast<size_t>(maxX) + 1, 0.0L);
    if (k == 0 || R <= 0) {
        out[0] = 1.0L;
        return out;
    }
    if (T <= 0 || k >= T) {
        const int x = static_cast<int>(std::min<int64_t>(R, maxX));
        out[static_cast<size_t>(x)] = 1.0L;
        return out;
    }
    const int64_t nonTarget = T - R;
    int64_t xLo = static_cast<int64_t>(k) - nonTarget;
    if (xLo < 0) xLo = 0;
    int64_t xHi = std::min<int64_t>(static_cast<int64_t>(k), R);
    if (xHi > maxX) xHi = maxX;
    const long double denom = binom(T, static_cast<int64_t>(k));
    if (denom <= 0.0L) return out;
    for (int64_t x = xLo; x <= xHi; ++x) {
        out[static_cast<size_t>(x)] = binom(R, x) * binom(nonTarget, static_cast<int64_t>(k) - x) / denom;
    }
    return out;
}

} // namespace

const char* oddsStatusName(OddsStatus s) noexcept {
    switch (s) {
        case OddsStatus::Ok: return "Ok";
        case OddsStatus::OddsUnavailable: return "OddsUnavailable";
        case OddsStatus::TargetOutOfPool: return "TargetOutOfPool";
        case OddsStatus::UnreachableAtThisLevel: return "UnreachableAtThisLevel";
        case OddsStatus::PoolDrained: return "PoolDrained";
        case OddsStatus::Inconsistent: return "Inconsistent";
    }
    return "OddsUnavailable";
}

double OddsDistribution::tailProbability() const noexcept {
    if (pmf.empty() || minCopies < 1) return 0.0;
    if (static_cast<size_t>(minCopies) >= pmf.size()) return 0.0;
    long double sum = 0.0L;
    for (size_t k = static_cast<size_t>(minCopies); k < pmf.size(); ++k) {
        sum += static_cast<long double>(pmf[k]);
    }
    double r = static_cast<double>(sum);
    if (r < 0.0) r = 0.0;
    if (r > 1.0) r = 1.0;
    return r;
}

double OddsDistribution::probabilityAt(int k) const noexcept {
    if (k < 0 || static_cast<size_t>(k) >= pmf.size()) return 0.0;
    return pmf[static_cast<size_t>(k)];
}

OddsDistribution computeShopDistribution(const std::vector<double>& tierProb01,
                                         const std::vector<int64_t>& tierRemaining,
                                         const std::vector<int64_t>& targetRemainingByTier,
                                         int shopSlots, int minCopies,
                                         bool renormalizeEmptyCostBands) {
    OddsDistribution d;
    d.shopSlots = shopSlots;
    d.minCopies = minCopies;

    const size_t m = tierProb01.size();
    if (m < 1 || tierRemaining.size() != m || targetRemainingByTier.size() != m ||
        shopSlots < 0 || minCopies < 1 || shopSlots > kMaxShopSlotsExact ||
        !combVectorCountWithinLimit(m, shopSlots) || !validWeights(tierProb01)) {
        d.status = OddsStatus::OddsUnavailable;
        return d;
    }

    int64_t sumT = 0;
    int64_t sumR = 0;
    for (size_t i = 0; i < m; ++i) {
        const int64_t T = tierRemaining[i];
        const int64_t R = targetRemainingByTier[i];
        if (T < 0 || R < 0 || R > T) {
            d.status = OddsStatus::Inconsistent;
            return d;
        }
        sumT += T;
        sumR += R;
    }

    if (sumT == 0) {
        bool ok = true;
        auto wEff = computeEffectiveWeights(tierProb01, tierRemaining, renormalizeEmptyCostBands, &ok);
        if (!ok) wEff = tierProb01;
        d = degenerateDistribution(OddsStatus::PoolDrained, wEff, shopSlots, minCopies);
        return d;
    }

    bool wOk = true;
    std::vector<double> wEff = computeEffectiveWeights(tierProb01, tierRemaining,
                                                       renormalizeEmptyCostBands, &wOk);
    if (shopSlots == 0) {
        if (!wOk) wEff = tierProb01;
        d = degenerateDistribution(OddsStatus::Ok, wEff, shopSlots, minCopies);
        return d;
    }

    if (sumR == 0) {
        if (!wOk) wEff = tierProb01;
        d = degenerateDistribution(OddsStatus::TargetOutOfPool, wEff, shopSlots, minCopies);
        return d;
    }

    if (!wOk) {
        d = degenerateDistribution(OddsStatus::UnreachableAtThisLevel, wEff, shopSlots, minCopies);
        return d;
    }

    bool anyTargetReachable = false;
    for (size_t i = 0; i < m; ++i) {
        if (targetRemainingByTier[i] > 0 && wEff[i] > 0.0) {
            anyTargetReachable = true;
            break;
        }
    }
    if (!anyTargetReachable) {
        d = degenerateDistribution(OddsStatus::UnreachableAtThisLevel, wEff, shopSlots, minCopies);
        return d;
    }

    d.status = OddsStatus::Ok;
    d.tierOddsEffective = wEff;
    std::vector<long double> pmfAcc(static_cast<size_t>(shopSlots) + 1, 0.0L);
    std::vector<int> kVec(m, 0);

    std::function<void(size_t, int, long double, long double)> enumerate =
        [&](size_t tier, int remainingSlots, long double multCoeff, long double weightProd) {
            if (tier + 1 == m) {
                kVec[tier] = remainingSlots;
                if (remainingSlots > 0 && wEff[tier] <= 0.0) return;
                long double probK = multCoeff * weightProd;
                if (remainingSlots > 0) {
                    for (int j = 0; j < remainingSlots; ++j) {
                        probK *= static_cast<long double>(wEff[tier]);
                    }
                }
                if (probK <= 0.0L) return;

                std::vector<long double> conv(static_cast<size_t>(shopSlots) + 1, 0.0L);
                conv[0] = 1.0L;
                int maxSoFar = 0;
                for (size_t t = 0; t < m; ++t) {
                    const int kt = kVec[t];
                    if (kt == 0 || targetRemainingByTier[t] <= 0) continue;
                    const int nextMax = std::min(shopSlots, maxSoFar + kt);
                    std::vector<long double> next(static_cast<size_t>(shopSlots) + 1, 0.0L);
                    auto h = hypergeometricPmf(tierRemaining[t], targetRemainingByTier[t], kt, kt);
                    for (int a = 0; a <= maxSoFar; ++a) {
                        const long double pa = conv[static_cast<size_t>(a)];
                        if (pa == 0.0L) continue;
                        for (int b = 0; b <= kt && a + b <= nextMax; ++b) {
                            const long double pb = h[static_cast<size_t>(b)];
                            if (pb == 0.0L) continue;
                            next[static_cast<size_t>(a + b)] += pa * pb;
                        }
                    }
                    conv.swap(next);
                    maxSoFar = nextMax;
                }
                for (int x = 0; x <= shopSlots; ++x) {
                    pmfAcc[static_cast<size_t>(x)] += probK * conv[static_cast<size_t>(x)];
                }
                return;
            }
            for (int kt = 0; kt <= remainingSlots; ++kt) {
                if (kt > 0 && wEff[tier] <= 0.0) continue;
                kVec[tier] = kt;
                long double nextMult = multCoeff * binom(remainingSlots, kt);
                long double nextW = weightProd;
                for (int j = 0; j < kt; ++j) nextW *= static_cast<long double>(wEff[tier]);
                enumerate(tier + 1, remainingSlots - kt, nextMult, nextW);
            }
        };

    enumerate(0, shopSlots, 1.0L, 1.0L);

    long double total = 0.0L;
    for (long double v : pmfAcc) {
        total += (v > 0.0L ? v : 0.0L);
    }
    d.pmf.assign(static_cast<size_t>(shopSlots) + 1, 0.0);
    if (total > 0.0L) {
        long double ev = 0.0L;
        for (int x = 0; x <= shopSlots; ++x) {
            long double p = pmfAcc[static_cast<size_t>(x)] / total;
            if (p < 0.0L) p = 0.0L;
            d.pmf[static_cast<size_t>(x)] = static_cast<double>(p);
            ev += static_cast<long double>(x) * p;
        }
        d.expectedValue = static_cast<double>(ev);
    }
    return d;
}

std::optional<ProbabilityInterval> computeShopHitInterval(
    const std::vector<double>& tierProb01,
    const std::vector<IntInterval>& tierRemainingIntervals,
    const std::vector<IntInterval>& targetRemainingIntervals,
    int shopSlots, int minCopies, bool renormalizeEmptyCostBands) {
    const size_t m = tierProb01.size();
    if (m < 1 || tierRemainingIntervals.size() != m || targetRemainingIntervals.size() != m ||
        shopSlots < 0 || shopSlots > kMaxShopSlotsExact || minCopies < 1 ||
        !combVectorCountWithinLimit(m, shopSlots) || !validWeights(tierProb01)) {
        return std::nullopt;
    }
    for (size_t i = 0; i < m; ++i) {
        if (tierRemainingIntervals[i].lower < 0 ||
            tierRemainingIntervals[i].lower > tierRemainingIntervals[i].upper ||
            targetRemainingIntervals[i].lower < 0 ||
            targetRemainingIntervals[i].lower > targetRemainingIntervals[i].upper) {
            return std::nullopt;
        }
    }

    std::vector<size_t> crossZero;
    for (size_t i = 0; i < m; ++i) {
        if (renormalizeEmptyCostBands && tierProb01[i] > 0.0 &&
            tierRemainingIntervals[i].lower == 0 && tierRemainingIntervals[i].upper > 0) {
            crossZero.push_back(i);
        }
    }

    const uint64_t allZMask = (crossZero.size() >= 62)
                                  ? std::numeric_limits<uint64_t>::max()
                                  : ((uint64_t{1} << crossZero.size()) - uint64_t{1});

    double minP = std::numeric_limits<double>::infinity();
    double maxP = -std::numeric_limits<double>::infinity();
    bool anyPoint = false;

    auto considerScenario = [&](uint64_t scenarioBits) {
        std::vector<bool> forcedEmpty(m, false);
        for (size_t zi = 0; zi < crossZero.size(); ++zi) {
            if (zi < 62 && ((scenarioBits >> zi) & uint64_t{1})) {
                forcedEmpty[crossZero[zi]] = true;
            }
        }
        if (crossZero.size() > 8 && scenarioBits == allZMask) {
            for (size_t idx : crossZero) forcedEmpty[idx] = true;
        }

        std::vector<int64_t> loTEff(m, 0), hiTEff(m, 0);
        for (size_t i = 0; i < m; ++i) {
            if (forcedEmpty[i]) {
                loTEff[i] = 0;
                hiTEff[i] = 0;
            } else {
                loTEff[i] = std::max<int64_t>(1, tierRemainingIntervals[i].lower);
                hiTEff[i] = std::max(loTEff[i], tierRemainingIntervals[i].upper);
            }
        }

        // Within one scenario the {T_t > 0} mask (hence w') is fixed. Bands with R_t = 0 contribute
        // X_t = 0 deterministically, so T_t on R_t=0 bands has zero effect on the pmf and only needs
        // one canonical representative (>0 for non-emptied bands). Deduplicating (R, max(T,R)) pairs
        // per tier is exact and collapses non-target bands to a single choice.
        std::vector<std::vector<std::pair<int64_t, int64_t>>> choices(m);
        uint64_t comboCount = 1;
        bool tooMany = false;
        for (size_t i = 0; i < m; ++i) {
            if (forcedEmpty[i]) {
                choices[i].push_back({0, 0});
                continue;
            }
            const int64_t rCand[2] = {targetRemainingIntervals[i].lower,
                                      targetRemainingIntervals[i].upper};
            const int64_t tCand[2] = {loTEff[i], hiTEff[i]};
            for (int ri = 0; ri < 2; ++ri) {
                for (int ti = 0; ti < 2; ++ti) {
                    const int64_t r = rCand[ri];
                    const int64_t t = (r == 0) ? loTEff[i] : std::max(tCand[ti], r);
                    const std::pair<int64_t, int64_t> pr{r, t};
                    bool dup = false;
                    for (const auto& existing : choices[i]) {
                        if (existing == pr) { dup = true; break; }
                    }
                    if (!dup) choices[i].push_back(pr);
                }
            }
            if (choices[i].empty()) choices[i].push_back({0, loTEff[i]});
            if (comboCount > 16384 / choices[i].size()) {
                tooMany = true;
            } else {
                comboCount *= choices[i].size();
            }
        }

        std::vector<int64_t> Tv(m, 0), Rv(m, 0);
        auto evalCurrent = [&]() {
            auto dist = computeShopDistribution(tierProb01, Tv, Rv, shopSlots, minCopies,
                                                renormalizeEmptyCostBands);
            if (dist.status == OddsStatus::OddsUnavailable || dist.status == OddsStatus::Inconsistent) {
                return;
            }
            const double p = dist.tailProbability();
            minP = std::min(minP, p);
            maxP = std::max(maxP, p);
            anyPoint = true;
        };

        if (!tooMany && comboCount <= 16384) {
            std::vector<size_t> idx(m, 0);
            for (uint64_t c = 0; c < comboCount; ++c) {
                uint64_t tmp = c;
                for (size_t i = 0; i < m; ++i) {
                    idx[i] = static_cast<size_t>(tmp % choices[i].size());
                    tmp /= choices[i].size();
                    Rv[i] = choices[i][idx[i]].first;
                    Tv[i] = choices[i][idx[i]].second;
                }
                evalCurrent();
            }
        } else {
            // Large-m / wide-interval fallback: extreme combinations and single-band perturbations.
            auto evalVariant = [&](bool useHiR, bool useHiT, int perturbTier, int mode) {
                for (size_t i = 0; i < m; ++i) {
                    if (choices[i].size() == 1) {
                        Rv[i] = choices[i][0].first;
                        Tv[i] = choices[i][0].second;
                        continue;
                    }
                    size_t pick = 0;
                    if (choices[i].size() >= 2) {
                        bool hiR = useHiR, hiT = useHiT;
                        if (static_cast<int>(i) == perturbTier) {
                            if (mode & 1) hiR = !hiR;
                            if (mode & 2) hiT = !hiT;
                        }
                        const size_t half = choices[i].size() / 2;
                        pick = hiR ? (hiT ? choices[i].size() - 1 : half)
                                   : (hiT ? std::min(half, choices[i].size() - 1) : 0);
                        if (pick >= choices[i].size()) pick = 0;
                    }
                    Rv[i] = choices[i][pick].first;
                    Tv[i] = choices[i][pick].second;
                }
                evalCurrent();
            };
            for (int base = 0; base < 4; ++base) {
                evalVariant((base & 1) != 0, (base & 2) != 0, -1, 0);
                for (size_t i = 0; i < m; ++i) {
                    for (int mode = 1; mode <= 3; ++mode) {
                        evalVariant((base & 1) != 0, (base & 2) != 0, static_cast<int>(i), mode);
                    }
                }
            }
        }
    };

    if (crossZero.size() <= 8) {
        const uint64_t scenarioCount = uint64_t{1} << crossZero.size();
        for (uint64_t s = 0; s < scenarioCount; ++s) considerScenario(s);
    } else {
        // Conservative cap on scenario count when many bands cross 0 (normal m<=5 has at most 32).
        // Always include scenario 0 (none forced empty) and allZMask (all Z forced empty).
        for (uint64_t s = 0; s < 1022; ++s) considerScenario(s);
        considerScenario(allZMask);
    }

    if (!anyPoint) return ProbabilityInterval{0.0, 1.0};
    ProbabilityInterval out;
    out.lower = std::max(0.0, std::min(1.0, minP));
    out.upper = std::max(0.0, std::min(1.0, maxP));
    if (out.lower > out.upper) std::swap(out.lower, out.upper);
    return out;
}

std::optional<double> budgetHitProbability(double pPerShop, int maxRefreshes) {
    if (!std::isfinite(pPerShop) || pPerShop < 0.0 || pPerShop > 1.0 || maxRefreshes < 0) {
        return std::nullopt;
    }
    if (maxRefreshes == 0 || pPerShop == 0.0) return 0.0;
    if (pPerShop == 1.0) return 1.0;
    return 1.0 - std::pow(1.0 - pPerShop, static_cast<double>(maxRefreshes));
}

} // namespace jcc::counter
