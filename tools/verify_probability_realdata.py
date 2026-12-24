#!/usr/bin/env python3
"""Cross-check C++ exact shop probability engine against Python Fraction oracle on real match-2 data.

Uses verified poolSummaryByQuality tier totals [sumCount per cost band], shop items' real m_iCount
as target remaining R_t, and verified L1-L10 level weights from odds.json.
"""
from __future__ import annotations

import json
import math
import subprocess
from fractions import Fraction
from pathlib import Path

REPO = Path(r"D:\jcc")
WORK = REPO / "build" / "prob_crosscheck"
OUT_JSON = REPO / "build" / "audit" / "probability-realdata-crosscheck.json"
VERIFIED_STATE = REPO / "data" / "dumps" / "live" / "prep-verified-20261224-032342" / "verified_state.json"
ODDS_JSON = REPO / "data" / "sets" / "S20" / "19.19.3" / "odds.json"

CPP_RUNNER_SRC = r'''
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>
#include "common/json.h"
#include "counter/probability.h"

int main() {
    std::string line;
    std::cout << std::setprecision(17);
    while (std::getline(std::cin, line)) {
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        auto v = jcc::json::Value::parse(line);
        if (!v.has_value()) { std::cout << "{\"error\":\"bad json\"}\n"; std::cout.flush(); continue; }
        std::vector<double> w;
        for (const auto& x : (*v)["w"].items()) w.push_back(x.asDouble() / 100.0);
        std::vector<int64_t> T, R;
        for (const auto& x : (*v)["T"].items()) T.push_back(x.asInt64());
        for (const auto& x : (*v)["R"].items()) R.push_back(x.asInt64());
        int S = (*v)["S"].asInt(5), n = (*v)["n"].asInt(1);
        bool renorm = (*v).contains("renorm") ? (*v)["renorm"].asBool(true) : true;
        auto d = jcc::counter::computeShopDistribution(w, T, R, S, n, renorm);
        jcc::json::Value o = jcc::json::Value::object();
        o.set("status", jcc::json::Value::str(jcc::counter::oddsStatusName(d.status)));
        jcc::json::Value pmf = jcc::json::Value::array();
        for (double p : d.pmf) pmf.push(jcc::json::Value::numD(p));
        o.set("pmf", std::move(pmf));
        o.set("tail", jcc::json::Value::numD(d.tailProbability()));
        o.set("exp", jcc::json::Value::numD(d.expectedValue));
        std::cout << o.dump(-1) << "\n";
        std::cout.flush();
    }
    return 0;
}
'''


def comb(n: int, k: int) -> int:
    if k < 0 or n < 0 or k > n:
        return 0
    return math.comb(n, k)


def exact_oracle(w_percent, T, R, S: int, n: int, renorm: bool = True):
    m = len(w_percent)
    w = [Fraction(int(p), 100) for p in w_percent]
    active = [t for t in range(m) if T[t] > 0]
    if renorm:
        s_act = sum((w[t] for t in active), Fraction(0))
        w_eff = [(w[t] / s_act if t in active and s_act != 0 else Fraction(0)) for t in range(m)]
    else:
        w_eff = list(w)
    pmf = [Fraction(0) for _ in range(S + 1)]

    def enum_k(t: int, rem: int, ks: list[int]):
        if t == m:
            if rem != 0:
                return
            multinom = Fraction(math.factorial(S), 1)
            for k in ks:
                multinom /= math.factorial(k)
            pk = multinom
            for tt in range(m):
                pk *= w_eff[tt] ** ks[tt]
            # conditional hypergeom convolution for target count X across tiers
            cond = [Fraction(1)]
            for tt in range(m):
                kt = ks[tt]
                col = [Fraction(0) for _ in range(kt + 1)]
                if T[tt] == 0 or R[tt] == 0:
                    col[0] = Fraction(1)
                else:
                    for x in range(kt + 1):
                        denom = comb(T[tt], kt)
                        col[x] = Fraction(comb(R[tt], x) * comb(T[tt] - R[tt], kt - x), denom) if denom else Fraction(0)
                nxt = [Fraction(0) for _ in range(len(cond) + kt)]
                for i, a in enumerate(cond):
                    if a == 0:
                        continue
                    for j, b in enumerate(col):
                        nxt[i + j] += a * b
                cond = nxt
            for x, p in enumerate(cond):
                pmf[x] += pk * p
            return
        for k in range(rem + 1):
            enum_k(t + 1, rem - k, ks + [k])

    enum_k(0, S, [])
    tail = sum(pmf[n:], Fraction(0))
    exp_v = sum((Fraction(x) * pmf[x] for x in range(len(pmf))), Fraction(0))
    return [float(x) for x in pmf], float(tail), float(exp_v), sum(pmf, Fraction(0))


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    OUT_JSON.parent.mkdir(parents=True, exist_ok=True)
    src = WORK / "prob_runner.cpp"
    src.write_text(CPP_RUNNER_SRC, encoding="utf-8")
    exe = WORK / "prob_runner.exe"
    vcvars = r"C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    lib = REPO / "build" / "jcc_counter.lib"
    bat = WORK / "build_runner.bat"
    bat.write_text(
        "@echo off\r\n"
        f'call "{vcvars}" >nul\r\n'
        f'cl /nologo /std:c++20 /MT /utf-8 /EHsc /W4 /I"{REPO / "src"}" "{src}" "{lib}" '
        f'/Fo"{WORK / "prob_runner.obj"}" /Fe"{exe}" /link /SUBSYSTEM:CONSOLE\r\n'
        "exit /b %errorlevel%\r\n",
        encoding="ascii",
    )
    b = subprocess.run(["cmd.exe", "/d", "/c", str(bat)], capture_output=True, text=True, encoding="utf-8", timeout=120)
    if b.returncode != 0 or not exe.exists():
        print("compile failed:", b.stdout[-2000:], b.stderr[-2000:])
        return 2

    vs = json.loads(VERIFIED_STATE.read_text(encoding="utf-8"))["snapshotA"]
    odds = json.loads(ODDS_JSON.read_text(encoding="utf-8"))["levelWeightsPercent"]
    psq = vs["poolSummaryByQuality"]
    tier_totals = [int(psq[str(q)][1]) for q in range(1, 6)]  # sumCount per quality 1..5 in same real window
    shop_items = []
    seen_conf = set()
    for s in sorted(vs["shop"], key=lambda x: int(x["iPos"])):
        cid = int(s["confID"])
        if cid in seen_conf:
            continue
        seen_conf.add(cid)
        rows = vs["shopPoolNodes"][str(cid)]
        r0 = rows[0]
        tier_q = int(r0["quality"])
        r_cnt = int(r0["count"])
        shop_items.append((cid, tier_q, r_cnt, int(s["iCostMoney"])))

    cases = []
    for lv in (1, 4, 8, 9, 10):
        wp = odds[str(lv)]
        for cid, tier_q, r_cnt, cost in shop_items:
            if wp[tier_q - 1] == 0 and lv in (1,):
                continue  # include level weight 0 cases separately below
            for n in (1, 2):
                R = [0] * 5
                R[tier_q - 1] = r_cnt
                cases.append({
                    "label": f"L{lv}_conf{cid}_tier{tier_q}_R{r_cnt}_n{n}",
                    "w": wp, "T": tier_totals, "R": R, "S": 5, "n": n, "renorm": True,
                })
    # Also include explicit weight-0 band and renormalization False comparison
    R_t2 = [0, 24, 0, 0, 0]
    cases.append({"label": "L1_weight0_tier2", "w": odds["1"], "T": tier_totals, "R": R_t2, "S": 5, "n": 1, "renorm": True})
    cases.append({"label": "L5_tier1Drained_renorm", "w": odds["5"], "T": [0, tier_totals[1], tier_totals[2], tier_totals[3], tier_totals[4]], "R": [0, 20, 0, 0, 0], "S": 5, "n": 1, "renorm": True})
    cases.append({"label": "L5_tier1Drained_norenom", "w": odds["5"], "T": [0, tier_totals[1], tier_totals[2], tier_totals[3], tier_totals[4]], "R": [0, 20, 0, 0, 0], "S": 5, "n": 1, "renorm": False})

    proc = subprocess.Popen([str(exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8")
    results = []
    max_pmf_err = 0.0
    max_tail_err = 0.0
    max_exp_err = 0.0
    mismatches = []
    try:
        for c in cases:
            proc.stdin.write(json.dumps(c) + "\n")
            proc.stdin.flush()
            out_line = proc.stdout.readline()
            got = json.loads(out_line)
            p_pmf, p_tail, p_exp, sum_exact = exact_oracle(c["w"], c["T"], c["R"], c["S"], c["n"], c["renorm"])
            assert abs(float(sum_exact) - 1.0) < 1e-12
            pmf_err = max(abs(a - b) for a, b in zip(p_pmf, got["pmf"])) if len(got["pmf"]) == len(p_pmf) else 999.0
            tail_err = abs(p_tail - got["tail"])
            exp_err = abs(p_exp - got["exp"])
            max_pmf_err = max(max_pmf_err, pmf_err)
            max_tail_err = max(max_tail_err, tail_err)
            max_exp_err = max(max_exp_err, exp_err)
            ok = pmf_err < 1e-12 and tail_err < 1e-12 and exp_err < 1e-12 and got["status"] in ("Ok", "UnreachableAtThisLevel", "TargetOutOfPool")
            results.append({
                "label": c["label"], "ok": ok,
                "status": got["status"],
                "tailExactFloat": p_tail, "tailCpp": got["tail"],
                "expectedExactFloat": p_exp, "expectedCpp": got["exp"],
                "pmfMaxErr": pmf_err, "tailErr": tail_err,
            })
            if not ok:
                mismatches.append(results[-1])
    finally:
        try:
            proc.stdin.close()
        except Exception:
            pass
        proc.wait(timeout=10)

    report = {
        "ok": len(mismatches) == 0 and len(results) > 0,
        "caseCount": len(results),
        "passedCount": sum(1 for r in results if r["ok"]),
        "maxPmfAbsErr": max_pmf_err,
        "maxTailAbsErr": max_tail_err,
        "maxExpectedAbsErr": max_exp_err,
        "realTierTotalsSumCount": tier_totals,
        "realShopItems": [{"confID": c, "tier": t, "poolM_iCount": r, "cost": cost} for c, t, r, cost in shop_items],
        "mismatches": mismatches,
        "sampleResults": results[:12],
    }
    OUT_JSON.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"probability real-data crosscheck: {report['passedCount']}/{report['caseCount']} passed, ok={report['ok']}")
    print(f"max abs err: pmf={max_pmf_err:.3e}, tail={max_tail_err:.3e}, exp={max_exp_err:.3e}")
    print("real tier totals (sum m_iCount):", tier_totals)
    for r in results[:8]:
        print(f"  {r['label']}: P(>=n)={r['tailExactFloat']:.12f} (cpp {r['tailCpp']:.12f}), E[X]={r['expectedExactFloat']:.6f}")
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
