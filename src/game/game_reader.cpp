#include "game/game_reader.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace jcc::game {
namespace {

constexpr size_t kBadIdx = std::numeric_limits<size_t>::max();

template <typename T>
T rdPod(const uint8_t* p, size_t n, size_t off) noexcept {
    T v{};
    if (p && off <= n && sizeof(T) <= n - off) std::memcpy(&v, p + off, sizeof(T));
    return v;
}

int32_t optOff(const std::optional<int32_t>& v) noexcept { return v.has_value() ? *v : -1; }

void preciseSleepMs(uint64_t ms) {
    if (ms == 0) return;
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    static HANDLE s_hiResTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (s_hiResTimer != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL;
        if (SetWaitableTimer(s_hiResTimer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(s_hiResTimer, static_cast<DWORD>(std::min<uint64_t>(ms + 200, 0xFFFFFFFEULL)));
            return;
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

size_t coverSize(std::initializer_list<int32_t> offs, size_t extra, size_t minSz, size_t maxSz) noexcept {
    size_t sz = minSz;
    for (int32_t off : offs) {
        if (off >= 0 && static_cast<uint64_t>(off) + extra <= maxSz) {
            sz = std::max(sz, static_cast<size_t>(off) + extra);
        }
    }
    return std::min(maxSz, std::max(minSz, sz));
}

struct Batch {
    std::vector<drv::ScatterEntry> entries;
    std::deque<std::vector<uint8_t>> bufs;

    size_t add(uint64_t va, size_t size) {
        bufs.emplace_back(size, uint8_t{0});
        const size_t i = entries.size();
        entries.push_back(drv::ScatterEntry{size ? va : 0, size ? bufs.back().data() : nullptr, size, false});
        return i;
    }

    bool run(drv::IReadBackend& be) {
        if (entries.empty()) return true;
        return be.readScatter(entries);
    }

    bool ok(size_t i) const { return i < entries.size() && entries[i].ok; }
    size_t len(size_t i) const { return (i < bufs.size()) ? bufs[i].size() : 0; }
    const uint8_t* ptr(size_t i) const { return (i < bufs.size()) ? bufs[i].data() : nullptr; }

    template <typename T>
    T get(size_t i, size_t off) const {
        return ok(i) ? rdPod<T>(bufs[i].data(), bufs[i].size(), off) : T{};
    }

    void copyOut(size_t i, std::vector<uint8_t>& dst) const {
        dst.clear();
        if (ok(i)) dst.assign(bufs[i].begin(), bufs[i].end());
    }
};

void appendUtf8Cp(std::string& out, uint32_t cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool decodeUtf16Le(const uint8_t* raw, size_t units, std::string& out) {
    out.clear();
    out.reserve(units * 2);
    for (size_t i = 0; i < units; ++i) {
        const uint32_t u = static_cast<uint32_t>(raw[i * 2]) |
                           (static_cast<uint32_t>(raw[i * 2 + 1]) << 8);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 >= units) return false;
            const uint32_t lo = static_cast<uint32_t>(raw[(i + 1) * 2]) |
                                (static_cast<uint32_t>(raw[(i + 1) * 2 + 1]) << 8);
            if (lo < 0xDC00u || lo > 0xDFFFu) return false;
            appendUtf8Cp(out, 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u));
            ++i;
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return false;
        } else {
            appendUtf8Cp(out, u);
        }
    }
    return true;
}

// All strings in one batch: one scatter for i32 lengths (+0x10), one scatter for UTF-16LE payloads (+0x14).
struct StrBatchResult {
    bool ok = false;
    uint64_t strObj = 0;
    std::string text;
};

void readStringsBatch(drv::IReadBackend& be, const std::vector<uint64_t>& strObjs, uint32_t maxChars,
                      std::vector<StrBatchResult>& out) {
    out.assign(strObjs.size(), StrBatchResult{});
    if (strObjs.empty()) return;

    Batch b1;
    std::vector<size_t> idxOfB1;
    idxOfB1.reserve(strObjs.size());
    for (size_t i = 0; i < strObjs.size(); ++i) {
        out[i].strObj = strObjs[i];
        if (drv::isUserVa(strObjs[i])) {
            b1.add(strObjs[i] + 0x10, 4);
            idxOfB1.push_back(i);
        }
    }
    if (b1.entries.empty()) return;
    if (!b1.run(be)) return;

    struct CharsJob { size_t outIdx; uint64_t strObj; int32_t len; };
    std::vector<CharsJob> jobs;
    for (size_t k = 0; k < idxOfB1.size(); ++k) {
        const size_t oi = idxOfB1[k];
        if (!b1.ok(k)) continue;
        const int32_t len = b1.get<int32_t>(k, 0);
        if (len < 0 || static_cast<uint32_t>(len) > maxChars) continue;
        if (len == 0) {
            out[oi].ok = true;
            out[oi].text.clear();
        } else {
            jobs.push_back(CharsJob{oi, strObjs[oi], len});
        }
    }
    if (jobs.empty()) return;

    Batch b2;
    for (const auto& j : jobs) b2.add(j.strObj + 0x14, static_cast<size_t>(j.len) * 2);
    if (!b2.run(be)) return;
    for (size_t k = 0; k < jobs.size(); ++k) {
        if (!b2.ok(k)) continue;
        std::string s;
        if (decodeUtf16Le(b2.ptr(k), static_cast<size_t>(jobs[k].len), s)) {
            out[jobs[k].outIdx].ok = true;
            out[jobs[k].outIdx].text = std::move(s);
        }
    }
}

bool parseNonNegIntText(const std::string& raw, int& outVal) {
    std::string clean;
    clean.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == ',') continue;
        clean.push_back(static_cast<char>(ch));
    }
    if (!clean.empty() && clean.front() == '+') clean.erase(clean.begin());
    if (clean.empty()) return false;
    for (char c : clean) {
        if (c < '0' || c > '9') return false;
    }
    long long v = 0;
    const auto r = std::from_chars(clean.data(), clean.data() + clean.size(), v);
    if (r.ec != std::errc() || r.ptr != clean.data() + clean.size() || v < 0 || v > 100000000LL) return false;
    outVal = static_cast<int>(v);
    return true;
}

bool decWrapperU32(uint32_t enc, uint32_t M, uint32_t X, int32_t& plain, int64_t& rem) noexcept {
    plain = 0;
    rem = -1;
    const uint32_t eu = enc ^ X;
    int32_t vs = 0, ms = 0;
    std::memcpy(&vs, &eu, 4);
    std::memcpy(&ms, &M, 4);
    if (ms == 0) return false;
    const int64_t q = static_cast<int64_t>(vs) / static_cast<int64_t>(ms);
    rem = static_cast<int64_t>(vs) - q * static_cast<int64_t>(ms);
    const int64_t p = q - 1;
    if (p < INT32_MIN || p > INT32_MAX) return false;
    plain = static_cast<int32_t>(p);
    return true;
}

void addUniqueCapped(std::vector<uint64_t>& v, uint64_t val, size_t cap) {
    if (val == 0 || v.size() >= cap) return;
    if (std::find(v.begin(), v.end(), val) == v.end()) v.push_back(val);
}

void addWarningDedup(GameSnapshot& snap, std::unordered_set<std::string>& seen, const std::string& w) {
    if (w.empty()) return;
    if (seen.insert(w).second) snap.warnings.push_back(w);
}

struct ListBatchResult {
    bool ok = false;
    int32_t rawSize = -1;
    uint64_t items = 0;
    std::vector<uint64_t> elems;
};

// Reads N List<T> objects using their live FieldInfo layout in at most 2 scatter hops total.
void readListsBatch(drv::IReadBackend& be, il2cpp::Il2CppRuntime& il2,
                    const std::vector<uint64_t>& listObjs, uint32_t maxCount,
                    std::unordered_map<uint64_t, std::pair<int32_t, int32_t>>& layoutCache,
                    std::vector<ListBatchResult>& out) {
    out.assign(listObjs.size(), ListBatchResult{});
    Batch b1;
    std::vector<size_t> mapB1;
    for (size_t i = 0; i < listObjs.size(); ++i) {
        if (drv::isAlignedUserPtr(listObjs[i])) {
            b1.add(listObjs[i], 0x40);
            mapB1.push_back(i);
        }
    }
    if (b1.entries.empty()) return;
    if (!b1.run(be)) return;

    std::vector<uint64_t> lks;
    for (size_t k = 0; k < mapB1.size(); ++k) {
        if (b1.ok(k)) {
            const uint64_t lk = b1.get<uint64_t>(k, 0);
            if (drv::isUserVa(lk)) lks.push_back(lk);
        }
    }
    if (!lks.empty()) il2.ensureKlasses(lks, false);

    struct ElemJob { size_t outIdx; int32_t size; uint64_t items; };
    std::vector<ElemJob> jobs;
    for (size_t k = 0; k < mapB1.size(); ++k) {
        const size_t oi = mapB1[k];
        if (!b1.ok(k)) continue;
        const uint64_t lk = b1.get<uint64_t>(k, 0);
        const auto* ci = il2.classInfo(lk);
        if (!ci || !ci->headerValid) continue;
        auto it = layoutCache.find(lk);
        if (it == layoutCache.end()) {
            auto io = il2.fieldOffset(lk, "_items");
            if (!io) io = il2.fieldOffset(lk, "items");
            auto so = il2.fieldOffset(lk, "_size");
            if (!so) so = il2.fieldOffset(lk, "size");
            const std::pair<int32_t, int32_t> pair{optOff(io), optOff(so)};
            it = layoutCache.emplace(lk, pair).first;
        }
        const int32_t itemsOff = it->second.first;
        const int32_t sizeOff = it->second.second;
        if (itemsOff < 0 || sizeOff < 0) {
            std::vector<uint64_t> fallback;
            if (il2.readListPtr(listObjs[oi], fallback, maxCount)) {
                out[oi].ok = true;
                out[oi].rawSize = static_cast<int32_t>(fallback.size());
                out[oi].elems = std::move(fallback);
            }
            continue;
        }
        if (static_cast<size_t>(itemsOff) + 8 > b1.len(k) || static_cast<size_t>(sizeOff) + 4 > b1.len(k)) {
            std::vector<uint64_t> fallback;
            if (il2.readListPtr(listObjs[oi], fallback, maxCount)) {
                out[oi].ok = true;
                out[oi].rawSize = static_cast<int32_t>(fallback.size());
                out[oi].elems = std::move(fallback);
            }
            continue;
        }
        const uint64_t items = b1.get<uint64_t>(k, static_cast<size_t>(itemsOff));
        const int32_t size = b1.get<int32_t>(k, static_cast<size_t>(sizeOff));
        if (size < 0 || static_cast<uint32_t>(size) > maxCount) continue;
        out[oi].rawSize = size;
        if (size == 0) {
            out[oi].ok = true;
            continue;
        }
        if (!drv::isAlignedUserPtr(items)) continue;
        jobs.push_back(ElemJob{oi, size, items});
    }

    if (jobs.empty()) return;
    Batch b2;
    for (const auto& j : jobs) b2.add(j.items + 0x18, 8 + static_cast<size_t>(j.size) * 8);
    if (!b2.run(be)) return;
    const uint64_t mlCap = std::max<uint64_t>(maxCount, 65536ULL);
    for (size_t k = 0; k < jobs.size(); ++k) {
        if (!b2.ok(k)) continue;
        const uint64_t ml = b2.get<uint64_t>(k, 0);
        const size_t n = static_cast<size_t>(jobs[k].size);
        if (ml < n || ml > mlCap || b2.len(k) < 8 + n * 8) continue;
        auto& dst = out[jobs[k].outIdx];
        dst.elems.reserve(n);
        for (size_t j = 0; j < n; ++j) dst.elems.push_back(rdPod<uint64_t>(b2.ptr(k), b2.len(k), 8 + j * 8));
        dst.items = jobs[k].items;
        dst.ok = true;
    }
}

struct TextBatchResult {
    bool ok = false;
    uint64_t textObj = 0;
    uint64_t textKlass = 0;
    uint64_t strObj = 0;
    std::string text;
};

// Resolves Text.m_Text via live FieldInfo for each text object's klass, then batch-reads Il2CppStrings.
void readTextStringsBatch(drv::IReadBackend& be, il2cpp::Il2CppRuntime& il2,
                          const std::vector<uint64_t>& textObjs, uint32_t maxChars,
                          std::unordered_map<uint64_t, int32_t>& mTextOffCache,
                          std::vector<TextBatchResult>& out) {
    out.assign(textObjs.size(), TextBatchResult{});
    for (size_t i = 0; i < textObjs.size(); ++i) out[i].textObj = textObjs[i];

    Batch b1;
    std::vector<size_t> mapB1;
    for (size_t i = 0; i < textObjs.size(); ++i) {
        if (drv::isAlignedUserPtr(textObjs[i])) {
            b1.add(textObjs[i], 8);
            mapB1.push_back(i);
        }
    }
    if (mapB1.empty()) return;
    if (!b1.run(be)) return;

    std::vector<uint64_t> tks;
    std::vector<uint64_t> outTk(textObjs.size(), 0);
    for (size_t k = 0; k < mapB1.size(); ++k) {
        if (!b1.ok(k)) continue;
        const uint64_t tk = b1.get<uint64_t>(k, 0);
        if (drv::isUserVa(tk)) {
            outTk[mapB1[k]] = tk;
            tks.push_back(tk);
        }
    }
    if (tks.empty()) return;
    il2.ensureKlasses(tks, false);

    Batch b2;
    std::vector<size_t> mapB2;
    for (size_t i = 0; i < textObjs.size(); ++i) {
        const uint64_t tk = outTk[i];
        if (!tk) continue;
        const auto* ci = il2.classInfo(tk);
        if (!ci || !ci->headerValid) continue;
        auto it = mTextOffCache.find(tk);
        if (it == mTextOffCache.end()) {
            it = mTextOffCache.emplace(tk, optOff(il2.fieldOffset(tk, "m_Text"))).first;
        }
        const int32_t off = it->second;
        if (off < 0 || off >= 0x10000) continue;
        out[i].textKlass = tk;
        out[i].strObj = 0;
        b2.add(textObjs[i] + static_cast<uint64_t>(off), 8);
        mapB2.push_back(i);
    }
    if (mapB2.empty() || !b2.run(be)) return;

    std::vector<uint64_t> strObjs;
    std::vector<size_t> strToOut;
    for (size_t k = 0; k < mapB2.size(); ++k) {
        const size_t oi = mapB2[k];
        if (!b2.ok(k)) continue;
        const uint64_t so = b2.get<uint64_t>(k, 0);
        if (!drv::isUserVa(so)) continue;
        out[oi].strObj = so;
        strObjs.push_back(so);
        strToOut.push_back(oi);
    }
    if (strObjs.empty()) return;

    std::vector<StrBatchResult> strs;
    readStringsBatch(be, strObjs, maxChars, strs);
    for (size_t k = 0; k < strToOut.size(); ++k) {
        if (strs[k].ok) {
            out[strToOut[k]].ok = true;
            out[strToOut[k]].text = std::move(strs[k].text);
        }
    }
}

struct PtrMapBatchResult {
    bool ok = false;
    int32_t count = 0;
    int32_t head = -1;
    uint64_t arr = 0, ml = 0;
    std::vector<std::pair<int32_t, uint64_t>> entries;
};

void readMapsIntPtrBatch(drv::IReadBackend& be, const std::vector<uint64_t>& mapObjs, uint32_t maxCount,
                         uint64_t mlLimit, std::vector<PtrMapBatchResult>& out) {
    out.assign(mapObjs.size(), PtrMapBatchResult{});
    Batch b1;
    std::vector<size_t> mapB1;
    for (size_t i = 0; i < mapObjs.size(); ++i) {
        if (drv::isAlignedUserPtr(mapObjs[i])) {
            b1.add(mapObjs[i], 0x60);
            mapB1.push_back(i);
        }
    }
    if (b1.entries.empty() || !b1.run(be)) return;

    Batch b2;
    std::vector<size_t> mapB2;
    std::vector<uint64_t> arrOf(out.size(), 0);
    std::vector<int32_t> cntOf(out.size(), 0), headOf(out.size(), -1);
    for (size_t k = 0; k < mapB1.size(); ++k) {
        const size_t oi = mapB1[k];
        if (!b1.ok(k)) continue;
        const uint64_t arr = b1.get<uint64_t>(k, 0x10);
        const int32_t cnt = b1.get<int32_t>(k, 0x40);
        const int32_t head = b1.get<int32_t>(k, 0x50);
        if (cnt < 0 || static_cast<uint32_t>(cnt) > maxCount) continue;
        out[oi].count = cnt;
        out[oi].head = head;
        out[oi].arr = arr;
        if (cnt == 0) {
            out[oi].ok = true;
            continue;
        }
        if (head < 0 || !drv::isAlignedUserPtr(arr)) continue;
        arrOf[oi] = arr;
        cntOf[oi] = cnt;
        headOf[oi] = head;
        b2.add(arr + 0x18, 8);
        mapB2.push_back(oi);
    }
    if (mapB2.empty()) {
        for (size_t i = 0; i < out.size(); ++i) {
            if (out[i].count == 0 && out[i].ok) out[i].ml = 0;
        }
        return;
    }
    if (!b2.run(be)) return;

    struct RawJob { size_t outIdx; uint64_t ml; };
    std::vector<RawJob> jobs;
    Batch b3;
    for (size_t k = 0; k < mapB2.size(); ++k) {
        const size_t oi = mapB2[k];
        if (!b2.ok(k)) continue;
        const uint64_t ml = b2.get<uint64_t>(k, 0);
        if (ml == 0 || ml > mlLimit || ml > 500000 || ml < static_cast<uint64_t>(cntOf[oi])) continue;
        b3.add(arrOf[oi] + 0x20, static_cast<size_t>(ml) * 0x20);
        jobs.push_back(RawJob{oi, ml});
    }
    if (b3.entries.empty() || !b3.run(be)) return;

    for (size_t k = 0; k < jobs.size(); ++k) {
        if (!b3.ok(k)) continue;
        const size_t oi = jobs[k].outIdx;
        const uint64_t ml64 = jobs[k].ml;
        const size_t ml = static_cast<size_t>(ml64);
        const int32_t cnt = cntOf[oi];
        if (b3.len(k) < ml * 0x20) continue;
        std::vector<uint8_t> visited(ml, 0);
        std::vector<std::pair<int32_t, uint64_t>> pairs;
        pairs.reserve(static_cast<size_t>(cnt));
        int64_t idx = headOf[oi];
        bool walkOk = true;
        while (pairs.size() < static_cast<size_t>(cnt)) {
            if (idx < 0 || static_cast<uint64_t>(idx) >= ml64) { walkOk = false; break; }
            const size_t uidx = static_cast<size_t>(idx);
            if (visited[uidx]) { walkOk = false; break; }
            visited[uidx] = 1;
            const uint8_t* e = b3.ptr(k) + uidx * 0x20;
            pairs.emplace_back(rdPod<int32_t>(e, 0x20, 0x00), rdPod<uint64_t>(e, 0x20, 0x10));
            const int32_t next = rdPod<int32_t>(e, 0x20, 0x0C);
            if (next == -1) break;
            idx = next;
        }
        if (!walkOk || pairs.size() != static_cast<size_t>(cnt)) continue;
        out[oi].entries = std::move(pairs);
        out[oi].ml = ml64;
        out[oi].ok = true;
    }
}

struct IntMapBatchResult {
    bool ok = false;
    int32_t count = 0;
    int32_t head = -1;
    std::vector<std::pair<int32_t, int32_t>> entries;
};

void readMapsIntIntBatch(drv::IReadBackend& be, const std::vector<uint64_t>& mapObjs, uint32_t maxCount,
                         uint64_t mlLimit, std::vector<IntMapBatchResult>& out) {
    out.assign(mapObjs.size(), IntMapBatchResult{});
    Batch b1;
    std::vector<size_t> mapB1;
    for (size_t i = 0; i < mapObjs.size(); ++i) {
        if (drv::isAlignedUserPtr(mapObjs[i])) {
            b1.add(mapObjs[i], 0x60);
            mapB1.push_back(i);
        }
    }
    if (b1.entries.empty() || !b1.run(be)) return;

    Batch b2;
    std::vector<size_t> mapB2;
    std::vector<uint64_t> arrOf(out.size(), 0);
    std::vector<int32_t> cntOf(out.size(), 0), headOf(out.size(), -1);
    for (size_t k = 0; k < mapB1.size(); ++k) {
        const size_t oi = mapB1[k];
        if (!b1.ok(k)) continue;
        const uint64_t arr = b1.get<uint64_t>(k, 0x10);
        const int32_t cnt = b1.get<int32_t>(k, 0x40);
        const int32_t head = b1.get<int32_t>(k, 0x50);
        if (cnt < 0 || static_cast<uint32_t>(cnt) > maxCount) continue;
        out[oi].count = cnt;
        out[oi].head = head;
        if (cnt == 0) { out[oi].ok = true; continue; }
        if (head < 0 || !drv::isAlignedUserPtr(arr)) continue;
        arrOf[oi] = arr;
        cntOf[oi] = cnt;
        headOf[oi] = head;
        b2.add(arr + 0x18, 8);
        mapB2.push_back(oi);
    }
    if (mapB2.empty()) return;
    if (!b2.run(be)) return;

    struct RawJob { size_t outIdx; uint64_t ml; };
    std::vector<RawJob> jobs;
    Batch b3;
    for (size_t k = 0; k < mapB2.size(); ++k) {
        const size_t oi = mapB2[k];
        if (!b2.ok(k)) continue;
        const uint64_t ml = b2.get<uint64_t>(k, 0);
        if (ml == 0 || ml > mlLimit || ml > 500000 || ml < static_cast<uint64_t>(cntOf[oi])) continue;
        b3.add(arrOf[oi] + 0x20, static_cast<size_t>(ml) * 0x18);
        jobs.push_back(RawJob{oi, ml});
    }
    if (b3.entries.empty() || !b3.run(be)) return;

    for (size_t k = 0; k < jobs.size(); ++k) {
        if (!b3.ok(k)) continue;
        const size_t oi = jobs[k].outIdx;
        const uint64_t ml64 = jobs[k].ml;
        const size_t ml = static_cast<size_t>(ml64);
        const int32_t cnt = cntOf[oi];
        if (b3.len(k) < ml * 0x18) continue;
        std::vector<uint8_t> visited(ml, 0);
        std::vector<std::pair<int32_t, int32_t>> pairs;
        pairs.reserve(static_cast<size_t>(cnt));
        int64_t idx = headOf[oi];
        bool walkOk = true;
        while (pairs.size() < static_cast<size_t>(cnt)) {
            if (idx < 0 || static_cast<uint64_t>(idx) >= ml64) { walkOk = false; break; }
            const size_t uidx = static_cast<size_t>(idx);
            if (visited[uidx]) { walkOk = false; break; }
            visited[uidx] = 1;
            const uint8_t* e = b3.ptr(k) + uidx * 0x18;
            pairs.emplace_back(rdPod<int32_t>(e, 0x18, 0x10), rdPod<int32_t>(e, 0x18, 0x14));
            const int32_t next = rdPod<int32_t>(e, 0x18, 0x0C);
            if (next == -1) break;
            idx = next;
        }
        if (!walkOk || pairs.size() != static_cast<size_t>(cnt)) continue;
        out[oi].entries = std::move(pairs);
        out[oi].ok = true;
    }
}

uint64_t hashShopSemanticFp(const std::vector<ShopSlot>& shop) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (const auto& s : shop) {
        fnv1aMix(h, static_cast<uint64_t>(static_cast<int64_t>(s.iPos)));
        fnv1aMix(h, static_cast<uint64_t>(s.definitionId));
        fnv1aMix(h, static_cast<uint64_t>(static_cast<int64_t>(s.cost)));
        fnv1aMix(h, static_cast<uint64_t>(static_cast<uint32_t>(s.entityId)));
        fnv1aMix(h, s.bhAddr);
    }
    return h;
}

struct CorePass {
    bool rootValid = false;          // structural root chain + back-pointers + local seat verified
    bool rootStructuralFail = false; // root pointers invalid/reused -> caller invalidates roots
    bool transportFail = false;      // backend transport failed -> fail-closed without wiping root cache
    bool shopOk = false;
    bool okForRead = false;          // rootValid && shopOk && crypto hard gates
    std::string failReason;

    uint64_t csoVa = 0, pmVa = 0, localCplVa = 0, heroPoolVa = 0, vb = 0, kc = 0;
    std::string csoClassName;
    int mySeatId = -1, turnState = -999;
    int sceneId = 0;
    int32_t gameStartTime = 0;
    uint64_t roomStrObj = 0, battleStrObj = 0;
    int32_t rawShopSize = -1;
    std::vector<ShopSlot> shop;

    bool cryptoRemaindersOk = false, goldMirrorMatch = false, expMirrorMatch = false, lifeMirrorMatch = false;
    int gold = -1, level = -1, exp = -1, hp = -1;
    int goldMirror = 0, expMirror = 0, lifeMirror = 0, levelMirror = -1;
    uint32_t M = 0, X = 0;
    std::vector<uint8_t> localCplBody;

    int mVecPlayerCount = 0, mirrorPlayerCount = -1;
    std::vector<std::pair<int32_t, uint64_t>> playerPairs;
};

struct CoreSig {
    uint64_t csoVa = 0, pmVa = 0;
    int mySeatId = -1, gold = -1, level = -1;
    std::vector<std::array<int64_t, 5>> slots; // (iPos, definitionId, cost, leftCount, entityId) -- never turnState

    bool operator==(const CoreSig& o) const noexcept {
        return csoVa == o.csoVa && pmVa == o.pmVa && mySeatId == o.mySeatId && gold == o.gold &&
               level == o.level && slots == o.slots;
    }
};

CoreSig makeCoreSig(const CorePass& c) {
    CoreSig sig;
    sig.csoVa = c.csoVa;
    sig.pmVa = c.pmVa;
    sig.mySeatId = c.mySeatId;
    sig.gold = c.gold;
    sig.level = c.level;
    sig.slots.reserve(c.shop.size());
    for (const auto& s : c.shop) {
        sig.slots.push_back({static_cast<int64_t>(s.iPos), s.definitionId, static_cast<int64_t>(s.cost),
                             static_cast<int64_t>(s.leftCount), static_cast<int64_t>(s.entityId)});
    }
    return sig;
}

} // namespace

struct GameReader::Impl {
    drv::IReadBackend& backend;
    GameReaderConfig cfg;
    counter::IdCatalog cat;
    std::string catalogWarning;
    il2cpp::Il2CppOffsets il2Off{};
    std::unique_ptr<il2cpp::Il2CppRuntime> il2;

    bool bound = false;
    bool hasIdentity = false;
    bool wasUnbound = false;
    bool metaReady = false;
    bool needRebindMetadata = false;

    drv::ProcessIdentity ident{};
    uint64_t gaBase = 0, gaSize = 0;
    uint64_t sceneEpoch = 0, processEpoch = 0, localSeqCounter = 0;
    std::string err;
    std::string layoutWarning;

    struct Klasses {
        uint64_t sogame = 0, cplayer = 0, pm = 0, bh = 0, ent = 0, node = 0;
        uint64_t pool = 0, hg = 0, storeViewCore = 0, storeCtrl = 0, buyHeroView = 0;
        uint64_t coinView = 0, heroProxy = 0, ctacHero = 0, heroMgr = 0;
    } k;

    struct Offs {
        int32_t csoPlayerMgr = -1, csoVecBuyHero = -1, csoVecWaitHero = -1, csoVecBattle = -1, csoTurnState = -1;
        int32_t csoRoomId = -1, csoBattleId = -1, csoSceneId = -1, csoMySeat = -1, csoGameStartTime = -1;
        int32_t pmCso = -1, pmVecPlayer = -1, pmMirroPlayer = -1;
        int32_t cplCso = -1, cplHeroPool = -1, cplChair = -1, cplLevel = -1, cplExp = -1, cplLife = -1;
        int32_t cplFakeLife = -1, cplFakeExp = -1, cplFakeMoney = -1, cplMoney = -1;
        int32_t cplFakeLevel = -1, cplStBuyHero = -1, cplStWaitHero = -1, cplRefreshCost = -1;
        int32_t cplRealPlayerID = -1, cplExtraPop = -1;
        int32_t bhStHero = -1, bhCost = -1, bhPos = -1, bhLeft = -1;
        int32_t entConf = -1, entId = -1;
        int32_t poolGroup = -1, poolWeights = -1, poolPlayer = -1;
        int32_t hgMapQuality = -1;
        int32_t nodeConf = -1, nodeQuality = -1, nodeWeight = -1, nodeCount = -1, nodeInit = -1;
    } o;

    bool layoutVerifiedFlag = false;

    uint64_t csoVa = 0, pmVa = 0, localCplVa = 0, heroPoolVa = 0;
    bool rootsValid = false;
    uint64_t lastRediscoverAttemptMs = 0;
    std::string rootsInvalidatedReason;
    uint64_t lastInvalidatedAtMs = 0;

    std::string lastMatchKey, lastRoomId, lastBattleId;
    bool hasLastMatchStrings = false;
    bool lastTickMatchStringsComplete = false;
    int lastSeatForKey = -1;

    uint64_t keyObjVa = 0;

    std::vector<PoolNodeInfo> poolNodes;
    std::map<int, std::array<int, 5>> levelWeightsPercent;
    std::map<int, PoolQualitySummary> poolSummaryByQuality;
    uint64_t lastPoolReadAtMs = 0;
    bool poolCacheValid = false;

    std::vector<PlayerState> playersCache;
    std::vector<UnitInstance> unitsCache;
    bool playersUnitsCacheValid = false;
    int localBenchCapacity = 0;
    uint64_t lastPlayersUnitsReadAtMs = 0;

    uint64_t buyHeroViewVa = 0, buyHeroViewKlass = 0;
    std::vector<uint64_t> buyHeroViewCandidates, bottomMenuCandidates, coinViewCandidates, heroProxyCandidates;

    uint64_t shopRevisionCounter = 0, lastShopSemanticFp = 0, lastPollShopFp = 0;
    bool hasShopFp = false;

    std::unordered_map<uint64_t, int32_t> mTextOffCache;
    std::unordered_map<uint64_t, std::pair<int32_t, int32_t>> listLayoutCache;
    std::unordered_map<uint64_t, bool> csoSubCache, cplSubCache, bhSubCache, entSubCache;

    Impl(drv::IReadBackend& b, GameReaderConfig c) : backend(b), cfg(std::move(c)) {}

    size_t csoBodySize() const {
        return coverSize({o.csoPlayerMgr, o.csoVecBuyHero, o.csoTurnState, o.csoMySeat,
                          o.csoRoomId, o.csoBattleId, o.csoSceneId, o.csoGameStartTime}, 8, 0x170, 0x400);
    }
    size_t pmBodySize() const { return coverSize({o.pmCso, o.pmVecPlayer, o.pmMirroPlayer}, 8, 0x38, 0x100); }
    size_t localCplSize() const {
        return coverSize({o.cplCso, o.cplHeroPool, o.cplChair, o.cplLevel, o.cplExp, o.cplLife,
                          o.cplFakeLife, o.cplFakeExp, o.cplFakeMoney, o.cplMoney, o.cplFakeLevel,
                          o.cplRefreshCost}, 8, 0x490, 0x600);
    }
    size_t cplFullSize() const {
        return coverSize({o.cplCso, o.cplHeroPool, o.cplChair, o.cplLevel, o.cplExp, o.cplLife,
                          o.cplFakeLife, o.cplFakeExp, o.cplFakeMoney, o.cplMoney, o.cplFakeLevel,
                          o.cplStBuyHero, o.cplStWaitHero, o.cplRefreshCost, o.cplRealPlayerID},
                         8, 0x500, 0x600);
    }
    size_t bhBodySize() const { return coverSize({o.bhStHero, o.bhCost, o.bhPos, o.bhLeft}, 8, 0x28, 0x80); }
    size_t entBodySize() const { return coverSize({o.entConf, o.entId}, 4, 0x18, 0x40); }

    void clearMetadataLookupCaches() {
        mTextOffCache.clear();
        listLayoutCache.clear();
        csoSubCache.clear();
        cplSubCache.clear();
        bhSubCache.clear();
        entSubCache.clear();
    }

    // Clears all scene-scoped cached VAs and low-frequency plane caches WITHOUT touching sceneEpoch.
    void resetMatchCaches() {
        csoVa = pmVa = localCplVa = heroPoolVa = 0;
        rootsValid = false;
        keyObjVa = 0;
        poolNodes.clear();
        levelWeightsPercent.clear();
        poolSummaryByQuality.clear();
        lastPoolReadAtMs = 0;
        poolCacheValid = false;
        playersCache.clear();
        unitsCache.clear();
        playersUnitsCacheValid = false;
        localBenchCapacity = 0;
        lastPlayersUnitsReadAtMs = 0;
        buyHeroViewVa = 0;
        buyHeroViewKlass = 0;
        buyHeroViewCandidates.clear();
        bottomMenuCandidates.clear();
        coinViewCandidates.clear();
        heroProxyCandidates.clear();
        lastMatchKey.clear();
        lastRoomId.clear();
        lastBattleId.clear();
        hasLastMatchStrings = false;
        lastTickMatchStringsComplete = false;
        lastSeatForKey = -1;
        shopRevisionCounter = 0;
        lastShopSemanticFp = 0;
        lastPollShopFp = 0;
        hasShopFp = false;
    }

    // Unified sceneEpoch rule: every root invalidation increments sceneEpoch exactly once here and clears
    // scene caches; rediscovering roots afterwards populates caches WITHOUT another increment. Direct
    // replacement of already-valid cached roots by a different root address also increments once.
    void invalidateRoots(const std::string& reason) {
        ++sceneEpoch;
        resetMatchCaches();
        rootsInvalidatedReason = reason;
        lastInvalidatedAtMs = drv::steadyNowMs();
    }

    bool identTupleEquals(const drv::ProcessIdentity& a, const drv::ProcessIdentity& b) const noexcept {
        return a.pid == b.pid && a.startTimeFileTime == b.startTimeFileTime &&
               a.cr3 == b.cr3 && a.gameAssemblyBase == b.gameAssemblyBase;
    }

    bool isCsoSubclass(uint64_t klass) {
        if (!klass || !k.sogame || !il2) return false;
        auto it = csoSubCache.find(klass);
        if (it != csoSubCache.end()) return it->second;
        const bool ok = il2->isSubclassOf(klass, k.sogame);
        csoSubCache.emplace(klass, ok);
        return ok;
    }
    bool isCplSubclass(uint64_t klass) {
        if (!klass || !k.cplayer || !il2) return false;
        auto it = cplSubCache.find(klass);
        if (it != cplSubCache.end()) return it->second;
        const bool ok = il2->isSubclassOf(klass, k.cplayer);
        cplSubCache.emplace(klass, ok);
        return ok;
    }
    bool isBhKlass(uint64_t klass) {
        if (!klass || !k.bh || !il2) return false;
        if (klass == k.bh) return true;
        auto it = bhSubCache.find(klass);
        if (it != bhSubCache.end()) return it->second;
        const auto* ci = il2->classInfo(klass);
        const bool ok = (ci && ci->headerValid && ci->name == "TAC_BuyHero") || il2->isSubclassOf(klass, k.bh);
        bhSubCache.emplace(klass, ok);
        return ok;
    }
    bool isEntKlass(uint64_t klass) {
        if (!klass || !k.ent || !il2) return false;
        if (klass == k.ent) return true;
        auto it = entSubCache.find(klass);
        if (it != entSubCache.end()) return it->second;
        const auto* ci = il2->classInfo(klass);
        const bool ok = (ci && ci->headerValid && ci->name == "TAC_HeroEntity") || il2->isSubclassOf(klass, k.ent);
        entSubCache.emplace(klass, ok);
        return ok;
    }
    bool isBuyHeroViewKlass(uint64_t klass) {
        if (!klass || !il2) return false;
        const auto* ci = il2->classInfo(klass);
        if (!ci || !ci->headerValid) return false;
        if (k.buyHeroView) return il2->isSubclassOf(klass, k.buyHeroView);
        return ci->name == "BuyHeroView" || ci->name.find("BuyHeroView") != std::string::npos;
    }

    bool loadBaselineInternal(const std::string& path, std::string* error);
    bool resolveKlassesAndOffsets(std::string* missingOut);
    bool checkBaselineOffsets(std::string* mismatchOut, std::vector<std::string>& warns);
    bool resolveKeyObj(uint64_t& outKeyObj);
    bool readCritical(uint64_t targetCso, uint64_t expectedPm, CorePass& cp);
    bool tryVerifyCandidates(const std::vector<uint64_t>& cands, uint64_t& outCso, uint64_t& outPm);
    bool validateCachedRootsFast();
    bool rebindMetadataAfterIdentityChange();
    bool readPoolPlane(bool refreshPool, bool& poolFreshForAuto, std::vector<std::string>& warns);
    bool readPlayersAndUnits(const CorePass& core, uint64_t nowMs, bool refresh,
                             std::vector<PlayerState>& outPlayers, std::vector<UnitInstance>& outUnits,
                             int& outBenchCap, std::vector<std::string>& warns);
    void readUiPlane(const CorePass& core, GameSnapshot& snap, std::vector<std::string>& warns,
                     std::unordered_set<std::string>& warnSeen);
    bool applyMatchIdentityAndPhase(const CorePass& core, GameSnapshot& snap, bool& rootInvalidated);
    void finalizeSnapshot(GameSnapshot& snap, uint64_t t0, const drv::BackendIoStats& io0);
    GameSnapshot makeStale(const std::string& reason, uint64_t t0, const drv::BackendIoStats& io0);
};

namespace {

bool parseHexU64(const json::Value& v, uint64_t& out) {
    if (v.isNumber()) {
        out = v.asUint64(0);
        return true;
    }
    if (!v.isString() || v.asString().empty()) return false;
    const std::string& s = v.asString();
    char* end = nullptr;
    const unsigned long long u = std::strtoull(s.c_str(), &end, 16);
    if (!end || *end != '\0' || end == s.c_str()) return false;
    out = static_cast<uint64_t>(u);
    return true;
}

} // namespace

bool GameReader::Impl::loadBaselineInternal(const std::string& path, std::string* error) {
    if (path.empty()) {
        if (error) error->clear();
        return true;
    }
    std::string perr;
    auto v = json::Value::parseFile(path, &perr);
    if (!v.has_value() || !v->isObject()) {
        if (error) *error = "layout baseline unreadable or not a JSON object: " + path +
                            (perr.empty() ? "" : " (" + perr + ")");
        return false;
    }

    LayoutOffsetsConfig next = cfg.layout;
    if (v->contains("gaRva")) {
        const auto& g = (*v)["gaRva"];
        if (!g.isObject()) {
            if (error) *error = "layout baseline gaRva must be an object";
            return false;
        }
        uint64_t u = 0;
        if (g.contains("decryptSlotRva")) {
            if (!parseHexU64(g["decryptSlotRva"], u)) {
                if (error) *error = "layout baseline gaRva.decryptSlotRva invalid hex";
                return false;
            }
            next.decryptKeySlotRva = u;
        }
        if (g.contains("decryptFnRva")) {
            if (!parseHexU64(g["decryptFnRva"], u)) {
                if (error) *error = "layout baseline gaRva.decryptFnRva invalid hex";
                return false;
            }
            next.decryptFnRva = u;
        }
        if (g.contains("encryptFnRva")) {
            if (!parseHexU64(g["encryptFnRva"], u)) {
                if (error) *error = "layout baseline gaRva.encryptFnRva invalid hex";
                return false;
            }
            next.encryptFnRva = u;
        }
        il2cpp::Il2CppOffsets nextIl2Off = il2Off;
        auto applyIl2Rva = [&](const char* key, uint64_t& dst) -> bool {
            if (!g.contains(key)) return true;
            uint64_t val = 0;
            if (!parseHexU64(g[key], val)) return false;
            dst = val;
            return true;
        };
        if (!applyIl2Rva("asmVecBegin", nextIl2Off.asmVecBeginRva) ||
            !applyIl2Rva("asmVecEnd", nextIl2Off.asmVecEndRva) ||
            !applyIl2Rva("classCacheSlot", nextIl2Off.classCacheSlotRva) ||
            !applyIl2Rva("globalMetadataSlot", nextIl2Off.globalMetadataSlotRva)) {
            if (error) *error = "layout baseline gaRva slot RVA invalid hex";
            return false;
        }
        il2Off = nextIl2Off;
    }

    if (v->contains("verifiedLiveFieldOffsets")) {
        const auto& grp = (*v)["verifiedLiveFieldOffsets"];
        if (!grp.isObject()) {
            if (error) *error = "layout baseline verifiedLiveFieldOffsets must be an object";
            return false;
        }
        next.verifiedLiveFieldOffsets.clear();
        for (const auto& [gname, fields] : grp.members()) {
            if (!fields.isObject()) continue;
            for (const auto& [fname, val] : fields.members()) {
                if (!val.isNumber()) continue;
                const int64_t off = val.asInt64(-1);
                if (off < 0) continue;
                next.verifiedLiveFieldOffsets[gname][fname] = off;
            }
        }
    }

    cfg.layout = std::move(next);
    if (error) error->clear();
    return true;
}

bool GameReader::Impl::resolveKlassesAndOffsets(std::string* missingOut) {
    k = Klasses{};
    o = Offs{};
    clearMetadataLookupCaches();

    k.sogame = il2->findClass("CSoGame", "", 5);
    k.cplayer = il2->findClass("CPlayer", "Z_PVE", 4);
    if (!k.cplayer) k.cplayer = il2->findClass("CPlayer", "", 4);
    k.pm = il2->findClass("CPlayerMgr", "", 3);
    k.bh = il2->findClass("TAC_BuyHero", "", 4);
    k.ent = il2->findClass("TAC_HeroEntity", "", 2);
    k.node = il2->findClass("CTAC_HeroKuNode", "", 5);

    k.pool = il2->findClass("CTAC_HeroPool", "", 4);
    k.hg = il2->findClass("CTAC_HeroKuGroup", "", 1);
    k.storeViewCore = il2->findClass("StoreViewDynamicLoadCore", "", 1);
    k.storeCtrl = il2->findClass("StoreViewController", "", 1);
    k.buyHeroView = il2->findClass("BuyHeroView", "", 1);
    k.coinView = il2->findClass("CoinInfoView", "", 1);
    k.heroProxy = il2->findClass("HeroShopSlotItemProxy", "", 1);
    k.ctacHero = il2->findClass("CTAC_Hero", "", 1);
    k.heroMgr = il2->findClass("CTAC_HeroMgr", "", 1);

    std::string missingClasses;
    auto missingClass = [&](const char* n, uint64_t v) {
        if (v == 0) {
            if (!missingClasses.empty()) missingClasses += ", ";
            missingClasses += "class:";
            missingClasses += n;
        }
    };
    missingClass("CSoGame", k.sogame);
    missingClass("CPlayer", k.cplayer);
    missingClass("CPlayerMgr", k.pm);
    missingClass("TAC_BuyHero", k.bh);
    missingClass("TAC_HeroEntity", k.ent);
    missingClass("CTAC_HeroKuNode", k.node);
    const bool anyMissingClass = !missingClasses.empty();

    o.csoPlayerMgr = optOff(il2->fieldOffset(k.sogame, "PlayerMgr"));
    o.csoVecBuyHero = optOff(il2->fieldOffset(k.sogame, "_vecBuyHero"));
    o.csoVecWaitHero = optOff(il2->fieldOffset(k.sogame, "_vecWaitHero"));
    o.csoVecBattle = optOff(il2->fieldOffset(k.sogame, "_vecBattleGroundHero"));
    o.csoTurnState = optOff(il2->fieldOffset(k.sogame, "m_CurrTurnState"));
    o.csoRoomId = optOff(il2->fieldOffset(k.sogame, "_roomId"));
    o.csoBattleId = optOff(il2->fieldOffset(k.sogame, "_battleId"));
    o.csoSceneId = optOff(il2->fieldOffset(k.sogame, "_sceneId"));
    o.csoMySeat = optOff(il2->fieldOffset(k.sogame, "_mySeatId"));
    o.csoGameStartTime = optOff(il2->fieldOffset(k.sogame, "GameStartTime"));

    o.pmCso = optOff(il2->fieldOffset(k.pm, "CSoGame"));
    o.pmVecPlayer = optOff(il2->fieldOffset(k.pm, "m_vecPlayer"));
    o.pmMirroPlayer = optOff(il2->fieldOffset(k.pm, "m_mirroPlayer"));

    o.cplCso = optOff(il2->fieldOffset(k.cplayer, "CSoGame"));
    o.cplHeroPool = optOff(il2->fieldOffset(k.cplayer, "_heroPool"));
    o.cplChair = optOff(il2->fieldOffset(k.cplayer, "i8ChairId"));
    o.cplLevel = optOff(il2->fieldOffset(k.cplayer, "iTAC_Level"));
    o.cplExp = optOff(il2->fieldOffset(k.cplayer, "iTAC_Exp"));
    o.cplLife = optOff(il2->fieldOffset(k.cplayer, "m_iPlayerLife"));
    o.cplFakeLife = optOff(il2->fieldOffset(k.cplayer, "m_iFakeLife"));
    o.cplFakeExp = optOff(il2->fieldOffset(k.cplayer, "m_iFakeExp"));
    o.cplFakeMoney = optOff(il2->fieldOffset(k.cplayer, "m_iFakeMoney"));
    o.cplMoney = optOff(il2->fieldOffset(k.cplayer, "m_iTAC_Money"));
    o.cplFakeLevel = optOff(il2->fieldOffset(k.cplayer, "m_iFakeLevel"));
    o.cplStBuyHero = optOff(il2->fieldOffset(k.cplayer, "m_stTACBuyHero"));
    o.cplStWaitHero = optOff(il2->fieldOffset(k.cplayer, "m_stTACWaitHero"));
    o.cplRefreshCost = optOff(il2->fieldOffset(k.cplayer, "refreshCost"));
    o.cplRealPlayerID = optOff(il2->fieldOffset(k.cplayer, "RealPlayerID"));
    o.cplExtraPop = optOff(il2->fieldOffset(k.cplayer, "iExtraPopulation"));

    o.bhStHero = optOff(il2->fieldOffset(k.bh, "stHeroEntity"));
    o.bhCost = optOff(il2->fieldOffset(k.bh, "_iCostMoney"));
    o.bhPos = optOff(il2->fieldOffset(k.bh, "_iPos"));
    o.bhLeft = optOff(il2->fieldOffset(k.bh, "_iLeftCount"));
    o.entConf = optOff(il2->fieldOffset(k.ent, "_iHeroConfID"));
    o.entId = optOff(il2->fieldOffset(k.ent, "_iEntityID"));

    if (k.pool) {
        o.poolGroup = optOff(il2->fieldOffset(k.pool, "m_stHeroKuGroup"));
        o.poolWeights = optOff(il2->fieldOffset(k.pool, "m_mapLevelWeigth"));
        o.poolPlayer = optOff(il2->fieldOffset(k.pool, "_player"));
    }
    if (k.hg) {
        o.hgMapQuality = optOff(il2->fieldOffset(k.hg, "m_mapQualityHeroKu"));
    }
    o.nodeConf = optOff(il2->fieldOffset(k.node, "m_iHeroConfID"));
    o.nodeQuality = optOff(il2->fieldOffset(k.node, "m_iHeroQuality"));
    o.nodeWeight = optOff(il2->fieldOffset(k.node, "m_iWeight"));
    o.nodeCount = optOff(il2->fieldOffset(k.node, "m_iCount"));
    o.nodeInit = optOff(il2->fieldOffset(k.node, "m_iInitCount"));

    struct Req { const char* name; int32_t off; };
    const Req required[] = {
        {"CSoGame.PlayerMgr", o.csoPlayerMgr}, {"CSoGame._vecBuyHero", o.csoVecBuyHero},
        {"CSoGame.m_CurrTurnState", o.csoTurnState}, {"CSoGame._mySeatId", o.csoMySeat},
        {"CSoGame._roomId", o.csoRoomId}, {"CSoGame._battleId", o.csoBattleId},
        {"CSoGame._sceneId", o.csoSceneId}, {"CSoGame._vecWaitHero", o.csoVecWaitHero},
        {"CSoGame._vecBattleGroundHero", o.csoVecBattle},
        {"CPlayerMgr.CSoGame", o.pmCso}, {"CPlayerMgr.m_vecPlayer", o.pmVecPlayer},
        {"CPlayerMgr.m_mirroPlayer", o.pmMirroPlayer},
        {"CPlayer.CSoGame", o.cplCso}, {"CPlayer._heroPool", o.cplHeroPool},
        {"CPlayer.i8ChairId", o.cplChair}, {"CPlayer.iTAC_Level", o.cplLevel},
        {"CPlayer.iTAC_Exp", o.cplExp}, {"CPlayer.m_iPlayerLife", o.cplLife},
        {"CPlayer.m_iFakeLife", o.cplFakeLife}, {"CPlayer.m_iFakeExp", o.cplFakeExp},
        {"CPlayer.m_iFakeMoney", o.cplFakeMoney}, {"CPlayer.m_iTAC_Money", o.cplMoney},
        {"TAC_BuyHero.stHeroEntity", o.bhStHero}, {"TAC_BuyHero._iCostMoney", o.bhCost},
        {"TAC_BuyHero._iPos", o.bhPos}, {"TAC_BuyHero._iLeftCount", o.bhLeft},
        {"TAC_HeroEntity._iHeroConfID", o.entConf}, {"TAC_HeroEntity._iEntityID", o.entId},
        {"CTAC_HeroKuNode.m_iHeroConfID", o.nodeConf}, {"CTAC_HeroKuNode.m_iHeroQuality", o.nodeQuality},
        {"CTAC_HeroKuNode.m_iWeight", o.nodeWeight}, {"CTAC_HeroKuNode.m_iCount", o.nodeCount},
        {"CTAC_HeroKuNode.m_iInitCount", o.nodeInit},
    };
    std::string missingFields;
    for (const auto& r : required) {
        if (r.off < 0) {
            if (!missingFields.empty()) missingFields += ", ";
            missingFields += r.name;
        }
    }
    if (k.pool && o.poolGroup < 0) missingFields += (missingFields.empty() ? "" : ", ") + std::string("CTAC_HeroPool.m_stHeroKuGroup");
    if (k.pool && o.poolWeights < 0) missingFields += (missingFields.empty() ? "" : ", ") + std::string("CTAC_HeroPool.m_mapLevelWeigth");
    if (k.hg && o.hgMapQuality < 0) missingFields += (missingFields.empty() ? "" : ", ") + std::string("CTAC_HeroKuGroup.m_mapQualityHeroKu");

    if (anyMissingClass || !missingFields.empty()) {
        if (missingOut) {
            std::string m;
            if (anyMissingClass) m = missingClasses;
            if (!missingFields.empty()) {
                if (!m.empty()) m += "; ";
                m += "fields:" + missingFields;
            }
            *missingOut = m;
        }
        return false;
    }
    if (missingOut) missingOut->clear();
    return true;
}

bool GameReader::Impl::checkBaselineOffsets(std::string* mismatchOut, std::vector<std::string>& warns) {
    if (!cfg.layout.enforceVerifiedFieldOffsets || cfg.layout.verifiedLiveFieldOffsets.empty()) {
        return true;
    }
    std::vector<std::string> mismatches;
    for (const auto& [group, fields] : cfg.layout.verifiedLiveFieldOffsets) {
        uint64_t targetK = 0;
        bool optionalGroup = false;
        if (group == "CSoGame") targetK = k.sogame;
        else if (group == "CPlayer") targetK = k.cplayer;
        else if (group == "CPlayerMgr") targetK = k.pm;
        else if (group == "TAC_BuyHero") targetK = k.bh;
        else if (group == "TAC_HeroEntity") targetK = k.ent;
        else if (group == "CTAC_HeroKuNode") targetK = k.node;
        else if (group == "CTAC_HeroPool") { targetK = k.pool; optionalGroup = true; }
        else if (group == "CTAC_HeroKuGroup") { targetK = k.hg; optionalGroup = true; }
        else if (group == "HeroShopSlotItemProxy") { targetK = k.heroProxy; optionalGroup = true; }
        else {
            warns.push_back("layout baseline group not mapped, skipped: " + group);
            continue;
        }
        if (!targetK) {
            if (optionalGroup) {
                warns.push_back("layout baseline group skipped (class not cached): " + group);
                continue;
            }
            mismatches.push_back(group + ": class missing");
            continue;
        }
        for (const auto& [fname, expected] : fields) {
            if (fname == "m_iTAC_Money_enc" || fname.empty()) continue;
            const auto live = il2->fieldOffset(targetK, fname);
            if (!live.has_value() || static_cast<int64_t>(*live) != expected) {
                mismatches.push_back(group + "." + fname + ": live=" +
                                     (live.has_value() ? std::to_string(*live) : "null") +
                                     " expected=" + std::to_string(expected));
            }
        }
    }
    if (!mismatches.empty()) {
        std::string joined;
        const size_t n = std::min<size_t>(mismatches.size(), 12);
        for (size_t i = 0; i < n; ++i) {
            if (i) joined += "; ";
            joined += mismatches[i];
        }
        if (mismatches.size() > n) joined += "; (+" + std::to_string(mismatches.size() - n) + " more)";
        if (mismatchOut) *mismatchOut = joined;
        return false;
    }
    return true;
}

bool GameReader::Impl::resolveKeyObj(uint64_t& outKeyObj) {
    outKeyObj = 0;
    const uint64_t slotVa = gaBase + cfg.layout.decryptKeySlotRva;
    uint64_t kd = 0;
    if (!backend.read(slotVa, &kd, sizeof(kd)) || !drv::isAlignedUserPtr(kd)) return false;
    uint64_t sf = 0;
    const uint64_t sfPtrAddr = kd + (il2Off.klassStaticFields ? il2Off.klassStaticFields : 0xB8);
    if (!backend.read(sfPtrAddr, &sf, sizeof(sf)) || !drv::isAlignedUserPtr(sf)) return false;
    uint64_t keyObj = 0;
    if (!backend.read(sf, &keyObj, sizeof(keyObj)) || !drv::isAlignedUserPtr(keyObj)) return false;
    keyObjVa = keyObj;
    outKeyObj = keyObj;
    return true;
}

namespace {

bool walkPtrMapRaw(const uint8_t* raw, size_t rawLen, uint64_t ml, int32_t cnt, int32_t head,
                   std::vector<std::pair<int32_t, uint64_t>>& out) {
    out.clear();
    if (!raw || ml == 0 || ml > 500000 || cnt < 0 || head < 0 || rawLen < ml * 0x20) return false;
    if (cnt == 0) return true;
    std::vector<uint8_t> seen(static_cast<size_t>(ml), 0);
    int64_t idx = head;
    while (out.size() < static_cast<size_t>(cnt)) {
        if (idx < 0 || static_cast<uint64_t>(idx) >= ml) return false;
        const size_t u = static_cast<size_t>(idx);
        if (seen[u]) return false;
        seen[u] = 1;
        const uint8_t* e = raw + u * 0x20;
        out.emplace_back(rdPod<int32_t>(e, 0x20, 0x00), rdPod<uint64_t>(e, 0x20, 0x10));
        const int32_t next = rdPod<int32_t>(e, 0x20, 0x0C);
        if (next == -1) break;
        idx = next;
    }
    if (out.size() != static_cast<size_t>(cnt)) { out.clear(); return false; }
    return true;
}

} // namespace

// Steady-state critical pass: at most 5 batched scatter hops over small blocks along verified chain.
// R1: CSoGame body + PlayerMgr body (when expectedPm known) + M/X pair
// R2: m_vecPlayer hdr + m_mirroPlayer hdr + _vecBuyHero list hdr
// R3: m_vecPlayer maxLength + _vecBuyHero items block
// R4: m_vecPlayer entries + shop TAC_BuyHero bodies
// R5: local CPlayer body + shop TAC_HeroEntity bodies
bool GameReader::Impl::readCritical(uint64_t targetCso, uint64_t expectedPm, CorePass& cp) {
    cp = CorePass{};
    cp.csoVa = targetCso;
    if (!drv::isAlignedUserPtr(targetCso)) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame VA not an aligned user pointer";
        return false;
    }

    const bool keyCachedAtEntry = (keyObjVa != 0);
    if (keyObjVa == 0) {
        uint64_t ko = 0;
        if (!resolveKeyObj(ko)) {
            cp.failReason = "decrypt key object pointer chain unavailable";
            return false;
        }
    }

    const size_t csoSz = csoBodySize();
    const size_t pmSz = pmBodySize();
    const size_t bhSz = bhBodySize();
    const size_t entSz = entBodySize();
    const size_t lcSz = localCplSize();

    Batch b1;
    const size_t csoI = b1.add(targetCso, csoSz);
    const size_t pmI = expectedPm ? b1.add(expectedPm, pmSz) : kBadIdx;
    const size_t mxI = b1.add(keyObjVa + 0x18, 8);
    if (!b1.run(backend)) {
        cp.transportFail = true;
        cp.failReason = "scatter transport failure at CSoGame/key read";
        return false;
    }
    if (!b1.ok(csoI)) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame body read failed (object unmapped/freed)";
        return false;
    }

    const uint8_t* cb = b1.ptr(csoI);
    cp.kc = rdPod<uint64_t>(cb, b1.len(csoI), 0);
    il2->ensureKlasses({cp.kc}, false);
    const auto* csoCi = il2->classInfo(cp.kc);
    if (!csoCi || !csoCi->headerValid || !isCsoSubclass(cp.kc)) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame klass no longer inherits CSoGame (released/reused object)";
        return false;
    }
    cp.csoClassName = csoCi->name;

    auto csoU64 = [&](int32_t off) -> uint64_t {
        return (off >= 0) ? rdPod<uint64_t>(cb, b1.len(csoI), static_cast<size_t>(off)) : 0ULL;
    };
    auto csoI32 = [&](int32_t off) -> int32_t {
        return (off >= 0) ? rdPod<int32_t>(cb, b1.len(csoI), static_cast<size_t>(off)) : 0;
    };
    cp.pmVa = csoU64(o.csoPlayerMgr);
    cp.vb = csoU64(o.csoVecBuyHero);
    cp.mySeatId = csoI32(o.csoMySeat);
    cp.turnState = csoI32(o.csoTurnState);
    cp.sceneId = csoI32(o.csoSceneId);
    cp.gameStartTime = (o.csoGameStartTime >= 0) ? csoI32(o.csoGameStartTime) : 0;
    cp.roomStrObj = csoU64(o.csoRoomId);
    cp.battleStrObj = csoU64(o.csoBattleId);

    if (!drv::isAlignedUserPtr(cp.pmVa)) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame.PlayerMgr pointer invalid";
        return false;
    }
    if (expectedPm != 0 && cp.pmVa != expectedPm) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame.PlayerMgr pointer changed (root replaced)";
        return false;
    }
    if (!drv::isAlignedUserPtr(cp.vb)) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame._vecBuyHero list pointer invalid";
        return false;
    }
    if (cp.mySeatId < 0 || cp.mySeatId > 7) {
        cp.rootStructuralFail = true;
        cp.failReason = "CSoGame._mySeatId outside [0,7]";
        return false;
    }

    std::vector<uint8_t> pmBuf;
    if (pmI != kBadIdx) {
        if (!b1.ok(pmI)) {
            cp.rootStructuralFail = true;
            cp.failReason = "PlayerMgr body read failed";
            return false;
        }
        b1.copyOut(pmI, pmBuf);
    } else {
        Batch bp;
        const size_t pi0 = bp.add(cp.pmVa, pmSz);
        if (!bp.run(backend)) {
            cp.transportFail = true;
            cp.failReason = "scatter transport failure reading PlayerMgr";
            return false;
        }
        if (!bp.ok(pi0)) {
            cp.rootStructuralFail = true;
            cp.failReason = "PlayerMgr body read failed";
            return false;
        }
        bp.copyOut(pi0, pmBuf);
    }

    const uint64_t pmKlass = rdPod<uint64_t>(pmBuf.data(), pmBuf.size(), 0);
    il2->ensureKlasses({pmKlass}, false);
    const auto* pmCi = il2->classInfo(pmKlass);
    const bool pmKlassOk = (pmKlass == k.pm) ||
                           (pmCi && pmCi->headerValid && pmCi->name == "CPlayerMgr") ||
                           (k.pm && il2->isSubclassOf(pmKlass, k.pm));
    if (!pmKlassOk) {
        cp.rootStructuralFail = true;
        cp.failReason = "PlayerMgr object klass mismatch";
        return false;
    }
    if (rdPod<uint64_t>(pmBuf.data(), pmBuf.size(), static_cast<size_t>(o.pmCso)) != targetCso) {
        cp.rootStructuralFail = true;
        cp.failReason = "CPlayerMgr.CSoGame back-pointer mismatch";
        return false;
    }
    const uint64_t mvp = rdPod<uint64_t>(pmBuf.data(), pmBuf.size(), static_cast<size_t>(o.pmVecPlayer));
    const uint64_t mmp = rdPod<uint64_t>(pmBuf.data(), pmBuf.size(), static_cast<size_t>(o.pmMirroPlayer));
    if (!drv::isAlignedUserPtr(mvp)) {
        cp.rootStructuralFail = true;
        cp.failReason = "CPlayerMgr.m_vecPlayer map object pointer invalid";
        return false;
    }

    if (!b1.ok(mxI)) {
        keyObjVa = 0;
        uint64_t ko = 0;
        if (!resolveKeyObj(ko)) {
            cp.failReason = "decrypt M/X pair unreadable and key chain refresh failed";
            return false;
        }
        uint8_t mxBuf[8]{};
        if (!backend.read(keyObjVa + 0x18, mxBuf, sizeof(mxBuf))) {
            cp.failReason = "decrypt M/X re-read failed";
            return false;
        }
        cp.M = rdPod<uint32_t>(mxBuf, 8, 0);
        cp.X = rdPod<uint32_t>(mxBuf, 8, 4);
    } else {
        cp.M = b1.get<uint32_t>(mxI, 0);
        cp.X = b1.get<uint32_t>(mxI, 4);
    }

    // R2: map/list headers
    Batch b2;
    const size_t mvpH = b2.add(mvp, 0x60);
    const size_t mmpH = drv::isAlignedUserPtr(mmp) ? b2.add(mmp, 0x60) : kBadIdx;
    const size_t vbH = b2.add(cp.vb, 0x40);
    if (!b2.run(backend)) {
        cp.transportFail = true;
        cp.failReason = "scatter transport failure reading map/list headers";
        return false;
    }
    if (!b2.ok(mvpH)) {
        cp.rootStructuralFail = true;
        cp.failReason = "m_vecPlayer header unreadable";
        return false;
    }
    if (mmpH != kBadIdx && b2.ok(mmpH)) {
        const int32_t mc = b2.get<int32_t>(mmpH, 0x40);
        cp.mirrorPlayerCount = (mc >= 0 && mc <= 4096) ? mc : -1;
    } else {
        cp.mirrorPlayerCount = -1;
    }

    const uint64_t arrMvp = b2.get<uint64_t>(mvpH, 0x10);
    const int32_t cntMvp = b2.get<int32_t>(mvpH, 0x40);
    const int32_t headMvp = b2.get<int32_t>(mvpH, 0x50);
    if (cntMvp <= 0 || cntMvp > 64 || headMvp < 0 || !drv::isAlignedUserPtr(arrMvp)) {
        cp.rootStructuralFail = true;
        cp.failReason = "m_vecPlayer header fields invalid (count/head/entries)";
        return false;
    }

    bool listLayoutOk = b2.ok(vbH);
    int32_t shopSize = -1;
    uint64_t shopItems = 0;
    if (listLayoutOk) {
        const uint64_t lk = b2.get<uint64_t>(vbH, 0);
        auto lit = listLayoutCache.find(lk);
        if (lit == listLayoutCache.end()) {
            auto io = il2->fieldOffset(lk, "_items");
            if (!io) io = il2->fieldOffset(lk, "items");
            auto so = il2->fieldOffset(lk, "_size");
            if (!so) so = il2->fieldOffset(lk, "size");
            lit = listLayoutCache.emplace(lk, std::make_pair(optOff(io), optOff(so))).first;
        }
        const int32_t itemsOff = lit->second.first;
        const int32_t sizeOff = lit->second.second;
        if (itemsOff < 0 || sizeOff < 0 || static_cast<size_t>(itemsOff) + 8 > 0x40 ||
            static_cast<size_t>(sizeOff) + 4 > 0x40) {
            listLayoutOk = false;
        } else {
            shopItems = b2.get<uint64_t>(vbH, static_cast<size_t>(itemsOff));
            shopSize = b2.get<int32_t>(vbH, static_cast<size_t>(sizeOff));
            if (shopSize < 0 || shopSize > 32) listLayoutOk = false;
            if (shopSize > 0 && !drv::isAlignedUserPtr(shopItems)) listLayoutOk = false;
        }
    }
    cp.rawShopSize = listLayoutOk ? shopSize : -1;

    // R3: map maxLength and (when size>0) list items array header+elements contiguous block
    Batch b3;
    const size_t mMlI = b3.add(arrMvp + 0x18, 8);
    const size_t listArrI = (listLayoutOk && shopSize > 0) ? b3.add(shopItems + 0x18, 8 + static_cast<size_t>(shopSize) * 8) : kBadIdx;
    if (!b3.run(backend)) {
        cp.transportFail = true;
        cp.failReason = "scatter transport failure reading container sizes";
        return false;
    }
    if (!b3.ok(mMlI)) {
        cp.rootStructuralFail = true;
        cp.failReason = "m_vecPlayer entries array length unreadable";
        return false;
    }
    const uint64_t mlMvp = b3.get<uint64_t>(mMlI, 0);
    if (mlMvp == 0 || mlMvp > 250 || mlMvp < static_cast<uint64_t>(cntMvp)) {
        cp.rootStructuralFail = true;
        cp.failReason = "m_vecPlayer entries maxLength out of plausible bounds";
        return false;
    }

    std::vector<uint64_t> listElems;
    bool shopMetaOk = listLayoutOk;
    std::string shopWhy = listLayoutOk ? "" : "shop _vecBuyHero list header/layout invalid";
    if (listLayoutOk && shopSize > 0) {
        if (listArrI == kBadIdx || !b3.ok(listArrI)) {
            shopMetaOk = false;
            shopWhy = "shop _vecBuyHero items array unreadable";
        } else {
            const uint64_t mlList = b3.get<uint64_t>(listArrI, 0);
            if (mlList < static_cast<uint64_t>(shopSize) || mlList > 65536ULL) {
                shopMetaOk = false;
                shopWhy = "shop _vecBuyHero items maxLength mismatch";
            } else {
                listElems.reserve(static_cast<size_t>(shopSize));
                for (int32_t j = 0; j < shopSize; ++j) {
                    listElems.push_back(b3.get<uint64_t>(listArrI, 8 + static_cast<size_t>(j) * 8));
                }
            }
        }
    }

    // R4: m_vecPlayer entries + shop TAC_BuyHero bodies
    Batch b4;
    const size_t mEntI = b4.add(arrMvp + 0x20, static_cast<size_t>(mlMvp) * 0x20);
    std::vector<int> bhB4(listElems.size(), -1);
    if (shopMetaOk) {
        for (size_t j = 0; j < listElems.size(); ++j) {
            if (drv::isAlignedUserPtr(listElems[j])) {
                bhB4[j] = static_cast<int>(b4.add(listElems[j], bhSz));
            }
        }
    }
    if (!b4.run(backend)) {
        cp.transportFail = true;
        cp.failReason = "scatter transport failure reading player map/shop bodies";
        return false;
    }
    if (!b4.ok(mEntI) || !walkPtrMapRaw(b4.ptr(mEntI), b4.len(mEntI), mlMvp, cntMvp, headMvp, cp.playerPairs)) {
        cp.rootStructuralFail = true;
        cp.failReason = "m_vecPlayer linked-list traversal failed (cycle/count/out-of-bounds)";
        return false;
    }
    cp.mVecPlayerCount = cntMvp;

    int seatMatches = 0;
    for (const auto& [kSeat, vp] : cp.playerPairs) {
        if (kSeat == cp.mySeatId) {
            ++seatMatches;
            cp.localCplVa = vp;
        }
    }
    if (seatMatches != 1 || !drv::isAlignedUserPtr(cp.localCplVa)) {
        cp.rootStructuralFail = true;
        cp.failReason = "m_vecPlayer lacks unique CPlayer key matching _mySeatId";
        return false;
    }

    struct BhRow {
        int origIndex = 0;
        uint64_t bhAddr = 0;
        int32_t iPos = 0, cost = 0, left = 0;
        uint64_t st = 0;
    };
    std::vector<BhRow> bhRows;
    std::vector<uint64_t> bhKlassVec;
    for (size_t j = 0; j < bhB4.size(); ++j) {
        const int bi = bhB4[j];
        if (bi >= 0 && b4.ok(static_cast<size_t>(bi))) {
            const uint64_t bk = b4.get<uint64_t>(static_cast<size_t>(bi), 0);
            if (drv::isUserVa(bk)) bhKlassVec.push_back(bk);
        }
    }
    if (!bhKlassVec.empty()) il2->ensureKlasses(bhKlassVec, false);

    if (shopMetaOk) {
        for (size_t j = 0; j < listElems.size(); ++j) {
            const int bi = bhB4[j];
            if (bi < 0 || !b4.ok(static_cast<size_t>(bi))) {
                shopMetaOk = false;
                shopWhy = "shop TAC_BuyHero list element null or body unreadable";
                break;
            }
            const uint8_t* bb = b4.ptr(static_cast<size_t>(bi));
            const uint64_t bk = rdPod<uint64_t>(bb, b4.len(static_cast<size_t>(bi)), 0);
            if (!isBhKlass(bk)) {
                shopMetaOk = false;
                shopWhy = "shop item object klass is not TAC_BuyHero";
                break;
            }
            BhRow r;
            r.origIndex = static_cast<int>(j);
            r.bhAddr = listElems[j];
            r.st = rdPod<uint64_t>(bb, b4.len(static_cast<size_t>(bi)), static_cast<size_t>(o.bhStHero));
            r.cost = rdPod<int32_t>(bb, b4.len(static_cast<size_t>(bi)), static_cast<size_t>(o.bhCost));
            r.iPos = rdPod<int32_t>(bb, b4.len(static_cast<size_t>(bi)), static_cast<size_t>(o.bhPos));
            r.left = rdPod<int32_t>(bb, b4.len(static_cast<size_t>(bi)), static_cast<size_t>(o.bhLeft));
            if (!drv::isAlignedUserPtr(r.st)) {
                shopMetaOk = false;
                shopWhy = "shop TAC_BuyHero stHeroEntity pointer invalid";
                break;
            }
            bhRows.push_back(r);
        }
    }

    // R5: local CPlayer body + shop entity bodies
    Batch b5;
    const size_t lcI = b5.add(cp.localCplVa, lcSz);
    std::vector<int> entB5(bhRows.size(), -1);
    for (size_t j = 0; j < bhRows.size(); ++j) {
        entB5[j] = static_cast<int>(b5.add(bhRows[j].st, entSz));
    }
    if (!b5.run(backend)) {
        cp.transportFail = true;
        cp.failReason = "scatter transport failure reading local CPlayer/entities";
        return false;
    }
    if (!b5.ok(lcI)) {
        cp.rootStructuralFail = true;
        cp.failReason = "local CPlayer body unreadable";
        return false;
    }
    b5.copyOut(lcI, cp.localCplBody);
    const auto hasCpl = [&](int32_t off, size_t n) {
        return off >= 0 && static_cast<size_t>(off) <= cp.localCplBody.size() &&
               n <= cp.localCplBody.size() - static_cast<size_t>(off);
    };
    const uint64_t lcKlass = rdPod<uint64_t>(cp.localCplBody.data(), cp.localCplBody.size(), 0);
    il2->ensureKlasses({lcKlass}, false);
    if (!isCplSubclass(lcKlass)) {
        cp.rootStructuralFail = true;
        cp.failReason = "local m_vecPlayer object klass is not CPlayer";
        return false;
    }
    const int16_t chair = hasCpl(o.cplChair, 2)
                              ? rdPod<int16_t>(cp.localCplBody.data(), cp.localCplBody.size(), static_cast<size_t>(o.cplChair))
                              : static_cast<int16_t>(-1);
    if (chair != cp.mySeatId) {
        cp.rootStructuralFail = true;
        cp.failReason = "local CPlayer.i8ChairId != CSoGame._mySeatId";
        return false;
    }
    if (!hasCpl(o.cplCso, 8) ||
        rdPod<uint64_t>(cp.localCplBody.data(), cp.localCplBody.size(), static_cast<size_t>(o.cplCso)) != targetCso) {
        cp.rootStructuralFail = true;
        cp.failReason = "local CPlayer.CSoGame back-pointer mismatch";
        return false;
    }
    cp.rootValid = true; // all structural root identity checks passed
    cp.heroPoolVa = hasCpl(o.cplHeroPool, 8)
                        ? rdPod<uint64_t>(cp.localCplBody.data(), cp.localCplBody.size(), static_cast<size_t>(o.cplHeroPool))
                        : 0;

    bool shopEntOk = shopMetaOk;
    std::vector<uint64_t> entKlassVec;
    for (int bi : entB5) {
        if (bi >= 0 && b5.ok(static_cast<size_t>(bi))) {
            const uint64_t ek = b5.get<uint64_t>(static_cast<size_t>(bi), 0);
            if (drv::isUserVa(ek)) entKlassVec.push_back(ek);
        }
    }
    if (!entKlassVec.empty()) il2->ensureKlasses(entKlassVec, false);

    cp.shop.clear();
    if (shopEntOk) {
        for (size_t j = 0; j < bhRows.size(); ++j) {
            const int bi = entB5[j];
            if (bi < 0 || !b5.ok(static_cast<size_t>(bi))) {
                shopEntOk = false;
                shopWhy = "shop TAC_HeroEntity body unreadable";
                break;
            }
            const uint8_t* eb = b5.ptr(static_cast<size_t>(bi));
            const size_t en = b5.len(static_cast<size_t>(bi));
            if (!isEntKlass(rdPod<uint64_t>(eb, en, 0))) {
                shopEntOk = false;
                shopWhy = "shop TAC_HeroEntity klass mismatch";
                break;
            }
            const BhRow& r = bhRows[j];
            ShopSlot s;
            s.index = r.origIndex;
            s.iPos = r.iPos;
            s.cost = r.cost;
            s.leftCount = r.left;
            s.bhAddr = r.bhAddr;
            s.definitionId = static_cast<int64_t>(rdPod<int32_t>(eb, en, static_cast<size_t>(o.entConf)));
            s.entityId = rdPod<int32_t>(eb, en, static_cast<size_t>(o.entId));
            s.occupied = (s.definitionId != 0 && s.cost >= 0);
            s.sold = false;
            cp.shop.push_back(s);
        }
    }
    if (!shopEntOk) cp.shop.clear();
    std::sort(cp.shop.begin(), cp.shop.end(), [](const ShopSlot& a, const ShopSlot& b) {
        if (a.iPos != b.iPos) return a.iPos < b.iPos;
        return a.index < b.index;
    });
    cp.shopOk = shopEntOk;

    auto evalCrypto = [&](CorePass& dst, std::string& why) -> bool {
        if (!hasCpl(o.cplLevel, 4) || !hasCpl(o.cplExp, 4) || !hasCpl(o.cplLife, 4) ||
            !hasCpl(o.cplMoney, 4) || !hasCpl(o.cplFakeMoney, 4)) {
            why = "local CPlayer economy FieldInfo offsets outside readable body";
            dst.cryptoRemaindersOk = false;
            return false;
        }
        auto u32at = [&](int32_t off) -> uint32_t {
            return rdPod<uint32_t>(dst.localCplBody.data(), dst.localCplBody.size(), static_cast<size_t>(off));
        };
        int32_t lv = 0, ex = 0, lf = 0, mn = 0;
        int64_t rLv = -1, rEx = -1, rLf = -1, rMn = -1;
        const bool okLv = decWrapperU32(u32at(o.cplLevel), dst.M, dst.X, lv, rLv);
        const bool okEx = decWrapperU32(u32at(o.cplExp), dst.M, dst.X, ex, rEx);
        const bool okLf = decWrapperU32(u32at(o.cplLife), dst.M, dst.X, lf, rLf);
        const bool okMn = decWrapperU32(u32at(o.cplMoney), dst.M, dst.X, mn, rMn);
        dst.level = lv;
        dst.exp = ex;
        dst.hp = lf;
        dst.gold = mn;
        dst.goldMirror = rdPod<int32_t>(dst.localCplBody.data(), dst.localCplBody.size(), static_cast<size_t>(o.cplFakeMoney));
        dst.expMirror = hasCpl(o.cplFakeExp, 4)
                            ? rdPod<int32_t>(dst.localCplBody.data(), dst.localCplBody.size(), static_cast<size_t>(o.cplFakeExp))
                            : 0;
        dst.lifeMirror = hasCpl(o.cplFakeLife, 4)
                             ? rdPod<int32_t>(dst.localCplBody.data(), dst.localCplBody.size(), static_cast<size_t>(o.cplFakeLife))
                             : 0;
        dst.levelMirror = hasCpl(o.cplFakeLevel, 4)
                              ? rdPod<int32_t>(dst.localCplBody.data(), dst.localCplBody.size(), static_cast<size_t>(o.cplFakeLevel))
                              : -1;
        dst.goldMirrorMatch = (mn == dst.goldMirror);
        dst.expMirrorMatch = (ex == dst.expMirror);
        dst.lifeMirrorMatch = (lf == dst.lifeMirror);

        const bool divOk = okLv && okEx && okLf && okMn && dst.M != 0 &&
                           rLv == 0 && rEx == 0 && rLf == 0 && rMn == 0;
        const bool sane = (lv >= 1 && lv <= 30) && (ex >= 0 && ex <= 1000000) &&
                          (lf >= -100 && lf <= 10000) && (mn >= 0 && mn <= 10000000);
        dst.cryptoRemaindersOk = divOk && sane;
        if (!divOk) {
            why = "crypto remainder non-zero or M==0 (level/exp/life/money)";
            return false;
        }
        if (!sane) {
            why = "decrypted economy outside plausible value range";
            return false;
        }
        if (!dst.goldMirrorMatch) {
            why = "gold mirror mismatch (decrypted money != m_iFakeMoney)";
            return false;
        }
        return true;
    };

    std::string cryptoWhy;
    bool cryptoHard = evalCrypto(cp, cryptoWhy);
    if (!cryptoHard && !cp.cryptoRemaindersOk && keyCachedAtEntry) {
        // Cached key object may have rotated: re-resolve chain once and re-read M/X + local body.
        keyObjVa = 0;
        uint64_t ko = 0;
        if (resolveKeyObj(ko)) {
            Batch rb;
            const size_t rMx = rb.add(keyObjVa + 0x18, 8);
            const size_t rLc = rb.add(cp.localCplVa, lcSz);
            if (rb.run(backend) && rb.ok(rMx) && rb.ok(rLc)) {
                cp.M = rb.get<uint32_t>(rMx, 0);
                cp.X = rb.get<uint32_t>(rMx, 4);
                rb.copyOut(rLc, cp.localCplBody);
                const uint64_t lk2 = rdPod<uint64_t>(cp.localCplBody.data(), cp.localCplBody.size(), 0);
                il2->ensureKlasses({lk2}, false);
                const int16_t ch2 = hasCpl(o.cplChair, 2)
                                        ? rdPod<int16_t>(cp.localCplBody.data(), cp.localCplBody.size(), static_cast<size_t>(o.cplChair))
                                        : static_cast<int16_t>(-1);
                const uint64_t back2 = hasCpl(o.cplCso, 8)
                                           ? rdPod<uint64_t>(cp.localCplBody.data(), cp.localCplBody.size(), static_cast<size_t>(o.cplCso))
                                           : 0;
                if (!isCplSubclass(lk2) || ch2 != cp.mySeatId || back2 != targetCso) {
                    cp.rootValid = false;
                    cp.rootStructuralFail = true;
                    cp.okForRead = false;
                    cp.failReason = "local CPlayer identity changed during key refresh";
                    return false;
                }
                cp.heroPoolVa = hasCpl(o.cplHeroPool, 8)
                                    ? rdPod<uint64_t>(cp.localCplBody.data(), cp.localCplBody.size(), static_cast<size_t>(o.cplHeroPool))
                                    : 0;
                cryptoHard = evalCrypto(cp, cryptoWhy);
            }
        }
    }

    cp.okForRead = cp.rootValid && cp.shopOk && cryptoHard;
    if (!cp.okForRead) cp.failReason = !cryptoHard ? cryptoWhy : shopWhy;
    if (cp.okForRead) cp.failReason.clear();
    return cp.okForRead;
}

bool GameReader::Impl::tryVerifyCandidates(const std::vector<uint64_t>& cands, uint64_t& outCso, uint64_t& outPm) {
    std::vector<uint64_t> uniq;
    uniq.reserve(std::min<size_t>(cands.size(), 512));
    std::unordered_set<uint64_t> seen;
    for (uint64_t c : cands) {
        if (!drv::isAlignedUserPtr(c)) continue;
        if (!seen.insert(c).second) continue;
        uniq.push_back(c);
        if (uniq.size() >= 512) break;
    }
    if (uniq.empty()) return false;

    const size_t preSz = coverSize({o.csoPlayerMgr, o.csoMySeat}, 8, 0x170, csoBodySize());
    Batch b;
    for (uint64_t c : uniq) b.add(c, preSz);
    if (!b.run(backend)) return false;

    std::vector<uint64_t> kcs;
    for (size_t i = 0; i < uniq.size(); ++i) {
        if (b.ok(i)) {
            const uint64_t kc = b.get<uint64_t>(i, 0);
            if (drv::isUserVa(kc)) kcs.push_back(kc);
        }
    }
    if (kcs.empty()) return false;
    il2->ensureKlasses(kcs, false);

    std::vector<uint64_t> plausible;
    for (size_t i = 0; i < uniq.size(); ++i) {
        if (!b.ok(i)) continue;
        const uint64_t kc = b.get<uint64_t>(i, 0);
        if (!isCsoSubclass(kc)) continue;
        const int32_t seat = b.get<int32_t>(i, static_cast<size_t>(o.csoMySeat));
        const uint64_t pm = b.get<uint64_t>(i, static_cast<size_t>(o.csoPlayerMgr));
        if (seat < 0 || seat > 7 || !drv::isAlignedUserPtr(pm)) continue;
        plausible.push_back(uniq[i]);
        if (plausible.size() >= 32) break;
    }

    uint64_t fallbackCso = 0, fallbackPm = 0;
    for (uint64_t c : plausible) {
        CorePass cp;
        readCritical(c, 0, cp);
        if (!cp.rootValid) continue;
        if (cp.okForRead) {
            outCso = c;
            outPm = cp.pmVa;
            return true;
        }
        if (!fallbackCso) {
            fallbackCso = c;
            fallbackPm = cp.pmVa;
        }
    }
    if (fallbackCso) {
        outCso = fallbackCso;
        outPm = fallbackPm;
        return true;
    }
    return false;
}

bool GameReader::Impl::validateCachedRootsFast() {
    if (!rootsValid || !csoVa || !pmVa || !il2) return false;
    CorePass cp;
    return readCritical(csoVa, pmVa, cp) && cp.rootValid;
}

bool GameReader::Impl::rebindMetadataAfterIdentityChange() {
    drv::ProcessIdentity pi{};
    if (!backend.processIdentity(pi) || pi.pid != ident.pid || pi.gameAssemblyBase == 0 || pi.cr3 == 0) {
        err = "metadata rebind: live process identity unavailable or PID changed";
        return false;
    }
    if (!backend.isOpen() && !backend.open()) {
        err = "metadata rebind: backend.open failed";
        return false;
    }
    if (!backend.attach(pi.pid, 0)) {
        err = "metadata rebind: backend.attach failed";
        return false;
    }
    il2 = std::make_unique<il2cpp::Il2CppRuntime>(backend, il2Off);
    if (!il2->bind(pi.gameAssemblyBase, pi.gameAssemblySize)) {
        err = "metadata rebind: il2cpp anchors verification failed";
        metaReady = false;
        return false;
    }
    if (!il2->loadClassCache(65536) || il2->cachedClassCount() == 0) {
        err = "metadata rebind: loadClassCache failed or empty";
        metaReady = false;
        return false;
    }
    gaBase = pi.gameAssemblyBase;
    gaSize = pi.gameAssemblySize;
    ident = pi;
    std::string missing;
    if (!resolveKlassesAndOffsets(&missing)) {
        err = "metadata rebind: required metadata missing: " + missing;
        layoutVerifiedFlag = false;
        metaReady = false;
        return false;
    }
    std::vector<std::string> bWarns;
    std::string mismatch;
    if (!checkBaselineOffsets(&mismatch, bWarns)) {
        err = "metadata rebind: layout baseline mismatch (ADR-008): " + mismatch;
        layoutVerifiedFlag = false;
        metaReady = false;
        return false;
    }
    layoutVerifiedFlag = true;
    resetMatchCaches();
    rootsInvalidatedReason.clear();
    needRebindMetadata = false;
    metaReady = true;
    lastRediscoverAttemptMs = 0;
    err.clear();
    return true;
}

namespace {

struct BfsNode {
    uint64_t va = 0, klass = 0;
    int depth = 0;
};

size_t bfsBodySize(const il2cpp::ClassInfo* ci) noexcept {
    int32_t sz = (ci && ci->instanceSize > 0) ? ci->instanceSize : 0x40;
    if (sz < 0x20) sz = 0x20;
    if (sz > 0x400) sz = 0x400;
    return static_cast<size_t>(sz);
}

int staticSourcePrio(const std::string& name) noexcept {
    if (name == "ChessModelManager" || name == "ModelManager") return 0;
    if (name.find("Manager") != std::string::npos || name.find("Model") != std::string::npos ||
        name.find("Instance") != std::string::npos || name.find("instance") != std::string::npos ||
        name.find("Holder") != std::string::npos || name.find("Root") != std::string::npos) {
        return 1;
    }
    return 2;
}

} // namespace

// Bounded BFS root discovery. sceneEpoch is NOT incremented here when populating previously uncached or
// already-invalidated roots (unified sceneEpoch rule); sceneEpoch only moves on invalidation or direct swap.
bool GameReader::discoverRoots(bool force) {
    auto& im = *impl_;
    im.err.clear();
    if (!im.bound || !im.metaReady || !im.il2) {
        im.err = "discoverRoots: process not bound or metadata not ready";
        return false;
    }
    if (im.needRebindMetadata) {
        if (!im.rebindMetadataAfterIdentityChange()) return false;
    }

    if (hasCachedRoots()) {
        if (!force) return true;
        if (im.validateCachedRootsFast()) return true;
        im.invalidateRoots("cached roots failed fast validation on forced discoverRoots");
    }

    const uint64_t nowMs = drv::steadyNowMs();
    if (!force && im.lastRediscoverAttemptMs != 0 &&
        nowMs >= im.lastRediscoverAttemptMs &&
        (nowMs - im.lastRediscoverAttemptMs) < im.cfg.rootRediscoverCooldownMs) {
        return false; // cooldown active: zero BFS / zero memory reads
    }
    im.lastRediscoverAttemptMs = nowMs;

    // O(1) static singleton fast chains before bounded BFS (placed after cooldown gate so cooldown
    // keeps zero-IO guarantee). Candidates pass through the exact same tryVerifyCandidates strict root
    // gate; any unresolved hop or verification failure falls through to the bounded BFS below.
    {
        auto staticSlotObj = [&](const char* clsName, const char* fieldName, uint64_t& outObj) -> bool {
            outObj = 0;
            const uint64_t kk = im.il2->findClass(clsName, "", 1);
            if (!kk) return false;
            auto slot = im.il2->staticFieldAddress(kk, fieldName);
            if (!slot || !drv::isUserVa(*slot)) return false;
            uint64_t v = 0;
            if (!im.backend.read(*slot, &v, sizeof(v)) || !drv::isUserVa(v)) return false;
            outObj = v;
            return true;
        };
        auto instFieldObj = [&](uint64_t obj, const char* fieldName, uint64_t& outObj) -> bool {
            outObj = 0;
            if (!drv::isUserVa(obj)) return false;
            uint64_t klass = 0;
            if (!im.backend.read(obj, &klass, sizeof(klass)) || !drv::isUserVa(klass)) return false;
            const auto* ci = im.il2->classInfo(klass);
            if (!ci || !ci->headerValid) return false;
            auto off = im.il2->fieldOffset(klass, fieldName);
            if (!off || *off < 0 || static_cast<uint64_t>(*off) > 0x100000ULL) return false;
            uint64_t v = 0;
            if (!im.backend.read(obj + static_cast<uint64_t>(*off), &v, sizeof(v)) || !drv::isUserVa(v)) return false;
            outObj = v;
            return true;
        };

        std::vector<uint64_t> fastCands;
        uint64_t aObj = 0, wObj = 0, csoA = 0;
        if (staticSlotObj("LockStepCoroutineAdapter", "ms_instance", aObj) &&
            instFieldObj(aObj, "_World", wObj) &&
            instFieldObj(wObj, "CSoGame", csoA)) {
            fastCands.push_back(csoA);
        }
        uint64_t cmmO = 0, gmO = 0, stO = 0, csoB = 0;
        if (staticSlotObj("ChessModelManager", "_Instance", cmmO) &&
            instFieldObj(cmmO, "_guideMissionModel", gmO) &&
            instFieldObj(gmO, "cPlayerGameStatistics", stO) &&
            instFieldObj(stO, "CSoGame", csoB)) {
            fastCands.push_back(csoB);
        }
        uint64_t tlO = 0, enO = 0, twO = 0, csoC = 0;
        if (staticSlotObj("TeamLeaderSoGame", "m_instance", tlO) &&
            instFieldObj(tlO, "m_enemyLogicPlayer", enO) &&
            instFieldObj(enO, "m_world", twO) &&
            instFieldObj(twO, "CSoGame", csoC)) {
            fastCands.push_back(csoC);
        }
        uint64_t scO = 0, atkO = 0, swO = 0, csoD = 0;
        if (staticSlotObj("SkillCalculator", "_ins", scO) &&
            instFieldObj(scO, "atkUnit", atkO) &&
            instFieldObj(atkO, "World", swO) &&
            instFieldObj(swO, "CSoGame", csoD)) {
            fastCands.push_back(csoD);
        }

        if (!fastCands.empty()) {
            uint64_t fcCso = 0, fcPm = 0;
            if (im.tryVerifyCandidates(fastCands, fcCso, fcPm)) {
                im.csoVa = fcCso;
                im.pmVa = fcPm;
                im.localCplVa = 0;
                im.heroPoolVa = 0;
                im.rootsValid = true;
                im.rootsInvalidatedReason.clear();
                im.err.clear();
                return true;
            }
        }
    }

    const uint64_t tStart = nowMs;
    const uint64_t budgetMs = im.cfg.rootDiscoveryTimeBudgetMs;
    auto timeUp = [&]() -> bool {
        return budgetMs > 0 && drv::steadyNowMs() - tStart >= budgetMs;
    };
    const size_t maxObjects = std::max<size_t>(1, static_cast<size_t>(im.cfg.rootDiscoveryMaxObjects));

    // Fresh per-discovery candidate buckets (root VAs themselves are populated only on strict verification).
    im.buyHeroViewCandidates.clear();
    im.bottomMenuCandidates.clear();
    im.coinViewCandidates.clear();
    im.heroProxyCandidates.clear();

    std::vector<uint64_t> csoDirectCands, csoBackCands;
    auto harvestNode = [&](uint64_t va, uint64_t klass) {
        const auto* ci = im.il2->classInfo(klass);
        if (!ci || !ci->headerValid) return;
        if (im.isCsoSubclass(klass)) addUniqueCapped(csoDirectCands, va, 4096);
        if (im.isBuyHeroViewKlass(klass)) addUniqueCapped(im.buyHeroViewCandidates, va, 64);
        if (ci->name == "BottomMenu") addUniqueCapped(im.bottomMenuCandidates, va, 64);
        if (ci->name == "CoinInfoView" || (im.k.coinView && klass == im.k.coinView)) {
            addUniqueCapped(im.coinViewCandidates, va, 64);
        }
        if (ci->name == "HeroShopSlotItemProxy") addUniqueCapped(im.heroProxyCandidates, va, 64);
    };

    // 1a. Read classCache pointer array directly (one-time bounded batch, 8 x 64KB items).
    uint64_t ccPtr = im.il2->anchors().classCachePtr;
    if (!drv::isUserVa(ccPtr) && im.gaBase) {
        uint64_t p = 0;
        if (im.backend.read(im.gaBase + im.il2Off.classCacheSlotRva, &p, 8)) ccPtr = p;
    }
    std::unordered_map<uint64_t, int> bestPrio;
    auto offerStaticPtr = [&](uint64_t p, int prio) {
        if (!drv::isAlignedUserPtr(p)) return;
        if (bestPrio.size() >= 160000 && bestPrio.find(p) == bestPrio.end()) return;
        auto it = bestPrio.find(p);
        if (it == bestPrio.end() || prio < it->second) bestPrio[p] = prio;
    };

    std::vector<uint64_t> klassCands;
    if (drv::isUserVa(ccPtr)) {
        Batch cb;
        std::vector<size_t> cidx;
        for (int i = 0; i < 8; ++i) cidx.push_back(cb.add(ccPtr + static_cast<uint64_t>(i) * 65536ULL, 65536));
        if (cb.run(im.backend)) {
            for (size_t ciIdx : cidx) {
                if (!cb.ok(ciIdx)) continue;
                for (size_t o = 0; o + 8 <= cb.len(ciIdx); o += 8) {
                    const uint64_t kv = rdPod<uint64_t>(cb.ptr(ciIdx), cb.len(ciIdx), o);
                    if (drv::isAlignedUserPtr(kv)) klassCands.push_back(kv);
                }
            }
        }
    }
    std::sort(klassCands.begin(), klassCands.end());
    klassCands.erase(std::unique(klassCands.begin(), klassCands.end()), klassCands.end());
    if (klassCands.size() > 50000) klassCands.resize(50000);
    if (!klassCands.empty()) im.il2->ensureKlasses(klassCands, false);

    struct SfSrc { uint64_t sf; int prio; };
    std::vector<SfSrc> sfList;
    for (uint64_t k : klassCands) {
        const auto* ci = im.il2->classInfo(k);
        if (!ci || !ci->headerValid) continue;
        if ((ci->initByte & 1u) == 0 || !drv::isUserVa(ci->staticFields)) continue;
        sfList.push_back(SfSrc{ci->staticFields, staticSourcePrio(ci->name)});
    }

    for (size_t base = 0; base < sfList.size(); base += 2000) {
        if (timeUp()) break;
        const size_t end = std::min(sfList.size(), base + 2000);
        Batch sb;
        std::vector<int> prioOf;
        for (size_t i = base; i < end; ++i) {
            const uint64_t sf = sfList[i].sf;
            const size_t pageLeft = static_cast<size_t>(0x1000ULL - (sf & 0xFFFULL));
            const size_t sz = std::min<size_t>(0x100, pageLeft);
            if (sz < 16) continue;
            sb.add(sf, sz);
            prioOf.push_back(sfList[i].prio);
        }
        if (sb.entries.empty() || !sb.run(im.backend)) continue;
        for (size_t k = 0; k < prioOf.size(); ++k) {
            if (!sb.ok(k)) continue;
            const uint8_t* b = sb.ptr(k);
            const size_t n = sb.len(k);
            for (size_t o = 0; o + 8 <= n; o += 8) {
                offerStaticPtr(rdPod<uint64_t>(b, n, o), prioOf[k]);
            }
        }
    }

    // 1b. Known singleton static slots (_Instance on ModelManager / ChessModelManager).
    {
        Batch sb;
        std::vector<size_t> slotIdxs;
        for (const char* clsName : {"ModelManager", "ChessModelManager"}) {
            const uint64_t kk = im.il2->findClass(clsName, "", 1);
            if (!kk) continue;
            auto slot = im.il2->staticFieldAddress(kk, "_Instance");
            if (!slot) continue;
            slotIdxs.push_back(sb.add(*slot, 8));
        }
        if (!sb.entries.empty() && sb.run(im.backend)) {
            for (size_t i : slotIdxs) {
                if (sb.ok(i)) offerStaticPtr(sb.get<uint64_t>(i, 0), 0);
            }
        }
    }

    std::vector<std::pair<int, uint64_t>> initSorted;
    initSorted.reserve(std::min<size_t>(bestPrio.size(), 40000));
    for (const auto& [p, prio] : bestPrio) initSorted.emplace_back(prio, p);
    std::sort(initSorted.begin(), initSorted.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second < b.second;
    });
    if (initSorted.size() > 40000) initSorted.resize(40000);

    std::unordered_set<uint64_t> visited;
    visited.reserve(std::min<size_t>(maxObjects, 65536) + 16);
    std::deque<BfsNode> queue;

    // Validate initial pointer candidates in chunks (pointer qwords -> klasses -> batch headers).
    for (size_t base = 0; base < initSorted.size(); base += 16000) {
        const size_t end = std::min(initSorted.size(), base + 16000);
        Batch pb;
        for (size_t i = base; i < end; ++i) pb.add(initSorted[i].second, 8);
        if (!pb.run(im.backend)) continue;
        struct CandK { uint64_t p, pk; int prio; };
        std::vector<CandK> cks;
        std::vector<uint64_t> pks;
        for (size_t i = base; i < end; ++i) {
            const size_t bi = i - base;
            if (!pb.ok(bi)) continue;
            const uint64_t pk = pb.get<uint64_t>(bi, 0);
            if (!drv::isUserVa(pk)) continue;
            cks.push_back(CandK{initSorted[i].second, pk, initSorted[i].first});
            pks.push_back(pk);
        }
        if (pks.empty()) continue;
        std::sort(pks.begin(), pks.end());
        pks.erase(std::unique(pks.begin(), pks.end()), pks.end());
        im.il2->ensureKlasses(pks, false);
        std::vector<CandK> good;
        for (const auto& c : cks) {
            const auto* ci = im.il2->classInfo(c.pk);
            if (ci && ci->headerValid) good.push_back(c);
        }
        std::sort(good.begin(), good.end(), [](const CandK& a, const CandK& b) {
            if (a.prio != b.prio) return a.prio < b.prio;
            return a.p < b.p;
        });
        // Put CSoGame subclass instances first among equal/any initial roots for fast verification.
        std::stable_sort(good.begin(), good.end(), [&](const CandK& a, const CandK& b) {
            const bool ca = im.isCsoSubclass(a.pk), cb2 = im.isCsoSubclass(b.pk);
            if (ca != cb2) return ca > cb2;
            return a.prio < b.prio;
        });
        for (const auto& g : good) {
            if (!visited.insert(g.p).second) continue;
            queue.push_back(BfsNode{g.p, g.pk, 0});
            harvestNode(g.p, g.pk);
        }
    }

    std::unordered_set<uint64_t> triedCso;
    auto checkNewCsoCandidates = [&](uint64_t& outC, uint64_t& outPm) -> bool {
        std::vector<uint64_t> fresh;
        for (uint64_t c : csoBackCands) {
            if (triedCso.find(c) != triedCso.end()) continue;
            fresh.push_back(c);
            if (fresh.size() >= 256) break;
        }
        if (fresh.size() < 256) {
            for (uint64_t c : csoDirectCands) {
                if (triedCso.find(c) != triedCso.end()) continue;
                fresh.push_back(c);
                if (fresh.size() >= 256) break;
            }
        }
        if (fresh.empty()) return false;
        for (uint64_t c : fresh) triedCso.insert(c);
        return im.tryVerifyCandidates(fresh, outC, outPm);
    };

    auto acceptFound = [&](uint64_t c, uint64_t pm) {
        im.csoVa = c;
        im.pmVa = pm;
        im.localCplVa = 0;
        im.heroPoolVa = 0;
        im.rootsValid = true;
        im.rootsInvalidatedReason.clear();
        im.err.clear();
    };

    uint64_t foundC = 0, foundPm = 0;
    if (checkNewCsoCandidates(foundC, foundPm)) {
        acceptFound(foundC, foundPm);
        return true;
    }

    while (!queue.empty() && visited.size() < maxObjects && !timeUp()) {
        std::vector<BfsNode> frontier;
        while (!queue.empty() && frontier.size() < 4000 && visited.size() < maxObjects) {
            frontier.push_back(queue.front());
            queue.pop_front();
        }

        Batch fb;
        std::vector<size_t> bodyIdx(frontier.size(), kBadIdx);
        for (size_t i = 0; i < frontier.size(); ++i) {
            const auto* ci = im.il2->classInfo(frontier[i].klass);
            bodyIdx[i] = fb.add(frontier[i].va, bfsBodySize(ci));
        }
        if (!fb.run(im.backend)) {
            if (timeUp()) break;
            continue;
        }

        struct ArrJob { uint64_t va; size_t bytes; int depth; };
        std::vector<ArrJob> arrJobs;
        std::unordered_map<uint64_t, int> nextDepth;
        nextDepth.reserve(8192);
        auto offerNext = [&](uint64_t p, int depth) {
            if (!drv::isAlignedUserPtr(p) || visited.find(p) != visited.end()) return;
            if (nextDepth.size() >= 120000 && nextDepth.find(p) == nextDepth.end()) return;
            auto it = nextDepth.find(p);
            if (it == nextDepth.end() || depth < it->second) nextDepth[p] = depth;
        };

        for (size_t i = 0; i < frontier.size(); ++i) {
            if (bodyIdx[i] == kBadIdx || !fb.ok(bodyIdx[i])) continue;
            const BfsNode& nd = frontier[i];
            const uint8_t* b = fb.ptr(bodyIdx[i]);
            const size_t n = fb.len(bodyIdx[i]);
            const auto* ci = im.il2->classInfo(nd.klass);

            if (nd.depth < 22) {
                for (size_t o = 0x10; o + 8 <= n; o += 8) {
                    offerNext(rdPod<uint64_t>(b, n, o), nd.depth + 1);
                }
            }
            if (im.isCplSubclass(nd.klass) && im.o.cplCso >= 0 &&
                static_cast<size_t>(im.o.cplCso) + 8 <= n) {
                const uint64_t back = rdPod<uint64_t>(b, n, static_cast<size_t>(im.o.cplCso));
                if (drv::isAlignedUserPtr(back)) addUniqueCapped(csoBackCands, back, 4096);
            }
            if ((nd.klass == im.k.pm || (ci && ci->name == "CPlayerMgr")) && im.o.pmCso >= 0 &&
                static_cast<size_t>(im.o.pmCso) + 8 <= n) {
                const uint64_t back = rdPod<uint64_t>(b, n, static_cast<size_t>(im.o.pmCso));
                if (drv::isAlignedUserPtr(back)) addUniqueCapped(csoBackCands, back, 4096);
            }

            if (ci && nd.depth < 18 && ci->name.size() >= 5 && ci->name.compare(0, 5, "List`") == 0) {
                auto it = im.listLayoutCache.find(nd.klass);
                if (it == im.listLayoutCache.end()) {
                    auto io = im.il2->fieldOffset(nd.klass, "_items");
                    if (!io) io = im.il2->fieldOffset(nd.klass, "items");
                    auto so = im.il2->fieldOffset(nd.klass, "_size");
                    if (!so) so = im.il2->fieldOffset(nd.klass, "size");
                    it = im.listLayoutCache.emplace(nd.klass, std::make_pair(optOff(io), optOff(so))).first;
                }
                const int32_t io = it->second.first, so = it->second.second;
                if (io >= 0 && so >= 0 && static_cast<size_t>(io) + 8 <= n && static_cast<size_t>(so) + 4 <= n) {
                    const uint64_t itp = rdPod<uint64_t>(b, n, static_cast<size_t>(io));
                    const int32_t sz = rdPod<int32_t>(b, n, static_cast<size_t>(so));
                    if (drv::isAlignedUserPtr(itp) && sz > 0 && sz <= 512) {
                        arrJobs.push_back(ArrJob{itp + 0x20, static_cast<size_t>(sz) * 8, nd.depth + 1});
                    }
                }
            }
            if (ci && nd.depth < 20 && ci->name.size() >= 2 &&
                ci->name.compare(ci->name.size() - 2, 2, "[]") == 0 && n >= 0x20) {
                const uint64_t ml = rdPod<uint64_t>(b, n, 0x18);
                if (ml > 0 && ml <= 512) {
                    arrJobs.push_back(ArrJob{nd.va + 0x20, static_cast<size_t>(ml) * 8, nd.depth + 1});
                }
            }
        }

        for (size_t base = 0; base < arrJobs.size(); base += 4000) {
            const size_t end = std::min(arrJobs.size(), base + 4000);
            Batch ab;
            for (size_t i = base; i < end; ++i) ab.add(arrJobs[i].va, arrJobs[i].bytes);
            if (!ab.run(im.backend)) continue;
            for (size_t i = base; i < end; ++i) {
                const size_t bi = i - base;
                if (!ab.ok(bi)) continue;
                for (size_t o = 0; o + 8 <= ab.len(bi); o += 8) {
                    offerNext(rdPod<uint64_t>(ab.ptr(bi), ab.len(bi), o), arrJobs[i].depth);
                }
            }
        }

        std::vector<uint64_t> candPtrs;
        candPtrs.reserve(nextDepth.size());
        for (const auto& [p, d] : nextDepth) {
            (void)d;
            if (visited.find(p) == visited.end()) candPtrs.push_back(p);
        }

        std::vector<std::pair<uint64_t, uint64_t>> pToPk;
        std::vector<uint64_t> allPk;
        for (size_t base = 0; base < candPtrs.size(); base += 20000) {
            const size_t end = std::min(candPtrs.size(), base + 20000);
            Batch kb;
            for (size_t i = base; i < end; ++i) kb.add(candPtrs[i], 8);
            if (!kb.run(im.backend)) continue;
            for (size_t i = base; i < end; ++i) {
                const size_t bi = i - base;
                if (!kb.ok(bi)) continue;
                const uint64_t pk = kb.get<uint64_t>(bi, 0);
                if (!drv::isUserVa(pk)) continue;
                pToPk.emplace_back(candPtrs[i], pk);
                allPk.push_back(pk);
            }
        }
        if (!allPk.empty()) {
            std::sort(allPk.begin(), allPk.end());
            allPk.erase(std::unique(allPk.begin(), allPk.end()), allPk.end());
            im.il2->ensureKlasses(allPk, false);
        }
        for (const auto& [p, pk] : pToPk) {
            if (visited.size() >= maxObjects) break;
            if (visited.find(p) != visited.end()) continue;
            const auto* ci = im.il2->classInfo(pk);
            if (!ci || !ci->headerValid) continue;
            visited.insert(p);
            int depth = 2;
            const auto dit = nextDepth.find(p);
            if (dit != nextDepth.end()) depth = dit->second;
            queue.push_back(BfsNode{p, pk, depth});
            harvestNode(p, pk);
        }

        if (checkNewCsoCandidates(foundC, foundPm)) {
            acceptFound(foundC, foundPm);
            return true;
        }
    }

    if (checkNewCsoCandidates(foundC, foundPm)) {
        acceptFound(foundC, foundPm);
        return true;
    }
    im.rootsValid = false;
    im.err = "discoverRoots: no verified CSoGame/CPlayerMgr root found within bounded BFS budget (lobby or limits)";
    return false;
}

void GameReader::Impl::finalizeSnapshot(GameSnapshot& s, uint64_t t0, const drv::BackendIoStats& io0) {
    const uint64_t tEnd = drv::steadyNowMs();
    s.capturedAtMs = tEnd;
    s.captureDurationMs = (tEnd >= t0) ? (tEnd - t0) : 0;
    s.ttlMs = cfg.snapshotTtlMs;
    s.layoutVerified = layoutVerifiedFlag;
    s.processEpoch = processEpoch;
    s.sceneEpoch = sceneEpoch;
    s.localSeq = ++localSeqCounter;

    const auto io1 = backend.ioStats();
    s.tickReadCalls = io1.readCalls >= io0.readCalls ? (io1.readCalls - io0.readCalls) : 0;
    s.tickScatterCalls = io1.scatterCalls >= io0.scatterCalls ? (io1.scatterCalls - io0.scatterCalls) : 0;
    s.tickBytesRequested = io1.bytesRequested >= io0.bytesRequested ? (io1.bytesRequested - io0.bytesRequested) : 0;

    if (!s.validForRead || s.stale) {
        s.validForRead = false;
        s.validForAuto = false;
        s.stale = true;
        if (s.staleReason.empty()) s.staleReason = "snapshot failed validation (fail-closed)";
        s.inMatch = false;
        s.gold = s.level = s.exp = s.hp = -1;
        s.uiGoldMatches = false;
        s.refreshCost.reset();
        s.shop.clear();
        s.units.clear();
        s.players.clear();
        s.poolNodes.clear();
        s.localLevelWeightsPercent.clear();
        s.poolSummaryByQuality.clear();
        s.lastPoolReadAtMs = 0;
        s.uiShopSlotsChecked = 0;
        s.uiShopSlotsMatched = 0;
        s.uiProxiesMatched = 0;
    }
}

GameSnapshot GameReader::Impl::makeStale(const std::string& reason, uint64_t t0,
                                        const drv::BackendIoStats& io0) {
    GameSnapshot s;
    s.pid = ident.pid;
    s.cr3 = ident.cr3;
    s.gaBase = gaBase;
    s.processStartTime = ident.startTimeFileTime;
    s.stale = true;
    s.staleReason = reason;
    s.inMatch = false;
    s.validForRead = false;
    s.validForAuto = false;
    s.layoutVerified = layoutVerifiedFlag;
    if (!layoutWarning.empty()) s.warnings.push_back(layoutWarning);
    if (!cat.loaded() && !catalogWarning.empty()) s.warnings.push_back(catalogWarning);
    finalizeSnapshot(s, t0, io0);
    return s;
}

bool GameReader::Impl::applyMatchIdentityAndPhase(const CorePass& core, GameSnapshot& snap,
                                                  bool& rootInvalidated) {
    rootInvalidated = false;
    snap.sceneId = core.sceneId;
    snap.gameStartTime = core.gameStartTime;

    std::vector<uint64_t> ptrs{core.roomStrObj, core.battleStrObj};
    std::vector<StrBatchResult> strs;
    readStringsBatch(backend, ptrs, 64, strs);
    const std::string room = strs[0].ok ? strs[0].text : std::string();
    const std::string battle = strs[1].ok ? strs[1].text : std::string();
    snap.roomId = room;
    snap.battleId = battle;
    snap.matchKey = room + "|" + battle + "|" + std::to_string(core.mySeatId);

    // Only compare when BOTH current strings were read non-empty and we hold a previous non-empty pair.
    const bool curBothNonEmpty = strs[0].ok && strs[1].ok && !room.empty() && !battle.empty();
    lastTickMatchStringsComplete = curBothNonEmpty;
    bool changed = false;
    if (hasLastMatchStrings && !lastMatchKey.empty() && curBothNonEmpty) {
        if (room != lastRoomId || battle != lastBattleId || core.mySeatId != lastSeatForKey) changed = true;
    }
    if (changed) {
        const std::string oldKey = lastMatchKey;
        invalidateRoots("match identity changed (CSoGame reused or new match): " + oldKey + " -> " + snap.matchKey);
        rootInvalidated = true;
        return false;
    }
    if (curBothNonEmpty) {
        lastRoomId = room;
        lastBattleId = battle;
        lastSeatForKey = core.mySeatId;
        lastMatchKey = snap.matchKey;
        hasLastMatchStrings = true;
    }
    return true;
}

bool GameReader::Impl::readPoolPlane(bool refreshPool, bool& poolFreshForAuto,
                                     std::vector<std::string>& warns) {
    poolFreshForAuto = poolCacheValid;
    if (!refreshPool && poolCacheValid) return true;

    auto failPool = [&](const std::string& why) -> bool {
        warns.push_back("pool plane degraded: " + why);
        poolFreshForAuto = false;
        if (poolCacheValid) {
            warns.push_back("pool refresh failed; showing cached pool snapshot with older lastPoolReadAtMs");
            return true;
        }
        poolNodes.clear();
        levelWeightsPercent.clear();
        poolSummaryByQuality.clear();
        lastPoolReadAtMs = 0;
        return false;
    };

    if (!drv::isAlignedUserPtr(heroPoolVa)) return failPool("local CTAC_HeroPool pointer invalid");

    Batch b0;
    const size_t pbI = b0.add(heroPoolVa, 0x60);
    if (!b0.run(backend) || !b0.ok(pbI)) return failPool("CTAC_HeroPool body unreadable");

    const uint64_t poolKlass = b0.get<uint64_t>(pbI, 0);
    int32_t offGroup = o.poolGroup;
    int32_t offWeights = o.poolWeights;
    int32_t offPlayer = o.poolPlayer;
    if (offGroup < 0) offGroup = optOff(il2->fieldOffset(poolKlass, "m_stHeroKuGroup"));
    if (offWeights < 0) offWeights = optOff(il2->fieldOffset(poolKlass, "m_mapLevelWeigth"));
    if (offPlayer < 0) offPlayer = optOff(il2->fieldOffset(poolKlass, "_player"));
    if (offGroup < 0 || static_cast<size_t>(offGroup) + 8 > 0x60 ||
        offWeights < 0 || static_cast<size_t>(offWeights) + 8 > 0x60) {
        return failPool("CTAC_HeroPool group/weights FieldInfo offsets unresolved");
    }

    const uint8_t* pb = b0.ptr(pbI);
    const uint64_t hg = rdPod<uint64_t>(pb, 0x60, static_cast<size_t>(offGroup));
    const uint64_t mlw = rdPod<uint64_t>(pb, 0x60, static_cast<size_t>(offWeights));
    if (offPlayer >= 0 && static_cast<size_t>(offPlayer) + 8 <= 0x60) {
        const uint64_t pback = rdPod<uint64_t>(pb, 0x60, static_cast<size_t>(offPlayer));
        if (pback != 0 && pback != localCplVa) {
            return failPool("CTAC_HeroPool._player back-pointer does not match local CPlayer");
        }
    }
    if (!drv::isAlignedUserPtr(hg)) return failPool("m_stHeroKuGroup object pointer invalid");
    if (!drv::isAlignedUserPtr(mlw)) return failPool("m_mapLevelWeigth map object pointer invalid");

    Batch b1;
    const size_t hgI = b1.add(hg, 0x40);
    if (!b1.run(backend) || !b1.ok(hgI)) return failPool("CTAC_HeroKuGroup body unreadable");
    int32_t offMQ = o.hgMapQuality;
    if (offMQ < 0) offMQ = optOff(il2->fieldOffset(b1.get<uint64_t>(hgI, 0), "m_mapQualityHeroKu"));
    if (offMQ < 0 || static_cast<size_t>(offMQ) + 8 > 0x40) {
        return failPool("m_mapQualityHeroKu FieldInfo offset unresolved");
    }
    const uint64_t mqhk = b1.get<uint64_t>(hgI, static_cast<size_t>(offMQ));
    if (!drv::isAlignedUserPtr(mqhk)) return failPool("m_mapQualityHeroKu outer map pointer invalid");

    std::vector<PtrMapBatchResult> outerRes;
    readMapsIntPtrBatch(backend, {mqhk, mlw}, 64, 1024, outerRes);
    if (outerRes.size() < 2 || !outerRes[0].ok) {
        return failPool("m_mapQualityHeroKu outer LinkedHashMap walk failed (chain/count mismatch)");
    }
    if (!outerRes[1].ok) {
        return failPool("m_mapLevelWeigth outer LinkedHashMap walk failed");
    }

    std::vector<uint64_t> innerPoolMaps;
    std::vector<int32_t> innerPoolQ;
    int badInnerPtrCount = 0;
    for (const auto& [qKey, innerPtr] : outerRes[0].entries) {
        if (innerPoolMaps.size() >= 64) break;
        if (drv::isAlignedUserPtr(innerPtr)) {
            innerPoolMaps.push_back(innerPtr);
            innerPoolQ.push_back(qKey);
        } else {
            ++badInnerPtrCount;
        }
    }

    std::vector<uint64_t> weightMaps;
    std::vector<int32_t> weightLevels;
    for (const auto& [lv, innerPtr] : outerRes[1].entries) {
        if (weightMaps.size() >= 40) break;
        if (lv >= 1 && lv <= 40 && drv::isAlignedUserPtr(innerPtr)) {
            weightMaps.push_back(innerPtr);
            weightLevels.push_back(lv);
        }
    }

    std::vector<PtrMapBatchResult> innerRes;
    readMapsIntPtrBatch(backend, innerPoolMaps, 512, 1024, innerRes);
    for (size_t i = 0; i < innerRes.size(); ++i) {
        if (!innerRes[i].ok) {
            return failPool("inner m_mapQualityHeroKu LinkedHashMap walk failed (concurrent mutation)");
        }
    }

    std::vector<IntMapBatchResult> weightRes;
    readMapsIntIntBatch(backend, weightMaps, 64, 1024, weightRes);
    for (size_t i = 0; i < weightRes.size(); ++i) {
        if (!weightRes[i].ok) {
            return failPool("level weights inner LinkedHashMap<int,int> walk failed");
        }
    }

    struct NodeJob { int32_t mapKey = 0; int32_t outerQ = 0; uint64_t va = 0; };
    std::vector<NodeJob> jobs;
    for (size_t i = 0; i < innerRes.size(); ++i) {
        for (const auto& [mk, vp] : innerRes[i].entries) {
            if (drv::isAlignedUserPtr(vp)) jobs.push_back(NodeJob{mk, innerPoolQ[i], vp});
        }
    }

    std::vector<PoolNodeInfo> newNodes;
    std::map<int, PoolQualitySummary> newSummary;
    std::map<int, std::array<int, 5>> newWeights;
    int mismatchKeyCount = 0, skippedNodes = 0, negativeCntWarn = 0;

    const size_t nodeBodySz = coverSize({o.nodeConf, o.nodeQuality, o.nodeWeight, o.nodeCount, o.nodeInit},
                                        4, 0x24, 0x80);
    if (!jobs.empty()) {
        Batch nb;
        for (const auto& j : jobs) nb.add(j.va, nodeBodySz);
        if (!nb.run(backend)) return failPool("pool node body scatter transport failure");

        std::vector<uint64_t> nks;
        for (size_t i = 0; i < jobs.size(); ++i) {
            if (nb.ok(i)) {
                const uint64_t nk = nb.get<uint64_t>(i, 0);
                if (drv::isUserVa(nk)) nks.push_back(nk);
            }
        }
        if (!nks.empty()) il2->ensureKlasses(nks, false);

        for (size_t i = 0; i < jobs.size(); ++i) {
            if (!nb.ok(i)) { ++skippedNodes; continue; }
            const uint8_t* b = nb.ptr(i);
            const size_t n = nb.len(i);
            const uint64_t nk = rdPod<uint64_t>(b, n, 0);
            const auto* ci = il2->classInfo(nk);
            const bool klassOk = (nk == k.node) ||
                                 (ci && ci->headerValid && ci->name == "CTAC_HeroKuNode") ||
                                 (k.node && il2->isSubclassOf(nk, k.node));
            if (!klassOk) { ++skippedNodes; continue; }

            PoolNodeInfo pn;
            pn.mapKey = jobs[i].mapKey;
            pn.confID = rdPod<int32_t>(b, n, static_cast<size_t>(o.nodeConf));
            int32_t q = rdPod<int32_t>(b, n, static_cast<size_t>(o.nodeQuality));
            if (q < 1 || q > 5) q = jobs[i].outerQ;
            pn.quality = q;
            pn.weight = rdPod<int32_t>(b, n, static_cast<size_t>(o.nodeWeight));
            pn.count = rdPod<int32_t>(b, n, static_cast<size_t>(o.nodeCount));
            pn.initCount = rdPod<int32_t>(b, n, static_cast<size_t>(o.nodeInit));
            pn.poolKey = pn.confID > 0 ? pn.confID : pn.mapKey;
            if (pn.mapKey != pn.confID) ++mismatchKeyCount;
            if (pn.count < 0 || pn.initCount < 0) ++negativeCntWarn;
            newNodes.push_back(pn);

            if (q >= 1 && q <= 5) {
                auto& sum = newSummary[q];
                ++sum.kinds;
                sum.sumCount += std::max(0, pn.count);
                sum.sumInit += std::max(0, pn.initCount);
            }
        }
    }

    for (size_t i = 0; i < weightRes.size(); ++i) {
        std::array<int, 5> arr{0, 0, 0, 0, 0};
        for (const auto& [wk, wv] : weightRes[i].entries) {
            if (wk >= 1 && wk <= 5) arr[static_cast<size_t>(wk - 1)] = wv;
        }
        newWeights[weightLevels[i]] = arr;
    }

    std::sort(newNodes.begin(), newNodes.end(), [](const PoolNodeInfo& a, const PoolNodeInfo& b) {
        if (a.quality != b.quality) return a.quality < b.quality;
        if (a.confID != b.confID) return a.confID < b.confID;
        return a.mapKey < b.mapKey;
    });

    poolNodes = std::move(newNodes);
    poolSummaryByQuality = std::move(newSummary);
    levelWeightsPercent = std::move(newWeights);
    lastPoolReadAtMs = drv::steadyNowMs();
    poolCacheValid = true;
    poolFreshForAuto = true;

    if (badInnerPtrCount > 0) {
        warns.push_back("pool outer map had " + std::to_string(badInnerPtrCount) + " invalid inner map pointers (skipped)");
    }
    if (mismatchKeyCount > 0) {
        warns.push_back("pool mapKey != confID on " + std::to_string(mismatchKeyCount) + " nodes");
    }
    if (skippedNodes > 0) {
        warns.push_back("pool skipped " + std::to_string(skippedNodes) + " unreadable/non-CTAC_HeroKuNode entries");
    }
    if (negativeCntWarn > 0) {
        warns.push_back("pool nodes with negative m_iCount/m_iInitCount observed: " + std::to_string(negativeCntWarn));
    }
    int nonHundredRows = 0;
    for (const auto& [lv, arr] : levelWeightsPercent) {
        (void)lv;
        int sum = 0;
        for (int v : arr) sum += v;
        if (sum != 100) ++nonHundredRows;
    }
    if (nonHundredRows > 0) {
        warns.push_back("levelWeights row sum != 100 on " + std::to_string(nonHundredRows) + " levels (possible concurrent update)");
    }
    return true;
}

bool GameReader::Impl::readPlayersAndUnits(const CorePass& core, uint64_t nowMs, bool refresh,
                                           std::vector<PlayerState>& outPlayers,
                                           std::vector<UnitInstance>& outUnits,
                                           int& outBenchCap, std::vector<std::string>& warns) {
    auto fillLocalPs = [&](PlayerState& ps) {
        ps.hp = core.hp;
        ps.level = core.level;
        ps.exp = core.exp;
        ps.gold = core.gold;
        ps.cryptoValidated = core.cryptoRemaindersOk;
        ps.alive = (core.hp > 0);
        ps.aliveKnown = true;
        ps.isLocal = true;
    };
    auto updateLocalInPlayers = [&](std::vector<PlayerState>& v) {
        for (auto& ps : v) {
            if (ps.isLocal || ps.chairId == core.mySeatId) {
                fillLocalPs(ps);
                break;
            }
        }
    };
    auto serveCache = [&]() -> bool {
        outPlayers = playersCache;
        outUnits = unitsCache;
        outBenchCap = localBenchCapacity;
        updateLocalInPlayers(outPlayers);
        return !outPlayers.empty() || playersUnitsCacheValid;
    };

    if (!refresh && playersUnitsCacheValid) return serveCache();

    // Fallback to cached players/units when heavy refresh fails at transport level.
    std::vector<std::pair<int32_t, uint64_t>> pairs;
    for (const auto& pr : core.playerPairs) {
        if (drv::isAlignedUserPtr(pr.second) && pairs.size() < 64) pairs.push_back(pr);
    }
    if (pairs.empty()) {
        if (playersUnitsCacheValid) return serveCache();
        outPlayers.clear();
        outUnits.clear();
        outBenchCap = 0;
        return false;
    }

    const size_t fullSz = cplFullSize();
    Batch bpl;
    for (const auto& pr : pairs) bpl.add(pr.second, fullSz);
    if (!bpl.run(backend)) {
        warns.push_back("players/units body scatter transport failed; reusing previous observations");
        return serveCache();
    }

    std::vector<uint64_t> cplKs;
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (bpl.ok(i)) {
            const uint64_t kc = bpl.get<uint64_t>(i, 0);
            if (drv::isUserVa(kc)) cplKs.push_back(kc);
        }
    }
    if (!cplKs.empty()) il2->ensureKlasses(cplKs, false);

    struct PEntry { PlayerState ps; int mapKey = 0; std::vector<uint8_t> body; };
    std::vector<PEntry> entries;
    int skippedNonCpl = 0;
    for (size_t i = 0; i < pairs.size(); ++i) {
        if (!bpl.ok(i)) { ++skippedNonCpl; continue; }
        const uint64_t ck = bpl.get<uint64_t>(i, 0);
        if (!isCplSubclass(ck)) { ++skippedNonCpl; continue; }
        std::vector<uint8_t> body;
        bpl.copyOut(i, body);
        PEntry e;
        e.mapKey = pairs[i].first;
        e.body = std::move(body);
        PlayerState& ps = e.ps;
        const uint8_t* b = e.body.data();
        const size_t n = e.body.size();
        ps.chairId = (o.cplChair >= 0 && static_cast<size_t>(o.cplChair) + 2 <= n)
                         ? rdPod<int16_t>(b, n, static_cast<size_t>(o.cplChair))
                         : static_cast<int16_t>(e.mapKey);
        ps.objectAddr = pairs[i].second;
        ps.isMirror = false;
        ps.isLocal = (e.mapKey == core.mySeatId && ps.chairId == core.mySeatId);
        ps.playerId = (o.cplRealPlayerID >= 0 && static_cast<size_t>(o.cplRealPlayerID) + 4 <= n)
                          ? rdPod<int32_t>(b, n, static_cast<size_t>(o.cplRealPlayerID))
                          : e.mapKey;

        if (ps.isLocal) {
            fillLocalPs(ps);
        } else {
            auto decField = [&](int32_t off, int lo, int hi, std::optional<int>& dst) -> bool {
                if (off < 0 || static_cast<size_t>(off) + 4 > n) return false;
                const uint32_t enc = rdPod<uint32_t>(b, n, static_cast<size_t>(off));
                int32_t plain = 0;
                int64_t rem = -1;
                if (!decWrapperU32(enc, core.M, core.X, plain, rem)) return false;
                if (rem != 0 || plain < lo || plain > hi) return false;
                dst = static_cast<int>(plain);
                return true;
            };
            const bool okLv = decField(o.cplLevel, 1, 30, ps.level);
            const bool okEx = decField(o.cplExp, 0, 1000000, ps.exp);
            const bool okLf = decField(o.cplLife, -100, 10000, ps.hp);
            const bool okMn = decField(o.cplMoney, 0, 10000000, ps.gold);
            ps.cryptoValidated = (okLv && okEx && okLf && okMn && core.M != 0);
            if (ps.hp.has_value()) {
                ps.alive = (*ps.hp > 0);
                ps.aliveKnown = true;
            } else {
                ps.alive = true;
                ps.aliveKnown = false;
            }
        }
        entries.push_back(std::move(e));
    }
    if (skippedNonCpl > 0) {
        warns.push_back("m_vecPlayer had " + std::to_string(skippedNonCpl) + " unreadable/non-CPlayer entries skipped");
    }
    std::sort(entries.begin(), entries.end(), [](const PEntry& a, const PEntry& b) {
        return a.ps.chairId < b.ps.chairId;
    });

    struct MgrJob { size_t peIdx = 0; bool onBench = false; uint64_t mgrVa = 0; };
    std::vector<MgrJob> mgrJobs;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& b = entries[i].body;
        if (o.cplStBuyHero >= 0 && static_cast<size_t>(o.cplStBuyHero) + 8 <= b.size()) {
            const uint64_t mva = rdPod<uint64_t>(b.data(), b.size(), static_cast<size_t>(o.cplStBuyHero));
            if (drv::isAlignedUserPtr(mva)) mgrJobs.push_back(MgrJob{i, false, mva});
        }
        if (o.cplStWaitHero >= 0 && static_cast<size_t>(o.cplStWaitHero) + 8 <= b.size()) {
            const uint64_t mva = rdPod<uint64_t>(b.data(), b.size(), static_cast<size_t>(o.cplStWaitHero));
            if (drv::isAlignedUserPtr(mva)) mgrJobs.push_back(MgrJob{i, true, mva});
        }
    }

    struct MgrMapRef { size_t peIdx = 0; bool onBench = false; uint64_t mapVa = 0; };
    std::vector<MgrMapRef> mgrMaps;
    int localCap = 0;
    if (!mgrJobs.empty()) {
        Batch bm;
        for (const auto& j : mgrJobs) bm.add(j.mgrVa, 0x40);
        if (bm.run(backend)) {
            std::vector<uint64_t> mks;
            for (size_t i = 0; i < mgrJobs.size(); ++i) {
                if (bm.ok(i)) {
                    const uint64_t mk = bm.get<uint64_t>(i, 0);
                    if (drv::isUserVa(mk)) mks.push_back(mk);
                }
            }
            if (!mks.empty()) il2->ensureKlasses(mks, false);
            for (size_t i = 0; i < mgrJobs.size(); ++i) {
                if (!bm.ok(i)) continue;
                const uint64_t mk = bm.get<uint64_t>(i, 0);
                const auto* mci = il2->classInfo(mk);
                if (!mci || !mci->headerValid) continue;
                const int32_t offMap = optOff(il2->fieldOffset(mk, "m_mapHeroMgr"));
                const int32_t offMax = optOff(il2->fieldOffset(mk, "m_iMaxHeroNum"));
                if (offMap < 0 || static_cast<size_t>(offMap) + 8 > 0x40) continue;
                const uint64_t mapVa = bm.get<uint64_t>(i, static_cast<size_t>(offMap));
                if (!drv::isAlignedUserPtr(mapVa)) continue;
                mgrMaps.push_back(MgrMapRef{mgrJobs[i].peIdx, mgrJobs[i].onBench, mapVa});
                if (mgrJobs[i].onBench && offMax >= 0 && static_cast<size_t>(offMax) + 4 <= 0x40) {
                    const int32_t mx = bm.get<int32_t>(i, static_cast<size_t>(offMax));
                    if (mx >= 1 && mx <= 32) {
                        entries[mgrJobs[i].peIdx].ps.benchCapacity = mx;
                        if (entries[mgrJobs[i].peIdx].ps.isLocal) localCap = mx;
                    }
                }
            }
        }
    }

    std::vector<UnitInstance> newUnits;
    if (!mgrMaps.empty()) {
        std::vector<uint64_t> mapVas;
        for (const auto& m : mgrMaps) mapVas.push_back(m.mapVa);
        std::vector<PtrMapBatchResult> mapRes;
        readMapsIntPtrBatch(backend, mapVas, 256, 1024, mapRes);

        struct HeroRef { uint64_t va = 0; int64_t ownerChair = -1; bool onBench = false; };
        std::vector<HeroRef> heroes;
        std::unordered_map<uint64_t, size_t> heroSeen;
        for (size_t i = 0; i < mapRes.size(); ++i) {
            if (!mapRes[i].ok) continue;
            PEntry& pe = entries[mgrMaps[i].peIdx];
            if (mgrMaps[i].onBench) {
                pe.ps.benchObserved = true;
                pe.ps.lastSeenBenchMs = nowMs;
            } else {
                pe.ps.boardObserved = true;
                pe.ps.lastSeenBoardMs = nowMs;
            }
            const int64_t ownerChair = pe.ps.chairId;
            for (const auto& [mk, hva] : mapRes[i].entries) {
                (void)mk;
                if (!drv::isAlignedUserPtr(hva)) continue;
                if (heroSeen.find(hva) != heroSeen.end()) continue;
                heroSeen.emplace(hva, heroes.size());
                heroes.push_back(HeroRef{hva, ownerChair, mgrMaps[i].onBench});
            }
        }

        if (!heroes.empty()) {
            Batch hb;
            for (const auto& h : heroes) hb.add(h.va, 0x40);
            if (hb.run(backend)) {
                std::vector<uint64_t> hks;
                for (size_t i = 0; i < heroes.size(); ++i) {
                    if (hb.ok(i)) {
                        const uint64_t hk = hb.get<uint64_t>(i, 0);
                        if (drv::isUserVa(hk)) hks.push_back(hk);
                    }
                }
                if (!hks.empty()) il2->ensureKlasses(hks, false);

                struct UnitRef {
                    uint64_t heroVa = 0, stEnt = 0;
                    int64_t ownerChair = -1;
                    bool onBench = false;
                    int pos = -1;
                    bool realKnown = false, isReal = true;
                };
                std::vector<UnitRef> units1;
                std::vector<uint64_t> entPtrs;
                std::vector<size_t> unitIdxForEnt;
                for (size_t i = 0; i < heroes.size(); ++i) {
                    if (!hb.ok(i)) continue;
                    const uint8_t* b = hb.ptr(i);
                    const uint64_t hk = rdPod<uint64_t>(b, hb.len(i), 0);
                    const auto* hci = il2->classInfo(hk);
                    if (!hci || !hci->headerValid) continue;
                    const bool heroKlassOk = (k.ctacHero && (hk == k.ctacHero || il2->isSubclassOf(hk, k.ctacHero))) ||
                                             (hci->name == "CTAC_Hero");
                    if (!heroKlassOk) continue;

                    const int32_t offEnt = optOff(il2->fieldOffset(hk, "m_stHeroEntity"));
                    const int32_t offPos = optOff(il2->fieldOffset(hk, "m_iPos"));
                    const int32_t offReal = optOff(il2->fieldOffset(hk, "m_bIsRealHero"));
                    if (offEnt < 0 || static_cast<size_t>(offEnt) + 8 > hb.len(i)) continue;
                    const uint64_t stEnt = rdPod<uint64_t>(b, hb.len(i), static_cast<size_t>(offEnt));
                    if (!drv::isAlignedUserPtr(stEnt)) continue;

                    UnitRef ur;
                    ur.heroVa = heroes[i].va;
                    ur.ownerChair = heroes[i].ownerChair;
                    ur.onBench = heroes[i].onBench;
                    ur.stEnt = stEnt;
                    if (offPos >= 0 && static_cast<size_t>(offPos) + 4 <= hb.len(i)) {
                        ur.pos = rdPod<int32_t>(b, hb.len(i), static_cast<size_t>(offPos));
                    }
                    if (offReal >= 0 && static_cast<size_t>(offReal) + 1 <= hb.len(i)) {
                        ur.realKnown = true;
                        ur.isReal = (b[offReal] != 0);
                    }
                    units1.push_back(ur);
                    entPtrs.push_back(stEnt);
                    unitIdxForEnt.push_back(units1.size() - 1);
                }

                if (!entPtrs.empty()) {
                    const size_t entSz = entBodySize();
                    Batch eb;
                    for (uint64_t ep : entPtrs) eb.add(ep, entSz);
                    if (eb.run(backend)) {
                        std::vector<uint64_t> eks;
                        for (size_t i = 0; i < entPtrs.size(); ++i) {
                            if (eb.ok(i)) {
                                const uint64_t ek = eb.get<uint64_t>(i, 0);
                                if (drv::isUserVa(ek)) eks.push_back(ek);
                            }
                        }
                        if (!eks.empty()) il2->ensureKlasses(eks, false);

                        std::unordered_set<int64_t> liveKeys;
                        for (const auto& pn : poolNodes) {
                            if (pn.poolKey > 0) liveKeys.insert(pn.poolKey);
                        }
                        const bool liveKeysKnown = !poolNodes.empty();
                        std::unordered_set<int64_t> warnedUnknownIds, warnedVariantIds;

                        for (size_t i = 0; i < entPtrs.size(); ++i) {
                            if (!eb.ok(i)) continue;
                            const uint8_t* ebPtr = eb.ptr(i);
                            const size_t en = eb.len(i);
                            if (!isEntKlass(rdPod<uint64_t>(ebPtr, en, 0))) continue;
                            const UnitRef& ur = units1[unitIdxForEnt[i]];
                            const int32_t confID = rdPod<int32_t>(ebPtr, en, static_cast<size_t>(o.entConf));
                            const int32_t entityID = rdPod<int32_t>(ebPtr, en, static_cast<size_t>(o.entId));

                            UnitInstance u;
                            u.objectAddr = ur.heroVa;
                            u.instanceUid = ur.heroVa; // unique object identity (never dedupes distinct units)
                            u.entityId = entityID;
                            u.definitionId = static_cast<int64_t>(confID);
                            u.ownerChairId = ur.ownerChair;
                            u.onBench = ur.onBench;
                            u.pos = ur.pos;
                            u.isMirror = false;

                            const counter::UnitDefinition* ud = cat.loaded() ? cat.findUnit(confID) : nullptr;
                            if (ud) {
                                u.name = ud->name;
                                u.costTier = ud->costTier;
                                u.star = ud->star;
                                u.poolKey = ud->poolKey;
                                if (!ud->poolEligible) {
                                    u.poolEligible = false;
                                    u.kind = UnitOccupancyKind::Summon;
                                } else if (ur.realKnown && !ur.isReal) {
                                    u.poolEligible = false;
                                    u.kind = UnitOccupancyKind::Clone;
                                } else if (liveKeysKnown && (ud->poolKey <= 0 || liveKeys.find(ud->poolKey) == liveKeys.end())) {
                                    u.poolEligible = false;
                                    u.kind = UnitOccupancyKind::PoolChampion;
                                    if (warnedVariantIds.insert(confID).second) {
                                        warns.push_back("unit poolKey not in live pool (form variant excluded from pool count): confID=" +
                                                        std::to_string(confID));
                                    }
                                } else {
                                    u.kind = UnitOccupancyKind::PoolChampion;
                                    u.poolEligible = (ud->poolKey > 0);
                                }
                            } else {
                                u.poolKey = 0;
                                u.poolEligible = false;
                                u.kind = UnitOccupancyKind::Unknown;
                                u.star = 1;
                                if (warnedUnknownIds.insert(confID).second) {
                                    warns.push_back("unknown hero confID in units: " + std::to_string(confID));
                                }
                            }
                            newUnits.push_back(std::move(u));
                        }
                    }
                }
            }
        }
    }

    std::sort(newUnits.begin(), newUnits.end(), [](const UnitInstance& a, const UnitInstance& b) {
        if (a.ownerChairId != b.ownerChairId) return a.ownerChairId < b.ownerChairId;
        if (a.onBench != b.onBench) return a.onBench < b.onBench;
        if (a.pos != b.pos) return a.pos < b.pos;
        if (a.definitionId != b.definitionId) return a.definitionId < b.definitionId;
        return a.objectAddr < b.objectAddr;
    });

    outPlayers.clear();
    outPlayers.reserve(entries.size());
    for (const auto& e : entries) outPlayers.push_back(e.ps);
    localBenchCapacity = localCap;
    playersCache = outPlayers;
    unitsCache = newUnits;
    playersUnitsCacheValid = true;
    lastPlayersUnitsReadAtMs = nowMs;
    outUnits = std::move(newUnits);
    outBenchCap = localBenchCapacity;
    return true;
}

namespace {

struct HrInfo {
    uint64_t hrVa = 0, uiBhPtr = 0, textM = 0, textN = 0;
    int32_t uiIndex = 0;
    bool hasIndex = false;
};

} // namespace

void GameReader::Impl::readUiPlane(const CorePass& core, GameSnapshot& snap,
                                  std::vector<std::string>& warns,
                                  std::unordered_set<std::string>& warnSeen) {
    (void)core;
    (void)warns;
    auto addW = [&](const std::string& w) { addWarningDedup(snap, warnSeen, w); };

    snap.uiGoldAvailable = false;
    snap.uiGoldMatches = false;
    snap.uiGoldValue = -1;

    // Static PC chain: StoreViewDynamicLoadCore.s_active -> _host -> _buyHeroViewRef.
    auto tryChainA = [&](uint64_t& outBv, uint64_t& outKlass) -> bool {
        outBv = 0;
        outKlass = 0;
        if (!k.storeViewCore) return false;
        auto slotOpt = il2->staticFieldAddress(k.storeViewCore, "s_active");
        if (!slotOpt || !drv::isUserVa(*slotOpt)) return false;
        const int32_t offHost = optOff(il2->fieldOffset(k.storeViewCore, "_host"));
        if (offHost < 0 || static_cast<size_t>(offHost) + 8 > 0x40) return false;

        Batch s1;
        const size_t iS = s1.add(*slotOpt, 8);
        if (!s1.run(backend) || !s1.ok(iS)) return false;
        const uint64_t svd = s1.get<uint64_t>(iS, 0);
        if (!drv::isAlignedUserPtr(svd)) return false;

        Batch s2;
        const size_t iSv = s2.add(svd, 0x40);
        if (!s2.run(backend) || !s2.ok(iSv)) return false;
        const uint64_t host = s2.get<uint64_t>(iSv, static_cast<size_t>(offHost));
        if (!drv::isAlignedUserPtr(host)) return false;

        Batch s3;
        const size_t iH = s3.add(host, 0x40);
        if (!s3.run(backend) || !s3.ok(iH)) return false;
        const uint64_t hostKlass = s3.get<uint64_t>(iH, 0);
        int32_t offRef = k.storeCtrl ? optOff(il2->fieldOffset(k.storeCtrl, "_buyHeroViewRef")) : -1;
        if (offRef < 0) offRef = optOff(il2->fieldOffset(hostKlass, "_buyHeroViewRef"));
        if (offRef < 0 || static_cast<size_t>(offRef) + 8 > 0x40) return false;
        const uint64_t bv = s3.get<uint64_t>(iH, static_cast<size_t>(offRef));
        if (!drv::isAlignedUserPtr(bv)) return false;

        Batch s4;
        const size_t iB = s4.add(bv, 8);
        if (!s4.run(backend) || !s4.ok(iB)) return false;
        const uint64_t bk = s4.get<uint64_t>(iB, 0);
        il2->ensureKlasses({bk}, false);
        if (!isBuyHeroViewKlass(bk)) return false;
        outBv = bv;
        outKlass = bk;
        return true;
    };

    bool bvReady = false;
    int32_t offLock = -1, offList = -1, offGoldInfo = -1;
    bool bLockReadOk = false;
    uint8_t bLockByte = 0;
    uint64_t listObj = 0, goldInfoPtr = 0;

    for (int attempt = 0; attempt < 2 && !bvReady; ++attempt) {
        uint64_t candBv = buyHeroViewVa;
        uint64_t candKlass = buyHeroViewKlass;
        if (!candBv || !candKlass) {
            uint64_t cbv = 0, ckl = 0;
            if (tryChainA(cbv, ckl)) {
                candBv = cbv;
                candKlass = ckl;
            } else if (!buyHeroViewCandidates.empty()) {
                std::vector<uint64_t> candVas;
                for (uint64_t c : buyHeroViewCandidates) {
                    if (candVas.size() >= 32) break;
                    if (drv::isAlignedUserPtr(c)) candVas.push_back(c);
                }
                Batch cc;
                for (uint64_t c : candVas) cc.add(c, 8);
                if (!candVas.empty() && cc.run(backend)) {
                    std::vector<uint64_t> cks;
                    for (size_t i = 0; i < candVas.size(); ++i) {
                        if (cc.ok(i)) {
                            const uint64_t ck = cc.get<uint64_t>(i, 0);
                            if (drv::isUserVa(ck)) cks.push_back(ck);
                        }
                    }
                    if (!cks.empty()) il2->ensureKlasses(cks, false);
                    for (size_t i = 0; i < candVas.size(); ++i) {
                        if (!cc.ok(i)) continue;
                        const uint64_t ck = cc.get<uint64_t>(i, 0);
                        if (isBuyHeroViewKlass(ck)) {
                            candBv = candVas[i];
                            candKlass = ck;
                            break;
                        }
                    }
                }
            }
        }
        if (!candBv || !candKlass) break;

        const int32_t cLock = optOff(il2->fieldOffset(candKlass, "_bLock"));
        const int32_t cList = optOff(il2->fieldOffset(candKlass, "_listHeroRoot"));
        const int32_t cGold = optOff(il2->fieldOffset(candKlass, "GoldInfo"));

        Batch u1;
        const size_t bvKI = u1.add(candBv, 8);
        const size_t bLockI = (cLock >= 0 && cLock < 0x100000) ? u1.add(candBv + static_cast<uint64_t>(cLock), 1) : kBadIdx;
        const size_t bvListI = (cList >= 0 && cList < 0x100000) ? u1.add(candBv + static_cast<uint64_t>(cList), 8) : kBadIdx;
        const size_t bvGoldI = (cGold >= 0 && cGold < 0x100000) ? u1.add(candBv + static_cast<uint64_t>(cGold), 8) : kBadIdx;
        if (!u1.run(backend)) break;
        if (!u1.ok(bvKI)) {
            buyHeroViewVa = 0;
            buyHeroViewKlass = 0;
            continue;
        }
        const uint64_t actualK = u1.get<uint64_t>(bvKI, 0);
        il2->ensureKlasses({actualK}, false);
        if (!isBuyHeroViewKlass(actualK)) {
            buyHeroViewVa = 0;
            buyHeroViewKlass = 0;
            continue;
        }

        buyHeroViewVa = candBv;
        buyHeroViewKlass = actualK;
        bvReady = true;
        offLock = cLock;
        offList = cList;
        offGoldInfo = cGold;
        if (bLockI != kBadIdx && u1.ok(bLockI)) {
            bLockReadOk = true;
            bLockByte = u1.get<uint8_t>(bLockI, 0);
        }
        listObj = (bvListI != kBadIdx && u1.ok(bvListI)) ? u1.get<uint64_t>(bvListI, 0) : 0;
        goldInfoPtr = (bvGoldI != kBadIdx && u1.ok(bvGoldI)) ? u1.get<uint64_t>(bvGoldI, 0) : 0;
    }

    snap.buyHeroViewAddr = bvReady ? buyHeroViewVa : 0;
    if (bvReady && offLock >= 0 && bLockReadOk) {
        snap.shopLockKnown = true;
        snap.shopLocked = (bLockByte != 0);
        if (bLockByte > 1) addW("BuyHeroView._bLock byte > 1 (treated as non-zero)");
    } else {
        snap.shopLockKnown = false;
        snap.shopLocked = false;
        addW("BuyHeroView._bLock shop lock state unavailable");
    }
    for (auto& sl : snap.shop) {
        sl.shopLocked = snap.shopLocked;
        sl.shopLockedKnown = snap.shopLockKnown;
    }
    (void)offList;

    // CoinInfoView -> <goldCount> Text object pointer.
    uint64_t coinView = 0, textObj = 0;
    if (bvReady && drv::isAlignedUserPtr(goldInfoPtr)) {
        coinView = goldInfoPtr;
    } else if (!coinViewCandidates.empty()) {
        std::vector<uint64_t> candVas;
        for (uint64_t c : coinViewCandidates) {
            if (candVas.size() >= 16) break;
            if (drv::isAlignedUserPtr(c)) candVas.push_back(c);
        }
        Batch cvb;
        for (uint64_t c : candVas) cvb.add(c, 8);
        if (!candVas.empty() && cvb.run(backend)) {
            std::vector<uint64_t> cks;
            for (size_t i = 0; i < candVas.size(); ++i) {
                if (cvb.ok(i)) {
                    const uint64_t ck = cvb.get<uint64_t>(i, 0);
                    if (drv::isUserVa(ck)) cks.push_back(ck);
                }
            }
            if (!cks.empty()) il2->ensureKlasses(cks, false);
            for (size_t i = 0; i < candVas.size(); ++i) {
                if (!cvb.ok(i)) continue;
                const uint64_t ck = cvb.get<uint64_t>(i, 0);
                const auto* ci = il2->classInfo(ck);
                if (ci && ci->headerValid && (ci->name == "CoinInfoView" ||
                    (k.coinView && il2->isSubclassOf(ck, k.coinView)))) {
                    coinView = candVas[i];
                    break;
                }
            }
        }
    }

    if (drv::isAlignedUserPtr(coinView)) {
        Batch cb;
        const size_t cvI = cb.add(coinView, 0x80);
        if (cb.run(backend) && cb.ok(cvI)) {
            const uint64_t cvKlass = cb.get<uint64_t>(cvI, 0);
            const int32_t offGoldText = optOff(il2->fieldOffset(cvKlass, "goldCount"));
            if (offGoldText >= 0 && static_cast<size_t>(offGoldText) + 8 <= 0x80) {
                textObj = cb.get<uint64_t>(cvI, static_cast<size_t>(offGoldText));
            } else if (offGoldText >= 0) {
                uint64_t tp = 0;
                if (backend.read(coinView + static_cast<uint64_t>(offGoldText), &tp, 8)) textObj = tp;
            }
        }
        snap.coinViewAddr = coinView;
    }
    if (!drv::isAlignedUserPtr(textObj)) textObj = 0;
    snap.goldTextAddr = textObj;

    // _listHeroRoot -> HeroRoot instances.
    std::vector<uint64_t> hrPtrs;
    if (bvReady && drv::isAlignedUserPtr(listObj)) {
        std::vector<ListBatchResult> lr;
        readListsBatch(backend, *il2, {listObj}, 32, listLayoutCache, lr);
        if (!lr.empty() && lr[0].ok) hrPtrs = lr[0].elems;
        else addW("BuyHeroView._listHeroRoot list read failed");
    } else if (bvReady) {
        addW("BuyHeroView._listHeroRoot list pointer unavailable");
    }

    struct HrRow {
        HrInfo info;
        int32_t offIdx = -1, offMoney = -1, offName = -1, offBh = -1;
        size_t sz = 0x20;
    };
    std::vector<HrRow> hrRows;
    {
        std::vector<uint64_t> hrVas;
        for (uint64_t hr : hrPtrs) {
            if (hrVas.size() >= 32) break;
            if (drv::isAlignedUserPtr(hr)) hrVas.push_back(hr);
        }
        if (!hrVas.empty()) {
            Batch h1;
            for (uint64_t hr : hrVas) h1.add(hr, 8);
            if (h1.run(backend)) {
                std::vector<uint64_t> hks;
                std::vector<uint64_t> klassOf(hrVas.size(), 0);
                for (size_t i = 0; i < hrVas.size(); ++i) {
                    if (!h1.ok(i)) continue;
                    const uint64_t hk = h1.get<uint64_t>(i, 0);
                    if (drv::isUserVa(hk)) {
                        klassOf[i] = hk;
                        hks.push_back(hk);
                    }
                }
                if (!hks.empty()) il2->ensureKlasses(hks, false);
                std::vector<HrRow> pre;
                for (size_t i = 0; i < hrVas.size(); ++i) {
                    if (!klassOf[i]) continue;
                    const uint64_t hk = klassOf[i];
                    const auto* ci = il2->classInfo(hk);
                    if (!ci || !ci->headerValid) continue;
                    HrRow r;
                    r.info.hrVa = hrVas[i];
                    r.offIdx = optOff(il2->fieldOffset(hk, "Index"));
                    r.offMoney = optOff(il2->fieldOffset(hk, "MoneyText"));
                    r.offName = optOff(il2->fieldOffset(hk, "NameText"));
                    r.offBh = optOff(il2->fieldOffset(hk, "_tTAC_BuyHero"));
                    r.sz = coverSize({r.offIdx, r.offMoney, r.offName, r.offBh}, 8, 0x20, 0x600);
                    pre.push_back(r);
                }
                Batch h2;
                for (const auto& r : pre) h2.add(r.info.hrVa, r.sz);
                if (!pre.empty() && h2.run(backend)) {
                    for (size_t i = 0; i < pre.size(); ++i) {
                        if (!h2.ok(i)) continue;
                        const uint8_t* b = h2.ptr(i);
                        const size_t n = h2.len(i);
                        HrRow r = pre[i];
                        auto has = [&](int32_t off, size_t need) {
                            return off >= 0 && static_cast<size_t>(off) <= n && need <= n - static_cast<size_t>(off);
                        };
                        if (has(r.offIdx, 4)) {
                            r.info.hasIndex = true;
                            r.info.uiIndex = rdPod<int32_t>(b, n, static_cast<size_t>(r.offIdx));
                        }
                        if (has(r.offMoney, 8)) r.info.textM = rdPod<uint64_t>(b, n, static_cast<size_t>(r.offMoney));
                        if (has(r.offName, 8)) r.info.textN = rdPod<uint64_t>(b, n, static_cast<size_t>(r.offName));
                        if (has(r.offBh, 8)) r.info.uiBhPtr = rdPod<uint64_t>(b, n, static_cast<size_t>(r.offBh));
                        hrRows.push_back(r);
                    }
                }
            }
        }
    }

    std::unordered_map<uint64_t, int> slotByBh;
    for (size_t i = 0; i < snap.shop.size(); ++i) {
        if (snap.shop[i].bhAddr != 0 && slotByBh.find(snap.shop[i].bhAddr) == slotByBh.end()) {
            slotByBh.emplace(snap.shop[i].bhAddr, static_cast<int>(i));
        }
    }
    std::vector<bool> slotTaken(snap.shop.size(), false);
    struct Binding { int slotIdx = 0; HrInfo info; };
    std::vector<Binding> bindings;
    struct FallbackCand { HrInfo info; int slotIdx = -1; };
    std::vector<FallbackCand> fallbacks;

    for (const auto& r : hrRows) {
        const HrInfo& hi = r.info;
        auto it = (hi.uiBhPtr != 0) ? slotByBh.find(hi.uiBhPtr) : slotByBh.end();
        if (it != slotByBh.end() && !slotTaken[static_cast<size_t>(it->second)]) {
            const int si = it->second;
            slotTaken[static_cast<size_t>(si)] = true;
            bindings.push_back(Binding{si, hi});
            continue;
        }
        if (hi.hasIndex) {
            for (size_t si = 0; si < snap.shop.size(); ++si) {
                if (slotTaken[si]) continue;
                if (snap.shop[si].iPos == hi.uiIndex || snap.shop[si].index == hi.uiIndex) {
                    fallbacks.push_back(FallbackCand{hi, static_cast<int>(si)});
                    break;
                }
            }
        }
    }

    // Fallback content verification (only runs when pointer equality did not match an hr).
    if (!fallbacks.empty()) {
        std::vector<FallbackCand> fcValid;
        Batch fbB;
        std::vector<int> fbBatchIdx;
        const size_t bhSz = bhBodySize();
        for (const auto& fc : fallbacks) {
            if (!drv::isAlignedUserPtr(fc.info.uiBhPtr)) continue;
            fbBatchIdx.push_back(static_cast<int>(fcValid.size()));
            fcValid.push_back(fc);
            fbB.add(fc.info.uiBhPtr, bhSz);
        }
        if (!fcValid.empty() && fbB.run(backend)) {
            struct FbStage2 { size_t fcIdx; uint64_t st; int32_t iPos; int bi; };
            std::vector<FbStage2> st2;
            Batch entB;
            for (size_t i = 0; i < fcValid.size(); ++i) {
                if (!fbB.ok(i)) continue;
                const uint8_t* b = fbB.ptr(i);
                if (!isBhKlass(rdPod<uint64_t>(b, fbB.len(i), 0))) continue;
                const uint64_t st = rdPod<uint64_t>(b, fbB.len(i), static_cast<size_t>(o.bhStHero));
                const int32_t ip = rdPod<int32_t>(b, fbB.len(i), static_cast<size_t>(o.bhPos));
                if (!drv::isAlignedUserPtr(st)) continue;
                entB.add(st, entBodySize());
                st2.push_back(FbStage2{i, st, ip, static_cast<int>(entB.entries.size()) - 1});
            }
            if (!st2.empty() && entB.run(backend)) {
                for (size_t j = 0; j < st2.size(); ++j) {
                    if (!entB.ok(static_cast<size_t>(st2[j].bi))) continue;
                    const uint8_t* eb = entB.ptr(static_cast<size_t>(st2[j].bi));
                    if (!isEntKlass(rdPod<uint64_t>(eb, entB.len(static_cast<size_t>(st2[j].bi)), 0))) continue;
                    const int32_t conf = rdPod<int32_t>(eb, entB.len(static_cast<size_t>(st2[j].bi)), static_cast<size_t>(o.entConf));
                    const int si = fcValid[st2[j].fcIdx].slotIdx;
                    if (si < 0 || slotTaken[static_cast<size_t>(si)]) continue;
                    if (st2[j].iPos == snap.shop[static_cast<size_t>(si)].iPos &&
                        static_cast<int64_t>(conf) == snap.shop[static_cast<size_t>(si)].definitionId) {
                        slotTaken[static_cast<size_t>(si)] = true;
                        bindings.push_back(Binding{si, fcValid[st2[j].fcIdx].info});
                    }
                }
            }
        }
    }

    std::vector<uint64_t> allTextObjs;
    allTextObjs.push_back(textObj);
    for (const auto& b : bindings) {
        allTextObjs.push_back(b.info.textM);
        allTextObjs.push_back(b.info.textN);
    }
    std::vector<TextBatchResult> texts;
    readTextStringsBatch(backend, *il2, allTextObjs, 64, mTextOffCache, texts);

    if (!textObj || (texts.size() > 0 && !texts[0].ok)) {
        snap.uiGoldAvailable = false;
        snap.uiGoldValue = -1;
        snap.uiGoldText.clear();
    } else if (!texts.empty()) {
        snap.uiGoldText = texts[0].text;
        int uv = -1;
        if (parseNonNegIntText(snap.uiGoldText, uv)) {
            snap.uiGoldValue = uv;
            snap.uiGoldAvailable = true;
        } else {
            snap.uiGoldValue = -1;
            snap.uiGoldAvailable = false;
        }
    }
    snap.uiGoldMatches = (snap.uiGoldAvailable && snap.uiGoldValue == snap.gold);

    int checkedCnt = 0, indexMismatchCnt = 0, priceMismatchCnt = 0;
    for (size_t bi = 0; bi < bindings.size(); ++bi) {
        const Binding& b = bindings[bi];
        ShopSlot& slot = snap.shop[static_cast<size_t>(b.slotIdx)];
        slot.uiHeroRootAddr = b.info.hrVa;
        slot.uiMoneyTextObj = drv::isUserVa(b.info.textM) ? b.info.textM : 0;

        bool moneyParsed = false;
        if (texts.size() > 1 + 2 * bi && texts[1 + 2 * bi].ok) {
            slot.uiMoneyText = texts[1 + 2 * bi].text;
            int mv = -1;
            moneyParsed = parseNonNegIntText(slot.uiMoneyText, mv);
            slot.uiMoneyValue = moneyParsed ? mv : -1;
            ++checkedCnt;
        } else {
            slot.uiMoneyValue = -1;
            slot.uiMoneyMatches = false;
        }
        slot.uiMoneyMatches = (moneyParsed && slot.uiMoneyValue == slot.cost);
        if (moneyParsed && !slot.uiMoneyMatches) ++priceMismatchCnt;

        if (texts.size() > 2 + 2 * bi && texts[2 + 2 * bi].ok) {
            slot.uiNameText = texts[2 + 2 * bi].text;
        }

        bool indexOk = true;
        if (b.info.hasIndex) {
            indexOk = (b.info.uiIndex >= 0 && b.info.uiIndex <= 15 && b.info.uiIndex == slot.iPos);
        }
        slot.uiSlotMatched = indexOk;
        if (!indexOk) ++indexMismatchCnt;
    }

    int matchedCnt = 0;
    for (const auto& s : snap.shop) {
        if (s.uiSlotMatched) ++matchedCnt;
    }
    snap.uiShopSlotsChecked = checkedCnt;
    snap.uiShopSlotsMatched = matchedCnt;

    if (indexMismatchCnt > 0) addW("UI HeroRoot Index mismatch with logical _iPos on " + std::to_string(indexMismatchCnt) + " slots");
    if (priceMismatchCnt > 0) addW("UI HeroRoot MoneyText value differs from _iCostMoney on " + std::to_string(priceMismatchCnt) + " slots");
    if (!bvReady) addW("BuyHeroView instance unavailable via static chain/candidates (logic plane unaffected)");
    if (bvReady && !snap.shop.empty() && checkedCnt < static_cast<int>(snap.shop.size())) {
        addW("UI HeroRoot cross-check incomplete: MoneyText read on " + std::to_string(checkedCnt) +
             " of " + std::to_string(snap.shop.size()) + " logical slots");
    }

    // Optional HeroShopSlotItemProxy diagnostics when BFS harvested them.
    if (!heroProxyCandidates.empty()) {
        std::vector<uint64_t> pcs;
        for (uint64_t p : heroProxyCandidates) {
            if (pcs.size() >= 32) break;
            if (drv::isAlignedUserPtr(p)) pcs.push_back(p);
        }
        Batch pb;
        for (uint64_t p : pcs) pb.add(p, 0xA0);
        if (!pcs.empty() && pb.run(backend)) {
            std::vector<uint64_t> pks;
            for (size_t i = 0; i < pcs.size(); ++i) {
                if (pb.ok(i)) {
                    const uint64_t pk = pb.get<uint64_t>(i, 0);
                    if (drv::isUserVa(pk)) pks.push_back(pk);
                }
            }
            if (!pks.empty()) il2->ensureKlasses(pks, false);
            std::vector<bool> bhInShop(256, false);
            (void)bhInShop;
            for (size_t i = 0; i < pcs.size(); ++i) {
                if (!pb.ok(i)) continue;
                const uint64_t pk = pb.get<uint64_t>(i, 0);
                const auto* ci = il2->classInfo(pk);
                if (!ci || !ci->headerValid || ci->name != "HeroShopSlotItemProxy") continue;
                snap.uiProxyAddrs.push_back(pcs[i]);
                const int32_t offData = optOff(il2->fieldOffset(pk, "_buyHeroData"));
                if (offData < 0 || static_cast<size_t>(offData) + 8 > pb.len(i)) continue;
                const uint64_t dptr = pb.get<uint64_t>(i, static_cast<size_t>(offData));
                for (const auto& s : snap.shop) {
                    if (s.bhAddr != 0 && s.bhAddr == dptr) {
                        ++snap.uiProxiesMatched;
                        break;
                    }
                }
            }
        }
    }
}

GameReader::GameReader(drv::IReadBackend& backend, GameReaderConfig config)
    : impl_(std::make_unique<Impl>(backend, std::move(config))) {}

GameReader::~GameReader() = default;

bool GameReader::loadLayoutBaseline(const std::string& path, std::string* error) {
    std::string localErr;
    std::string* ep = error ? error : &localErr;
    const bool ok = impl_->loadBaselineInternal(path, ep);
    if (ok) {
        impl_->layoutWarning.clear();
        impl_->err.clear();
    } else {
        impl_->err = ep->empty() ? std::string("loadLayoutBaseline failed") : *ep;
        if (ep->empty()) *ep = impl_->err;
    }
    return ok;
}

void GameReader::setCatalog(const counter::IdCatalog& cat) {
    impl_->cat = cat;
    impl_->catalogWarning.clear();
}

const counter::IdCatalog& GameReader::catalog() const { return impl_->cat; }
bool GameReader::catalogLoaded() const { return impl_->cat.loaded(); }

bool GameReader::bindProcess(uint32_t pid, uint64_t expectedStartTime) {
    auto& im = *impl_;
    im.bound = false; // any failed bindProcess leaves reader cleanly unbound (isBound()==false, pid()==0)
    im.err.clear();
    if (pid == 0) {
        im.err = "bindProcess: pid must be non-zero";
        return false;
    }
    if (!im.backend.isOpen() && !im.backend.open()) {
        im.err = "bindProcess: backend.open failed";
        return false;
    }
    if (!im.backend.attach(pid, expectedStartTime)) {
        im.err = "bindProcess: backend.attach failed for pid " + std::to_string(pid);
        return false;
    }
    drv::ProcessIdentity pi{};
    if (!im.backend.processIdentity(pi) || pi.pid != pid) {
        im.err = "bindProcess: processIdentity failed or PID mismatch";
        im.bound = false;
        return false;
    }
    if (!drv::isUserVa(pi.gameAssemblyBase) || pi.gameAssemblySize == 0) {
        im.err = "bindProcess: GameAssembly base/size invalid";
        im.bound = false;
        return false;
    }

    const bool identityChangedForEpoch =
        !im.hasIdentity || im.wasUnbound || !im.identTupleEquals(im.ident, pi);

    im.layoutWarning.clear();
    if (!im.cfg.layoutBaselinePath.empty()) {
        std::string berr;
        if (!im.loadBaselineInternal(im.cfg.layoutBaselinePath, &berr)) {
            im.layoutWarning = "layout baseline not applied (" + berr +
                               "); using live FieldInfo without numeric baseline offset comparison";
        }
    }

    // bindProcess is rare and explicit: always reload IL2CPP metadata caches so FieldInfo/layout changes
    // (including baseline drift tests and process restarts) are never masked by stale FieldInfo caches.
    im.metaReady = false;
    im.il2 = std::make_unique<il2cpp::Il2CppRuntime>(im.backend, im.il2Off);
    if (!im.il2->bind(pi.gameAssemblyBase, pi.gameAssemblySize)) {
        im.layoutVerifiedFlag = false;
        im.err = "bindProcess: IL2CPP anchors verification failed (MZ/metadata magic/version/asmCount)";
        im.bound = false;
        return false;
    }
    if (!im.il2->loadClassCache(65536) || im.il2->cachedClassCount() == 0) {
        im.layoutVerifiedFlag = false;
        im.err = "bindProcess: loadClassCache failed or class cache empty";
        im.bound = false;
        return false;
    }
    std::string missing;
    if (!im.resolveKlassesAndOffsets(&missing)) {
        im.layoutVerifiedFlag = false;
        im.err = "bindProcess: required IL2CPP classes/fields missing: " + missing;
        im.bound = false;
        return false;
    }
    std::vector<std::string> baseWarns;
    std::string mismatch;
    if (!im.checkBaselineOffsets(&mismatch, baseWarns)) {
        im.layoutVerifiedFlag = false;
        im.err = "bindProcess: layout baseline FieldInfo offset mismatch (ADR-008): " + mismatch;
        im.bound = false;
        return false;
    }
    for (const auto& w : baseWarns) {
        if (im.layoutWarning.size() < 512) im.layoutWarning += (im.layoutWarning.empty() ? "" : "; ") + w;
    }
    im.layoutVerifiedFlag = true;

    if (!im.cfg.rulesetDir.empty() && !im.cat.loaded()) {
        std::string cerr;
        if (!im.cat.loadBundleDir(im.cfg.rulesetDir, &cerr)) {
            im.catalogWarning = "IdCatalog ruleset bundle load failed: " + cerr;
        } else {
            im.catalogWarning.clear();
        }
    } else if (im.cat.loaded()) {
        im.catalogWarning.clear();
    }

    if (identityChangedForEpoch) {
        ++im.processEpoch;
        im.resetMatchCaches();
        ++im.sceneEpoch;
    }
    im.ident = pi;
    im.gaBase = pi.gameAssemblyBase;
    im.gaSize = pi.gameAssemblySize;
    im.hasIdentity = true;
    im.wasUnbound = false;
    im.metaReady = true;
    im.bound = true;
    im.needRebindMetadata = false;
    im.lastRediscoverAttemptMs = 0;
    im.lastMatchKey.clear();
    im.rootsInvalidatedReason.clear();
    im.err.clear();
    return true;
}

void GameReader::unbind() {
    auto& im = *impl_;
    im.resetMatchCaches();
    im.bound = false;
    im.wasUnbound = true;
    im.lastRediscoverAttemptMs = 0;
    im.rootsInvalidatedReason.clear();
}

bool GameReader::isBound() const { return impl_->bound; }
uint32_t GameReader::pid() const { return impl_->bound ? impl_->ident.pid : 0; }

uint64_t GameReader::sceneEpoch() const { return impl_->sceneEpoch; }
uint64_t GameReader::processEpoch() const { return impl_->processEpoch; }
const std::string& GameReader::lastError() const { return impl_->err; }
const drv::ProcessIdentity& GameReader::processIdentity() const { return impl_->ident; }

bool GameReader::hasCachedRoots() const {
    return impl_->rootsValid && impl_->csoVa != 0 && impl_->pmVa != 0;
}

void GameReader::invalidateMatchRoots(const std::string& reason) {
    impl_->invalidateRoots(reason);
}

uint64_t GameReader::localSeq() const { return impl_->localSeqCounter; }

GameSnapshot GameReader::poll() {
    auto& im = *impl_;
    const uint64_t nowMs = drv::steadyNowMs();
    bool forcePool = !im.poolCacheValid || im.lastPoolReadAtMs == 0 ||
                     nowMs < im.lastPoolReadAtMs ||
                     (nowMs - im.lastPoolReadAtMs >= im.cfg.poolRefreshMs);
    if (im.hasShopFp && im.lastPollShopFp != 0 && im.lastShopSemanticFp != im.lastPollShopFp) {
        forcePool = true;
    }
    GameSnapshot s = captureOnce(forcePool);
    im.lastPollShopFp = im.lastShopSemanticFp;
    return s;
}

GameSnapshot GameReader::captureOnce(bool refreshPool) {
    auto& im = *impl_;
    const uint64_t t0 = drv::steadyNowMs();
    const auto io0 = im.backend.ioStats();

    GameSnapshot snap;
    snap.pid = im.ident.pid;
    snap.cr3 = im.ident.cr3;
    snap.gaBase = im.gaBase;
    snap.processStartTime = im.ident.startTimeFileTime;
    snap.layoutVerified = im.layoutVerifiedFlag;
    std::unordered_set<std::string> warnSeen;
    auto addW = [&](const std::string& w) { addWarningDedup(snap, warnSeen, w); };
    if (!im.layoutWarning.empty()) addW(im.layoutWarning);
    if (!im.cat.loaded() && !im.catalogWarning.empty()) addW(im.catalogWarning);

    auto returnStale = [&](const std::string& reason, bool inMatchStill) -> GameSnapshot {
        snap.validForRead = false;
        snap.validForAuto = false;
        snap.stale = true;
        snap.staleReason = reason.empty() ? "snapshot validation failed (fail-closed)" : reason;
        snap.inMatch = inMatchStill;
        im.finalizeSnapshot(snap, t0, io0);
        return snap;
    };

    if (!im.bound) return returnStale("GameReader not bound to a process", false);

    // Per-cycle live identity check (PID, StartTime, CR3, GameAssembly base).
    drv::ProcessIdentity pi{};
    const bool idOk = im.backend.processIdentity(pi);
    bool identMismatch = !idOk;
    if (idOk) {
        if (pi.pid != im.ident.pid) identMismatch = true;
        if (im.ident.startTimeFileTime != 0 && pi.startTimeFileTime != im.ident.startTimeFileTime) identMismatch = true;
        if (im.ident.cr3 != 0 && pi.cr3 != im.ident.cr3) identMismatch = true;
        if (im.gaBase != 0 && pi.gameAssemblyBase != im.gaBase) identMismatch = true;
    }
    if (identMismatch) {
        const bool samePid = (idOk && pi.pid == im.ident.pid);
        ++im.processEpoch;
        im.needRebindMetadata = true;
        const std::string why = idOk
                                    ? "process identity changed (CR3/StartTime/GA base mismatch); roots invalidated"
                                    : "process identity query failed (process exited or CR3 changed); roots invalidated";
        im.invalidateRoots(why);
        if (samePid && pi.cr3 != 0) {
            im.ident = pi; // update stored identity tuple for diagnostics; metadata rebind still required
        }
        snap.pid = im.ident.pid;
        snap.cr3 = im.ident.cr3;
        return returnStale(why, false);
    }

    if (im.needRebindMetadata || !im.metaReady || !im.il2) {
        if (!im.rebindMetadataAfterIdentityChange()) {
            return returnStale("metadata rebind failed: " + im.err, false);
        }
    }

    snap.pid = im.ident.pid;
    snap.cr3 = im.ident.cr3;
    snap.gaBase = im.gaBase;
    snap.processStartTime = im.ident.startTimeFileTime;

    if (!hasCachedRoots()) {
        discoverRoots(false);
    }
    if (!hasCachedRoots()) {
        const std::string reason = !im.rootsInvalidatedReason.empty()
                                       ? im.rootsInvalidatedReason
                                       : (!im.err.empty() ? im.err
                                                          : "no verified match roots cached (lobby or discovery cooldown)");
        return returnStale(reason, false);
    }

    const int maxAttempts = std::max(1, 1 + im.cfg.maxStabilizeRetries);
    bool doubleReadStable = false;
    bool warnDoubleDisabled = false;
    bool haveChosen = false;
    CorePass chosen;

    for (int att = 0; att < maxAttempts; ++att) {
        CorePass a;
        im.readCritical(im.csoVa, im.pmVa, a);
        if (a.transportFail) return returnStale(a.failReason, true);
        if (a.rootStructuralFail || !a.rootValid) {
            const std::string why = a.failReason.empty() ? "root structural validation failed" : a.failReason;
            im.invalidateRoots(why);
            snap.turnState = a.turnState;
            snap.phase = phaseFromTurnState(a.turnState);
            snap.csoClassName = a.csoClassName;
            return returnStale(why, false);
        }
        if (a.turnState == 13) {
            im.invalidateRoots("GAME_END (turnState=13)");
            snap.turnState = 13;
            snap.phase = Phase::PostGame;
            return returnStale("GAME_END (turnState=13); match roots invalidated", false);
        }
        if (!a.okForRead) {
            snap.turnState = a.turnState;
            snap.phase = phaseFromTurnState(a.turnState);
            snap.csoAddr = a.csoVa;
            snap.playerMgrAddr = a.pmVa;
            snap.localPlayerAddr = a.localCplVa;
            snap.csoClassName = a.csoClassName;
            snap.mySeatId = a.mySeatId;
            snap.cryptoRemaindersOk = a.cryptoRemaindersOk;
            snap.goldMirrorMatch = a.goldMirrorMatch;
            snap.expMirrorMatch = a.expMirrorMatch;
            snap.lifeMirrorMatch = a.lifeMirrorMatch;
            snap.goldMirror = a.goldMirror;
            snap.expMirror = a.expMirror;
            snap.lifeMirror = a.lifeMirror;
            snap.levelMirror = a.levelMirror;
            snap.cryptoM = a.M;
            snap.cryptoX = a.X;
            snap.mVecPlayerCount = a.mVecPlayerCount;
            snap.mirrorPlayerCount = a.mirrorPlayerCount;
            return returnStale(a.failReason, true);
        }

        if (im.cfg.stabilizeGapMs == 0) {
            chosen = a;
            haveChosen = true;
            doubleReadStable = true;
            warnDoubleDisabled = true;
            break;
        }

        preciseSleepMs(im.cfg.stabilizeGapMs);

        CorePass b;
        im.readCritical(im.csoVa, im.pmVa, b);
        if (b.transportFail) return returnStale(b.failReason, true);
        if (b.rootStructuralFail || !b.rootValid) {
            im.invalidateRoots(b.failReason);
            snap.turnState = b.turnState;
            snap.phase = phaseFromTurnState(b.turnState);
            return returnStale(b.failReason.empty() ? "root invalid on second read" : b.failReason, false);
        }
        if (b.turnState == 13) {
            im.invalidateRoots("GAME_END (turnState=13)");
            snap.turnState = 13;
            snap.phase = Phase::PostGame;
            return returnStale("GAME_END (turnState=13); match roots invalidated", false);
        }
        if (!b.okForRead) {
            snap.turnState = b.turnState;
            snap.phase = phaseFromTurnState(b.turnState);
            snap.cryptoRemaindersOk = b.cryptoRemaindersOk;
            snap.goldMirrorMatch = b.goldMirrorMatch;
            snap.cryptoM = b.M;
            snap.cryptoX = b.X;
            return returnStale(b.failReason, true);
        }

        if (makeCoreSig(a) == makeCoreSig(b)) {
            chosen = b;
            haveChosen = true;
            doubleReadStable = true;
            break;
        }
        chosen = b; // retain last self-valid pass for degraded read-only publication
        haveChosen = true;
        if (att + 1 < maxAttempts && im.cfg.stabilizeGapMs > 0) {
            preciseSleepMs(im.cfg.stabilizeGapMs);
        }
    }

    if (!haveChosen) return returnStale("no completed double-read pass", false);

    // Publish roots within current sceneEpoch (roots discovered in this epoch or verified cache).
    im.csoVa = chosen.csoVa;
    im.pmVa = chosen.pmVa;
    im.localCplVa = chosen.localCplVa;
    im.heroPoolVa = chosen.heroPoolVa;
    im.rootsValid = true;
    im.rootsInvalidatedReason.clear();

    snap.csoAddr = chosen.csoVa;
    snap.playerMgrAddr = chosen.pmVa;
    snap.localPlayerAddr = chosen.localCplVa;
    snap.heroPoolAddr = chosen.heroPoolVa;
    snap.csoClassName = chosen.csoClassName;
    snap.mySeatId = chosen.mySeatId;
    snap.turnState = chosen.turnState;
    snap.phase = phaseFromTurnState(chosen.turnState);

    snap.gold = chosen.gold;
    snap.level = chosen.level;
    snap.exp = chosen.exp;
    snap.hp = chosen.hp;
    snap.goldMirror = chosen.goldMirror;
    snap.expMirror = chosen.expMirror;
    snap.lifeMirror = chosen.lifeMirror;
    snap.levelMirror = chosen.levelMirror;
    snap.cryptoRemaindersOk = chosen.cryptoRemaindersOk;
    snap.goldMirrorMatch = chosen.goldMirrorMatch;
    snap.expMirrorMatch = chosen.expMirrorMatch;
    snap.lifeMirrorMatch = chosen.lifeMirrorMatch;
    snap.cryptoM = chosen.M;
    snap.cryptoX = chosen.X;
    snap.mVecPlayerCount = chosen.mVecPlayerCount;
    snap.mirrorPlayerCount = chosen.mirrorPlayerCount;
    snap.shop = chosen.shop;
    snap.shopListSize = chosen.rawShopSize;

    bool matchInvalidated = false;
    if (!im.applyMatchIdentityAndPhase(chosen, snap, matchInvalidated)) {
        (void)matchInvalidated;
        return returnStale("match identity changed (CSoGame reused or new match); roots invalidated, re-poll required", false);
    }
    if (!im.lastTickMatchStringsComplete) {
        addW("room/battle strings unavailable; matchKey change check skipped this tick");
    }

    // Shared pool tree plane (failure degrades warnings + validForAuto only, never hard-blocks validForRead).
    bool poolFreshForAuto = false;
    std::vector<std::string> poolWarns;
    im.readPoolPlane(refreshPool, poolFreshForAuto, poolWarns);
    for (const auto& w : poolWarns) addW(w);
    snap.poolNodes = im.poolNodes;
    snap.levelWeightsPercent = im.levelWeightsPercent;
    snap.poolSummaryByQuality = im.poolSummaryByQuality;
    snap.lastPoolReadAtMs = im.lastPoolReadAtMs;
    snap.localLevelWeightsPercent.clear();
    if (snap.level >= 1) {
        const auto wit = snap.levelWeightsPercent.find(snap.level);
        if (wit != snap.levelWeightsPercent.end()) {
            snap.localLevelWeightsPercent.assign(wit->second.begin(), wit->second.end());
        }
    }

    // Shop catalog mapping, pool count mirror and revision/tokens.
    if (im.cat.loaded()) {
        std::unordered_set<int64_t> warnedShopConf;
        for (auto& slot : snap.shop) {
            const counter::UnitDefinition* ud = im.cat.findUnit(slot.definitionId);
            if (ud) {
                slot.name = ud->name;
                slot.costTier = ud->costTier;
                slot.star = ud->star;
                slot.poolKey = (ud->poolKey > 0) ? ud->poolKey : 0;
                slot.poolPriceMatchKnown = ud->shopPrice.has_value();
                slot.poolPriceMatch = (ud->shopPrice.has_value() && *ud->shopPrice == slot.cost);
            } else {
                slot.poolKey = 0;
                if (warnedShopConf.insert(slot.definitionId).second) {
                    addW("unmapped shop confID: " + std::to_string(slot.definitionId));
                }
            }
        }
    } else {
        addW("IdCatalog not loaded; shop poolKey/name mapping unavailable");
    }

    std::unordered_map<int64_t, int64_t> poolCountByConf;
    for (const auto& pn : snap.poolNodes) {
        if (pn.confID <= 0) continue;
        const auto it = poolCountByConf.find(pn.confID);
        if (it == poolCountByConf.end() || pn.mapKey == pn.confID) poolCountByConf[pn.confID] = pn.count;
    }
    int poolMirrorDiff = 0;
    for (auto& slot : snap.shop) {
        const auto it = poolCountByConf.find(slot.definitionId);
        if (it != poolCountByConf.end()) {
            slot.poolNodeCount = it->second;
            slot.poolNodeCountKnown = true;
        } else {
            slot.poolNodeCount = -1;
            slot.poolNodeCountKnown = false;
        }
        if (slot.poolNodeCountKnown && slot.poolNodeCount != slot.leftCount) ++poolMirrorDiff;
    }
    if (poolMirrorDiff > 0) {
        addW("shop _iLeftCount differs from pool m_iCount on " + std::to_string(poolMirrorDiff) +
             " slots (cross-hop timing or mirror update lag)");
    }

    const uint64_t shopFp = hashShopSemanticFp(snap.shop);
    if (!im.hasShopFp) {
        im.shopRevisionCounter = 1;
        im.lastShopSemanticFp = shopFp;
        im.hasShopFp = true;
    } else if (shopFp != im.lastShopSemanticFp) {
        ++im.shopRevisionCounter;
        im.lastShopSemanticFp = shopFp;
    }
    snap.shopRevision = im.shopRevisionCounter;

    uint64_t sh = 14695981039346656037ULL;
    fnv1aMix(sh, snap.csoAddr);
    fnv1aMix(sh, snap.playerMgrAddr);
    fnv1aMix(sh, static_cast<uint64_t>(static_cast<int64_t>(snap.mySeatId)));
    fnv1aMix(sh, static_cast<uint64_t>(static_cast<int64_t>(snap.gold)));
    fnv1aMix(sh, static_cast<uint64_t>(static_cast<int64_t>(snap.level)));
    fnv1aMix(sh, shopFp);
    snap.semanticHash = sh;

    for (auto& slot : snap.shop) {
        uint64_t tok = 14695981039346656037ULL;
        fnv1aMix(tok, im.sceneEpoch);
        fnv1aMix(tok, snap.shopRevision);
        fnv1aMix(tok, static_cast<uint64_t>(static_cast<int64_t>(slot.index)));
        fnv1aMix(tok, static_cast<uint64_t>(static_cast<int64_t>(slot.iPos)));
        fnv1aMix(tok, static_cast<uint64_t>(slot.definitionId));
        fnv1aMix(tok, static_cast<uint64_t>(static_cast<uint32_t>(slot.entityId)));
        fnv1aMix(tok, slot.bhAddr);
        if (tok == 0) tok = 1;
        slot.offerToken = tok;
    }

    // Players & normalized units (low-frequency cadence tied to refreshPool unless not yet cached).
    {
        std::vector<PlayerState> psOut;
        std::vector<UnitInstance> uOut;
        int benchCap = 0;
        std::vector<std::string> puWarns;
        const bool refreshUnits = refreshPool || !im.playersUnitsCacheValid;
        im.readPlayersAndUnits(chosen, drv::steadyNowMs(), refreshUnits, psOut, uOut, benchCap, puWarns);
        for (const auto& w : puWarns) addW(w);
        snap.players = std::move(psOut);
        snap.units = std::move(uOut);
        snap.benchCapacity = benchCap;
        snap.unitCap = -1;
    }

    // Optional refreshCost (CostData.CostValue) best-effort.
    snap.refreshCost.reset();
    if (im.o.cplRefreshCost >= 0 &&
        static_cast<size_t>(im.o.cplRefreshCost) + 8 <= chosen.localCplBody.size()) {
        const uint64_t cdVa = rdPod<uint64_t>(chosen.localCplBody.data(), chosen.localCplBody.size(),
                                              static_cast<size_t>(im.o.cplRefreshCost));
        if (drv::isAlignedUserPtr(cdVa)) {
            Batch rc;
            const size_t rcI = rc.add(cdVa, 0x40);
            if (rc.run(im.backend) && rc.ok(rcI)) {
                const uint64_t cdKlass = rc.get<uint64_t>(rcI, 0);
                const int32_t offCV = optOff(im.il2->fieldOffset(cdKlass, "CostValue"));
                if (offCV >= 0 && static_cast<size_t>(offCV) + 4 <= 0x40) {
                    const int32_t v = rc.get<int32_t>(rcI, static_cast<size_t>(offCV));
                    if (v >= 0 && v <= 1000) snap.refreshCost = v;
                }
            }
        }
    }

    if (!snap.expMirrorMatch) addW("exp mirror mismatch (diagnostic only; money mirror governs)");
    if (!snap.lifeMirrorMatch) addW("life mirror mismatch (diagnostic only; money mirror governs)");

    // UI cross-check plane (P1).
    if (im.cfg.enableUiCrossCheck) {
        im.readUiPlane(chosen, snap, snap.warnings, warnSeen);
        if (snap.uiGoldAvailable && !snap.uiGoldMatches) {
            snap.conflicts.push_back("UI gold text (\"" + snap.uiGoldText +
                                     "\") disagrees with decrypted logic gold (" + std::to_string(snap.gold) + ")");
        } else if (!snap.uiGoldAvailable) {
            addW("UI gold text unavailable or non-numeric (UI cross-check not ready)");
        }
    } else {
        snap.shopLockKnown = false;
        for (auto& slot : snap.shop) slot.shopLockedKnown = false;
    }

    snap.validForRead = true;
    snap.stale = false;
    snap.staleReason.clear();
    snap.inMatch = true;
    snap.layoutVerified = im.layoutVerifiedFlag;

    if (warnDoubleDisabled) {
        addW("stabilizeGapMs=0: single-pass read (double-read stability check skipped)");
    } else if (!doubleReadStable) {
        addW("double-read semantic signature unstable after retries; published read-only degraded snapshot");
    }

    const uint64_t durSoFar = drv::steadyNowMs() - t0;
    bool autoOk = im.cfg.enableAutoEligibility;
    autoOk = autoOk && snap.validForRead && !snap.stale && snap.layoutVerified;
    autoOk = autoOk && doubleReadStable;
    autoOk = autoOk && (snap.phase == Phase::Planning) && snap.turnState == 3 &&
             snap.shopListSize > 0 && !snap.shop.empty();
    autoOk = autoOk && (durSoFar <= im.cfg.maxSnapshotBudgetMs);
    autoOk = autoOk && poolFreshForAuto;

    if (snap.uiGoldAvailable && !snap.uiGoldMatches) autoOk = false;
    if (im.cfg.requireUiGoldForAuto && !(snap.uiGoldAvailable && snap.uiGoldMatches)) autoOk = false;

    if (!snap.shop.empty() && snap.uiShopSlotsChecked >= static_cast<int>(snap.shop.size())) {
        if (snap.uiShopSlotsMatched != snap.uiShopSlotsChecked) autoOk = false;
        for (const auto& slot : snap.shop) {
            if (!slot.uiSlotMatched || !slot.uiMoneyMatches) {
                autoOk = false;
                break;
            }
        }
    } else if (!snap.shop.empty() && im.cfg.enableUiCrossCheck) {
        addW("UI HeroRoot slots not fully cross-checked yet (fewer checked slots than logical shop)");
    }

    snap.layoutVerified = im.layoutVerifiedFlag;
    snap.validForAuto = autoOk;
    im.finalizeSnapshot(snap, t0, io0);
    im.err.clear();
    return snap;
}

} // namespace jcc::game
