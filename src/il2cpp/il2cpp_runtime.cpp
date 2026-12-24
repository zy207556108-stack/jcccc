#include "il2cpp/il2cpp_runtime.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace jcc::il2cpp {
namespace {

constexpr size_t kClassHeaderBytes = 0x140;
constexpr size_t kMaxStringChunk = 96;
constexpr uint16_t kMaxFieldCount = 1024;
constexpr size_t kMaxHeaderChain = 32;
constexpr size_t kHeaderBatch = 8000;
constexpr size_t kFieldBatch = 4000;
constexpr uint64_t kMaxFieldOffset = 0x100000ULL;
constexpr uint64_t kMaxMapEntries = 200000ULL;

template <typename T>
T loadPod(const uint8_t* p) {
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

template <typename T>
bool loadPodAt(const uint8_t* buf, size_t bufSize, uint64_t offset, T& out) {
    if (offset > bufSize || sizeof(T) > bufSize - static_cast<size_t>(offset)) return false;
    std::memcpy(&out, buf + static_cast<size_t>(offset), sizeof(T));
    return true;
}

size_t pageLeftBytes(uint64_t va) {
    return static_cast<size_t>(0x1000ULL - (va & 0xFFFULL));
}

bool parseCStringBuffer(const uint8_t* buf, size_t n, bool allowEmpty, std::string& out) {
    size_t z = 0;
    while (z < n && buf[z] != 0) ++z;
    if (z == n) return false;
    if (z == 0 && !allowEmpty) return false;
    for (size_t i = 0; i < z; ++i) {
        const uint8_t c = buf[i];
        if (c < 0x20u || c == 0x7Fu) return false;
    }
    out.assign(reinterpret_cast<const char*>(buf), z);
    return true;
}

void appendUtf8(std::string& out, uint32_t cp) {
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

bool decodeUtf16LeStrict(const uint8_t* bytes, size_t unitCount, std::string& out) {
    for (size_t i = 0; i < unitCount; ++i) {
        const uint32_t u = static_cast<uint32_t>(bytes[i * 2]) |
                           (static_cast<uint32_t>(bytes[i * 2 + 1]) << 8);
        if (u >= 0xD800u && u <= 0xDBFFu) {
            if (i + 1 >= unitCount) return false;
            const uint32_t lo = static_cast<uint32_t>(bytes[(i + 1) * 2]) |
                                (static_cast<uint32_t>(bytes[(i + 1) * 2 + 1]) << 8);
            if (lo < 0xDC00u || lo > 0xDFFFu) return false;
            const uint32_t cp = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
            appendUtf8(out, cp);
            ++i;
        } else if (u >= 0xDC00u && u <= 0xDFFFu) {
            return false;
        } else {
            appendUtf8(out, u);
        }
    }
    return true;
}

bool readCStringStrict(drv::IReadBackend& backend, uint64_t va, std::string& out, size_t maxLen) {
    out.clear();
    if (!drv::isUserVa(va) || maxLen == 0) return false;
    if (maxLen > 4096) maxLen = 4096;

    std::vector<uint8_t> acc;
    acc.reserve(maxLen < 256 ? maxLen : 256);
    size_t total = 0;
    while (total < maxLen) {
        const uint64_t cur = va + static_cast<uint64_t>(total);
        const size_t n = std::min({maxLen - total, pageLeftBytes(cur)});
        std::vector<uint8_t> buf(n);
        if (!backend.read(cur, buf.data(), n)) {
            out.clear();
            return false;
        }
        for (size_t i = 0; i < n; ++i) {
            const uint8_t c = buf[i];
            if (c == 0) {
                out.assign(acc.begin(), acc.end());
                return true;
            }
            if (c < 0x20u || c == 0x7Fu) {
                out.clear();
                return false;
            }
            acc.push_back(c);
        }
        total += n;
    }
    out.clear();
    return false;
}

bool readIl2CppStringStrict(drv::IReadBackend& backend, uint64_t strObj, std::string& outUtf8,
                            uint32_t maxChars) {
    outUtf8.clear();
    if (!drv::isUserVa(strObj)) return false;
    int32_t length = 0;
    if (!backend.read(strObj + 0x10, &length, sizeof(length))) return false;
    if (length < 0 || static_cast<uint32_t>(length) > maxChars) return false;
    if (length == 0) return true;

    const size_t units = static_cast<size_t>(length);
    std::vector<uint8_t> raw(units * 2);
    if (!backend.read(strObj + 0x14, raw.data(), raw.size())) return false;

    std::string decoded;
    decoded.reserve(units * 2);
    if (!decodeUtf16LeStrict(raw.data(), units, decoded)) return false;
    outUtf8 = std::move(decoded);
    return true;
}

} // namespace

struct Il2CppRuntime::Impl {
    struct ListLayout {
        int32_t itemsOff = 0x10;
        int32_t sizeOff = 0x18;
        bool valid = false;
    };

    drv::IReadBackend& backend;
    Il2CppOffsets off;
    uint64_t gaBase = 0, gaSize = 0;
    MetadataAnchors anchors{};
    bool bound = false;
    bool ccLoaded = false;

    std::map<uint64_t, ClassInfo> classes;
    std::vector<uint64_t> classCacheKlasses;
    std::map<uint64_t, std::vector<FieldEntry>> ownFieldsCache;
    std::map<uint64_t, std::vector<FieldEntry>> allInstCache, allStaticCache;
    std::unordered_map<uint64_t, bool> subclassCache;
    std::map<uint64_t, ListLayout> listLayouts;

    Impl(drv::IReadBackend& b, const Il2CppOffsets& o) : backend(b), off(o) {}

    void clearCaches() {
        classes.clear();
        classCacheKlasses.clear();
        ownFieldsCache.clear();
        allInstCache.clear();
        allStaticCache.clear();
        subclassCache.clear();
        listLayouts.clear();
        ccLoaded = false;
    }

    MetadataAnchors readAnchors() const {
        MetadataAnchors a{};
        if (gaBase == 0) return a;

        uint16_t mz = 0;
        if (backend.read(gaBase, &mz, sizeof(mz))) a.mzOk = (mz == 0x5A4Du);

        uint64_t metaPtr = 0;
        if (backend.read(gaBase + off.globalMetadataSlotRva, &metaPtr, sizeof(metaPtr))) {
            a.globalMetadata = metaPtr;
            if (metaPtr != 0) {
                uint8_t hdr[8]{};
                if (backend.read(metaPtr, hdr, sizeof(hdr))) {
                    a.metadataMagic = loadPod<uint32_t>(hdr);
                    a.metadataVersion = loadPod<uint32_t>(hdr + 4);
                }
            }
        }

        uint64_t ccPtr = 0;
        if (backend.read(gaBase + off.classCacheSlotRva, &ccPtr, sizeof(ccPtr))) {
            a.classCachePtr = ccPtr;
        }

        uint64_t ab = 0, ae = 0;
        const bool okB = backend.read(gaBase + off.asmVecBeginRva, &ab, sizeof(ab));
        const bool okE = backend.read(gaBase + off.asmVecEndRva, &ae, sizeof(ae));
        a.asmBegin = okB ? ab : 0;
        a.asmEnd = okE ? ae : 0;
        if (okB && okE && ae >= ab && (ae - ab) % 8ULL == 0) {
            const uint64_t count = (ae - ab) / 8ULL;
            if (count <= 0xFFFFFFFFULL) a.asmCount = static_cast<uint32_t>(count);
        }
        return a;
    }

    bool ensureHeadersInternal(const std::vector<uint64_t>& klassAddrs) {
        std::vector<uint64_t> todo;
        todo.reserve(klassAddrs.size());
        for (uint64_t k : klassAddrs) {
            if (k == 0) continue;
            const auto it = classes.find(k);
            if (it != classes.end() && it->second.headerValid) continue;
            todo.push_back(k);
        }
        std::sort(todo.begin(), todo.end());
        todo.erase(std::unique(todo.begin(), todo.end()), todo.end());

        for (size_t base = 0; base < todo.size(); base += kHeaderBatch) {
            const size_t end = std::min(todo.size(), base + kHeaderBatch);
            const size_t n = end - base;

            std::vector<std::array<uint8_t, kClassHeaderBytes>> bufs(n);
            std::vector<drv::ScatterEntry> entries;
            entries.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                const uint64_t k = todo[base + i];
                if (!drv::isUserVa(k)) continue;
                entries.push_back(drv::ScatterEntry{k, bufs[i].data(), kClassHeaderBytes, false});
            }
            if (!entries.empty() && !backend.readScatter(entries)) return false;

            struct PendingName {
                size_t idx;
                uint64_t np;
                uint64_t nsp;
            };
            std::vector<ClassInfo> infos(n);
            std::vector<bool> headerCandidate(n, false);
            std::vector<PendingName> nameJobs;
            nameJobs.reserve(n);

            size_t eIdx = 0;
            for (size_t i = 0; i < n; ++i) {
                const uint64_t k = todo[base + i];
                ClassInfo ci{};
                ci.klass = k;
                infos[i] = ci;
                if (!drv::isUserVa(k)) continue;

                drv::ScatterEntry& se = entries[eIdx++];
                if (!se.ok) continue; // never guess from partial/unread header buffer

                const uint8_t* b = bufs[i].data();
                ClassInfo parsed{};
                parsed.klass = k;
                uint64_t namePtr = 0, nsPtr = 0, parent = 0, fieldsPtr = 0, staticFields = 0, image = 0;
                int32_t instSz = 0;
                uint16_t fc = 0;
                uint8_t initByte = 0;
                if (!loadPodAt(b, kClassHeaderBytes, off.klassImage, image) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassName, namePtr) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassNamespace, nsPtr) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassParent, parent) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassFieldsPtr, fieldsPtr) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassStaticFields, staticFields) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassInstanceSize, instSz) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassFieldCount, fc) ||
                    !loadPodAt(b, kClassHeaderBytes, off.klassInitByte, initByte)) {
                    continue;
                }

                if (!drv::isUserVa(namePtr) || fc > kMaxFieldCount) continue;
                if (fc > 0 && !drv::isUserVa(fieldsPtr)) continue;

                if (instSz < 0x10 || instSz > 0x100000) instSz = 0x40;
                if (parent != 0 && !drv::isUserVa(parent)) parent = 0;
                if (!drv::isUserVa(nsPtr)) nsPtr = 0;

                parsed.image = image;
                parsed.parentKlass = parent;
                parsed.fieldsPtr = fieldsPtr;
                parsed.staticFields = staticFields;
                parsed.instanceSize = instSz;
                parsed.fieldCount = fc;
                parsed.initByte = initByte;
                infos[i] = parsed;
                headerCandidate[i] = true;
                nameJobs.push_back(PendingName{i, namePtr, nsPtr});
            }

            if (nameJobs.empty()) {
                for (size_t i = 0; i < n; ++i) classes[todo[base + i]] = infos[i];
                continue;
            }

            const size_t m = nameJobs.size();
            std::vector<std::array<uint8_t, kMaxStringChunk>> nameBufs(m);
            std::vector<drv::ScatterEntry> nameEntries;
            nameEntries.reserve(m);
            for (size_t j = 0; j < m; ++j) {
                const uint64_t np = nameJobs[j].np;
                nameEntries.push_back(
                    drv::ScatterEntry{np, nameBufs[j].data(), std::min(kMaxStringChunk, pageLeftBytes(np)), false});
            }
            if (!backend.readScatter(nameEntries)) return false;

            std::vector<std::array<uint8_t, kMaxStringChunk>> nsBufs(m);
            std::vector<drv::ScatterEntry> nsEntries;
            nsEntries.reserve(m);
            for (size_t j = 0; j < m; ++j) {
                const uint64_t nsp = nameJobs[j].nsp;
                if (nsp == 0) continue;
                nsEntries.push_back(
                    drv::ScatterEntry{nsp, nsBufs[j].data(), std::min(kMaxStringChunk, pageLeftBytes(nsp)), false});
            }
            if (!nsEntries.empty() && !backend.readScatter(nsEntries)) return false;

            std::vector<uint8_t> nameOk(m, 0), nsOk(m, 1);
            for (size_t j = 0; j < m; ++j) {
                std::string s;
                if (nameEntries[j].ok &&
                    parseCStringBuffer(nameBufs[j].data(),
                                       std::min(kMaxStringChunk, pageLeftBytes(nameJobs[j].np)), false, s)) {
                    infos[nameJobs[j].idx].name = std::move(s);
                    nameOk[j] = 1;
                }
            }
            size_t nsIdx = 0;
            for (size_t j = 0; j < m; ++j) {
                const uint64_t nsp = nameJobs[j].nsp;
                if (nsp == 0) {
                    infos[nameJobs[j].idx].namespaceName.clear();
                    continue;
                }
                std::string s;
                nsOk[j] = 0;
                if (nsEntries[nsIdx].ok &&
                    parseCStringBuffer(nsBufs[j].data(),
                                       std::min(kMaxStringChunk, pageLeftBytes(nsp)), true, s)) {
                    infos[nameJobs[j].idx].namespaceName = std::move(s);
                    nsOk[j] = 1;
                }
                ++nsIdx;
            }

            std::vector<uint8_t> isNameJob(n, 0);
            for (size_t j = 0; j < m; ++j) isNameJob[nameJobs[j].idx] = 1;
            for (size_t j = 0; j < m; ++j) {
                const size_t i = nameJobs[j].idx;
                if (headerCandidate[i] && nameOk[j] && nsOk[j]) {
                    infos[i].headerValid = true;
                } else {
                    infos[i].headerValid = false;
                }
            }
            for (size_t i = 0; i < n; ++i) {
                ClassInfo& ci = infos[i];
                ci.headerValid = isNameJob[i] ? ci.headerValid : false;
                const uint64_t k = ci.klass;
                const auto prev = classes.find(k);
                const bool alreadyValid = (prev != classes.end() && prev->second.headerValid);
                classes[k] = ci;
                if (ci.headerValid && !alreadyValid) classCacheKlasses.push_back(k);
            }
        }
        return true;
    }

    // targets must already be headerValid in classes. Caches ownFieldsCache entries (incl. empty for fc==0).
    bool ensureFieldsForValid(const std::vector<uint64_t>& targets) {
        std::vector<uint64_t> todo;
        std::set<uint64_t> seen;
        bool allOk = true;
        for (uint64_t k : targets) {
            const auto ciIt = classes.find(k);
            if (ciIt == classes.end() || !ciIt->second.headerValid) {
                allOk = false;
                continue;
            }
            if (ownFieldsCache.find(k) != ownFieldsCache.end()) continue;
            if (!seen.insert(k).second) continue;
            if (ciIt->second.fieldCount == 0) {
                ownFieldsCache[k] = {};
            } else {
                todo.push_back(k);
            }
        }

        struct Row {
            uint64_t np = 0, tp = 0;
            int32_t offset = 0;
        };
        struct KlassRows {
            uint64_t k = 0;
            std::vector<Row> rows;
        };

        for (size_t base = 0; base < todo.size(); base += kFieldBatch) {
            const size_t end = std::min(todo.size(), base + kFieldBatch);
            const size_t n = end - base;

            std::vector<std::vector<uint8_t>> bufs(n);
            std::vector<drv::ScatterEntry> entries;
            entries.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                const ClassInfo& ci = classes[todo[base + i]];
                const uint64_t stride = off.fieldStride ? off.fieldStride : 0x20ULL;
                const size_t bytes = static_cast<size_t>(ci.fieldCount) * static_cast<size_t>(stride);
                bufs[i].assign(bytes, 0);
                entries.push_back(drv::ScatterEntry{ci.fieldsPtr, bufs[i].data(), bytes, false});
            }
            if (!backend.readScatter(entries)) return false;

            std::vector<KlassRows> parsed(n);
            std::set<uint64_t> npSet, tpSet;
            for (size_t i = 0; i < n; ++i) {
                const uint64_t k = todo[base + i];
                if (!entries[i].ok) {
                    allOk = false; // do not cache failed FieldInfo array; allow retry
                    continue;
                }
                const uint16_t fc = classes[k].fieldCount;
                const uint64_t stride = off.fieldStride ? off.fieldStride : 0x20ULL;
                parsed[i].k = k;
                parsed[i].rows.resize(fc);
                for (uint16_t r = 0; r < fc; ++r) {
                    const uint64_t pos = static_cast<uint64_t>(r) * stride;
                    Row row{};
                    loadPodAt(bufs[i].data(), bufs[i].size(), pos + off.fieldName, row.np);
                    loadPodAt(bufs[i].data(), bufs[i].size(), pos + off.fieldType, row.tp);
                    loadPodAt(bufs[i].data(), bufs[i].size(), pos + off.fieldOffset, row.offset);
                    parsed[i].rows[r] = row;
                    if (drv::isUserVa(row.np)) npSet.insert(row.np);
                    if (drv::isUserVa(row.tp)) tpSet.insert(row.tp);
                }
            }

            const std::vector<uint64_t> nps(npSet.begin(), npSet.end());
            std::map<uint64_t, std::string> fieldNames;
            for (size_t b0 = 0; b0 < nps.size(); b0 += 12000) {
                const size_t bEnd = std::min(nps.size(), b0 + 12000);
                const size_t m = bEnd - b0;
                std::vector<std::array<uint8_t, kMaxStringChunk>> nbuf(m);
                std::vector<drv::ScatterEntry> ne;
                ne.reserve(m);
                for (size_t j = 0; j < m; ++j) {
                    ne.push_back(drv::ScatterEntry{nps[b0 + j], nbuf[j].data(),
                                                  std::min(kMaxStringChunk, pageLeftBytes(nps[b0 + j])), false});
                }
                if (!backend.readScatter(ne)) return false;
                for (size_t j = 0; j < m; ++j) {
                    std::string s;
                    const size_t chunk = std::min(kMaxStringChunk, pageLeftBytes(nps[b0 + j]));
                    if (!ne[j].ok || !parseCStringBuffer(nbuf[j].data(), chunk, true, s)) s.clear();
                    fieldNames[nps[b0 + j]] = std::move(s);
                }
            }

            const std::vector<uint64_t> tps(tpSet.begin(), tpSet.end());
            std::map<uint64_t, uint32_t> typeT8;
            for (size_t b0 = 0; b0 < tps.size(); b0 += 12000) {
                const size_t bEnd = std::min(tps.size(), b0 + 12000);
                const size_t m = bEnd - b0;
                std::vector<std::array<uint8_t, 4>> tbuf(m);
                std::vector<drv::ScatterEntry> te;
                te.reserve(m);
                for (size_t j = 0; j < m; ++j) {
                    te.push_back(drv::ScatterEntry{tps[b0 + j] + 8, tbuf[j].data(), 4, false});
                }
                if (!backend.readScatter(te)) return false;
                for (size_t j = 0; j < m; ++j) {
                    typeT8[tps[b0 + j]] = te[j].ok ? loadPod<uint32_t>(tbuf[j].data()) : 0u;
                }
            }

            for (size_t i = 0; i < n; ++i) {
                if (parsed[i].k == 0) continue;
                std::vector<FieldEntry> out;
                out.reserve(parsed[i].rows.size());
                for (const Row& r : parsed[i].rows) {
                    FieldEntry fe{};
                    const auto nit = fieldNames.find(r.np);
                    if (nit != fieldNames.end()) fe.name = nit->second;
                    const auto tit = typeT8.find(r.tp);
                    const uint32_t t8 = (tit != typeT8.end()) ? tit->second : 0u;
                    fe.attrs = static_cast<uint16_t>(t8 & 0xFFFFu);
                    fe.typeEnum = static_cast<uint8_t>((t8 >> 16) & 0xFFu);
                    fe.typePtr = r.tp;
                    fe.offset = r.offset;
                    out.push_back(std::move(fe));
                }
                ownFieldsCache[parsed[i].k] = std::move(out);
            }
        }
        return allOk;
    }

    void buildChain(uint64_t k, std::vector<uint64_t>& chain, bool includeSelf = true) {
        chain.clear();
        if (k == 0) return;
        std::unordered_set<uint64_t> seen;
        uint64_t cur = k;
        while (cur != 0 && chain.size() < kMaxHeaderChain) {
            if (!seen.insert(cur).second) break;
            const auto it = classes.find(cur);
            const ClassInfo* ci = nullptr;
            if (it != classes.end() && it->second.headerValid) {
                ci = &it->second;
            } else {
                ensureHeadersInternal({cur});
                const auto it2 = classes.find(cur);
                if (it2 == classes.end() || !it2->second.headerValid) break;
                ci = &it2->second;
            }
            if (includeSelf || cur != k) chain.push_back(cur);
            cur = ci->parentKlass;
        }
    }

    bool isBackingFieldName(const std::string& s) const {
        static const std::string suffix = ">k__BackingField";
        return s.size() >= suffix.size() + 2 && s.front() == '<' &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }

    bool matchFieldExact(const std::vector<FieldEntry>& fields, const std::string& name, bool staticOnly,
                         std::optional<int32_t>& result) const {
        for (const FieldEntry& f : fields) {
            if (f.name == name) {
                if (staticOnly ? !f.isStatic() : f.isStatic()) continue;
                if (f.offset < 0 || static_cast<uint64_t>(f.offset) >= kMaxFieldOffset) continue;
                result = f.offset;
                return true;
            }
        }
        return false;
    }

    ListLayout listLayoutFor(uint64_t listKlass) {
        const auto cached = listLayouts.find(listKlass);
        if (cached != listLayouts.end() && cached->second.valid) return cached->second;

        ListLayout layout{};
        layout.valid = false;
        if (!drv::isUserVa(listKlass)) return layout;

        const ClassInfo* ci = classInfoFor(listKlass);
        if (!ci || !ci->headerValid) return layout;
        ensureFieldsForValid({listKlass});
        const auto fit = ownFieldsCache.find(listKlass);
        if (fit == ownFieldsCache.end()) return layout;
        const std::vector<FieldEntry>& fields = fit->second;

        auto findInst = [&](const char* preferred, const char* alias, int32_t& outOff) -> bool {
            for (const char* want : {preferred, alias}) {
                if (!want) continue;
                for (const FieldEntry& f : fields) {
                    if (!f.isStatic() && f.name == want && f.offset >= 0 && f.offset < 0x10000) {
                        outOff = f.offset;
                        return true;
                    }
                }
            }
            return false;
        };

        int32_t itemsOff = 0x10, sizeOff = 0x18;
        if (!findInst("_items", "items", itemsOff) || !findInst("_size", "size", sizeOff)) {
            return layout;
        }
        layout.itemsOff = itemsOff;
        layout.sizeOff = sizeOff;
        layout.valid = true;
        listLayouts[listKlass] = layout;
        return layout;
    }

    const ClassInfo* classInfoFor(uint64_t klass) {
        if (klass == 0) return nullptr;
        auto it = classes.find(klass);
        if (it != classes.end()) return &it->second;
        ensureHeadersInternal({klass});
        it = classes.find(klass);
        return it == classes.end() ? nullptr : &it->second;
    }

    const std::vector<FieldEntry>* ownFieldsFor(uint64_t klass) {
        if (klass == 0) return nullptr;
        auto it = ownFieldsCache.find(klass);
        if (it != ownFieldsCache.end()) return &it->second;
        const ClassInfo* ci = classInfoFor(klass);
        if (!ci || !ci->headerValid) return nullptr;
        ensureFieldsForValid({klass});
        it = ownFieldsCache.find(klass);
        return it == ownFieldsCache.end() ? nullptr : &it->second;
    }

    bool readListCommon(uint64_t listObj, uint32_t maxCount, size_t elemSize,
                        std::vector<uint64_t>* outPtr, std::vector<int32_t>* outInt) {
        if (!drv::isUserVa(listObj)) return false;
        uint64_t listKlass = 0;
        if (!backend.read(listObj, &listKlass, sizeof(listKlass)) || !drv::isUserVa(listKlass)) return false;

        const ListLayout layout = listLayoutFor(listKlass);
        if (!layout.valid || layout.itemsOff < 0 || layout.sizeOff < 0) return false;

        const size_t hdrSize = std::max({static_cast<size_t>(layout.itemsOff) + 8,
                                        static_cast<size_t>(layout.sizeOff) + 4, static_cast<size_t>(0x20)});
        if (hdrSize > 0x20000) return false;
        std::vector<uint8_t> hdr(hdrSize, 0);
        if (!backend.read(listObj, hdr.data(), hdr.size())) return false;

        const uint64_t items = loadPod<uint64_t>(hdr.data() + layout.itemsOff);
        const int32_t size = loadPod<int32_t>(hdr.data() + layout.sizeOff);
        if (size < 0 || static_cast<uint32_t>(size) > maxCount) return false;
        if (size == 0) return true;

        if (!drv::isUserVa(items)) return false;
        uint64_t ml = 0;
        if (!backend.read(items + 0x18, &ml, sizeof(ml))) return false;
        const uint64_t mlCap = std::max<uint64_t>(maxCount, 65536ULL);
        if (ml == 0 || ml < static_cast<uint64_t>(size) || ml > mlCap) return false;

        const size_t bytes = static_cast<size_t>(size) * elemSize;
        if (bytes == 0 || bytes > mlCap * 8ULL) return false;
        std::vector<uint8_t> raw(bytes);
        if (!backend.read(items + 0x20, raw.data(), bytes)) return false;

        if (outPtr) {
            outPtr->reserve(static_cast<size_t>(size));
            for (int32_t i = 0; i < size; ++i) {
                outPtr->push_back(loadPod<uint64_t>(raw.data() + static_cast<size_t>(i) * 8));
            }
        } else if (outInt) {
            outInt->reserve(static_cast<size_t>(size));
            for (int32_t i = 0; i < size; ++i) {
                outInt->push_back(loadPod<int32_t>(raw.data() + static_cast<size_t>(i) * 4));
            }
        }
        return true;
    }

    template <typename TValue, typename EmitFn>
    bool readMapCommon(uint64_t mapObj, uint32_t maxCount, size_t stride, EmitFn emitEntry,
                       std::vector<std::pair<int32_t, TValue>>& out) {
        out.clear();
        if (!drv::isUserVa(mapObj) || stride < 0x18) return false;

        uint8_t hdr[0x60]{};
        if (!backend.read(mapObj, hdr, sizeof(hdr))) return false;
        const uint64_t arr = loadPod<uint64_t>(hdr + 0x10);
        const int32_t cnt = loadPod<int32_t>(hdr + 0x40);
        const int32_t head = loadPod<int32_t>(hdr + 0x50);

        if (cnt < 0 || static_cast<uint32_t>(cnt) > maxCount) return false;
        if (cnt == 0) return true;
        if (head < 0 || !drv::isUserVa(arr)) return false;

        uint64_t ml = 0;
        if (!backend.read(arr + 0x18, &ml, sizeof(ml))) return false;
        if (ml == 0 || ml > kMaxMapEntries || ml < static_cast<uint64_t>(cnt)) return false;

        const size_t rawBytes = static_cast<size_t>(ml) * stride;
        std::vector<uint8_t> raw(rawBytes);
        if (!backend.read(arr + 0x20, raw.data(), rawBytes)) return false;

        std::vector<uint8_t> visited(static_cast<size_t>(ml), 0);
        int64_t idx = head;
        while (out.size() < static_cast<size_t>(cnt)) {
            if (idx < 0 || static_cast<uint64_t>(idx) >= ml) return false;
            const size_t uidx = static_cast<size_t>(idx);
            if (visited[uidx]) return false;
            visited[uidx] = 1;

            const uint8_t* e = raw.data() + uidx * stride;
            emitEntry(e, out);
            const int32_t next = loadPod<int32_t>(e + 0x0C);
            if (next == -1) break;
            idx = next;
        }

        if (out.size() != static_cast<size_t>(cnt)) {
            out.clear();
            return false;
        }
        return true;
    }
};

Il2CppRuntime::Il2CppRuntime(drv::IReadBackend& backend, Il2CppOffsets offsets)
    : impl_(std::make_unique<Impl>(backend, offsets)) {}

Il2CppRuntime::~Il2CppRuntime() = default;

bool Il2CppRuntime::bind(uint64_t gameAssemblyBase, uint64_t gameAssemblySize) {
    impl_->gaBase = gameAssemblyBase;
    impl_->gaSize = gameAssemblySize;
    impl_->clearCaches();
    impl_->anchors = impl_->readAnchors();
    impl_->bound = impl_->anchors.pass();
    return impl_->bound;
}

bool Il2CppRuntime::verifyAnchors() {
    if (impl_->gaBase == 0) return false;
    impl_->anchors = impl_->readAnchors();
    impl_->bound = impl_->anchors.pass();
    return impl_->bound;
}

uint64_t Il2CppRuntime::gaBase() const { return impl_->gaBase; }
uint64_t Il2CppRuntime::gaSize() const { return impl_->gaSize; }
const MetadataAnchors& Il2CppRuntime::anchors() const { return impl_->anchors; }

void Il2CppRuntime::clearCaches() { impl_->clearCaches(); }

bool Il2CppRuntime::loadClassCache(size_t maxSlots) {
    if (impl_->ccLoaded) return true;

    uint64_t clsCachePtr = impl_->anchors.classCachePtr;
    if (clsCachePtr == 0 && impl_->gaBase != 0) {
        uint64_t p = 0;
        if (impl_->backend.read(impl_->gaBase + impl_->off.classCacheSlotRva, &p, sizeof(p))) {
            clsCachePtr = p;
            impl_->anchors.classCachePtr = p;
        }
    }
    if (!drv::isUserVa(clsCachePtr)) return false;
    if (maxSlots > (size_t(1) << 26)) return false; // 512M slots upper guard against absurd allocation

    std::vector<uint8_t> raw(maxSlots * sizeof(uint64_t));
    constexpr size_t kChunk = 0x10000; // 64KB chunks
    for (size_t done = 0; done < raw.size(); ) {
        const size_t n = std::min(kChunk, raw.size() - done);
        if (!impl_->backend.read(clsCachePtr + done, raw.data() + done, n)) return false;
        done += n;
    }

    std::vector<uint64_t> candidates;
    candidates.reserve(std::min<size_t>(maxSlots, 65536));
    for (size_t i = 0; i < maxSlots; ++i) {
        const uint64_t k = loadPod<uint64_t>(raw.data() + i * sizeof(uint64_t));
        if (drv::isUserVa(k) && (k & 7ULL) == 0) candidates.push_back(k);
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    const bool transportOk = impl_->ensureHeadersInternal(candidates);
    impl_->ensureFieldsForValid(candidates);
    if (!transportOk) return false;

    impl_->ccLoaded = true;
    return true;
}

bool Il2CppRuntime::classCacheLoaded() const { return impl_->ccLoaded; }

size_t Il2CppRuntime::cachedClassCount() const { return impl_->classCacheKlasses.size(); }

bool Il2CppRuntime::ensureKlasses(const std::vector<uint64_t>& klassAddrs, bool needFields) {
    if (!impl_->ensureHeadersInternal(klassAddrs)) return false;
    bool allOk = true;
    std::vector<uint64_t> validTargets;
    for (uint64_t k : klassAddrs) {
        const auto it = impl_->classes.find(k);
        if (it == impl_->classes.end() || !it->second.headerValid) {
            allOk = false;
        } else {
            validTargets.push_back(k);
        }
    }
    if (needFields && !validTargets.empty()) {
        if (!impl_->ensureFieldsForValid(validTargets)) allOk = false;
    }
    return allOk;
}

bool Il2CppRuntime::ensureFields(const std::vector<uint64_t>& klassAddrs) {
    if (klassAddrs.empty()) return true;
    for (uint64_t k : klassAddrs) {
        if (!impl_->classInfoFor(k)) return false;
    }
    return impl_->ensureFieldsForValid(klassAddrs);
}

const ClassInfo* Il2CppRuntime::classInfo(uint64_t klass) { return impl_->classInfoFor(klass); }

const std::vector<FieldEntry>* Il2CppRuntime::ownFields(uint64_t klass) {
    return impl_->ownFieldsFor(klass);
}

std::vector<FieldEntry> Il2CppRuntime::allInstanceFields(uint64_t klass) {
    std::vector<FieldEntry> out;
    if (klass == 0) return out;
    std::vector<uint64_t> chain; // derived -> base
    impl_->buildChain(klass, chain, true);
    impl_->ensureFieldsForValid(chain);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const std::vector<FieldEntry>* f = impl_->ownFieldsFor(*it);
        if (!f) continue;
        for (const FieldEntry& fe : *f) {
            if (!fe.isStatic()) out.push_back(fe);
        }
    }
    return out;
}

std::vector<FieldEntry> Il2CppRuntime::allStaticFields(uint64_t klass) {
    std::vector<FieldEntry> out;
    if (klass == 0) return out;
    std::vector<uint64_t> chain; // derived -> base
    impl_->buildChain(klass, chain, true);
    impl_->ensureFieldsForValid(chain);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        const std::vector<FieldEntry>* f = impl_->ownFieldsFor(*it);
        if (!f) continue;
        for (const FieldEntry& fe : *f) {
            if (fe.isStatic()) out.push_back(fe);
        }
    }
    return out;
}

bool Il2CppRuntime::isSubclassOf(uint64_t klass, uint64_t baseKlass) {
    if (klass == 0 || baseKlass == 0) return false;
    std::unordered_set<uint64_t> seen;
    uint64_t cur = klass;
    size_t steps = 0;
    while (cur != 0 && steps < kMaxHeaderChain) {
        if (!seen.insert(cur).second) return false;
        const ClassInfo* ci = impl_->classInfoFor(cur);
        if (!ci || !ci->headerValid) return false;
        if (cur == baseKlass) return true;
        cur = ci->parentKlass;
        ++steps;
    }
    return false;
}

// namespaceName non-empty filters by exact namespace; empty namespaceName matches any namespace.
uint64_t Il2CppRuntime::findClass(const std::string& name, const std::string& namespaceName,
                                  uint16_t minFieldCount) const {
    std::vector<std::pair<uint16_t, uint64_t>> matches;
    for (const auto& kv : impl_->classes) {
        const ClassInfo& ci = kv.second;
        if (!ci.headerValid || ci.name != name || ci.fieldCount < minFieldCount) continue;
        if (!namespaceName.empty() && ci.namespaceName != namespaceName) continue;
        matches.emplace_back(ci.fieldCount, kv.first);
    }
    if (matches.empty()) return 0;
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });
    return matches.front().second;
}

std::vector<uint64_t> Il2CppRuntime::findClasses(const std::string& name, uint16_t minFieldCount) const {
    std::vector<std::pair<uint16_t, uint64_t>> matches;
    for (const auto& kv : impl_->classes) {
        const ClassInfo& ci = kv.second;
        if (!ci.headerValid || ci.name != name || ci.fieldCount < minFieldCount) continue;
        matches.emplace_back(ci.fieldCount, kv.first);
    }
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });
    std::vector<uint64_t> out;
    out.reserve(matches.size());
    for (const auto& m : matches) out.push_back(m.second);
    return out;
}

std::optional<int32_t> Il2CppRuntime::fieldOffset(uint64_t klass, const std::string& nameOrProperty,
                                                  bool staticOnly) {
    if (klass == 0 || nameOrProperty.empty()) return std::nullopt;
    std::vector<uint64_t> chain; // derived -> base: derived fields hide base fields
    impl_->buildChain(klass, chain, true);
    impl_->ensureFieldsForValid(chain);

    const bool alreadyBacking = impl_->isBackingFieldName(nameOrProperty);
    const std::string backing = "<" + nameOrProperty + ">k__BackingField";
    for (uint64_t c : chain) {
        const std::vector<FieldEntry>* f = impl_->ownFieldsFor(c);
        if (!f) continue;
        std::optional<int32_t> result;
        if (impl_->matchFieldExact(*f, nameOrProperty, staticOnly, result)) return result;
        if (!alreadyBacking && impl_->matchFieldExact(*f, backing, staticOnly, result)) return result;
    }
    return std::nullopt;
}

std::optional<uint64_t> Il2CppRuntime::staticFieldAddress(uint64_t klass, const std::string& name) {
    // IL2CPP static storage lives on the DECLARING class (FieldInfo.parent), not on a derived class.
    std::vector<uint64_t> chain; // derived -> base
    impl_->buildChain(klass, chain, true);
    impl_->ensureFieldsForValid(chain);
    const std::string backing = "<" + name + ">k__BackingField";
    const bool queryIsBacking = name.size() > 16 && name.rfind("<", 0) == 0;
    for (uint64_t c : chain) {
        const ClassInfo* ci = impl_->classInfoFor(c);
        if (!ci || !ci->headerValid) continue;
        const std::vector<FieldEntry>* fields = impl_->ownFieldsFor(c);
        if (!fields) continue;
        const FieldEntry* hit = nullptr;
        for (const FieldEntry& f : *fields) {
            if (f.isStatic() && f.name == name) { hit = &f; break; }
        }
        if (!hit && !queryIsBacking) {
            for (const FieldEntry& f : *fields) {
                if (f.isStatic() && f.name == backing) { hit = &f; break; }
            }
        }
        if (!hit || hit->offset < 0 || static_cast<uint64_t>(hit->offset) >= kMaxFieldOffset) continue;
        if (!drv::isUserVa(ci->staticFields)) continue;
        const uint64_t addr = ci->staticFields + static_cast<uint64_t>(hit->offset);
        if (!drv::isUserVa(addr)) continue;
        return addr;
    }
    return std::nullopt;
}

bool Il2CppRuntime::readListPtr(uint64_t listObj, std::vector<uint64_t>& outElems, uint32_t maxCount) {
    outElems.clear();
    if (!impl_->readListCommon(listObj, maxCount, 8, &outElems, nullptr)) {
        outElems.clear();
        return false;
    }
    return true;
}

bool Il2CppRuntime::readListInt32(uint64_t listObj, std::vector<int32_t>& outVals, uint32_t maxCount) {
    outVals.clear();
    if (!impl_->readListCommon(listObj, maxCount, 4, nullptr, &outVals)) {
        outVals.clear();
        return false;
    }
    return true;
}

bool Il2CppRuntime::readMapIntPtr(uint64_t mapObj, std::vector<std::pair<int32_t, uint64_t>>& out,
                                  uint32_t maxCount) {
    out.clear();
    if (!impl_->readMapCommon<uint64_t>(
            mapObj, maxCount, 0x20,
            [](const uint8_t* e, std::vector<std::pair<int32_t, uint64_t>>& dst) {
                dst.emplace_back(loadPod<int32_t>(e + 0x00), loadPod<uint64_t>(e + 0x10));
            },
            out)) {
        out.clear();
        return false;
    }
    return true;
}

bool Il2CppRuntime::readMapIntInt(uint64_t mapObj, std::vector<std::pair<int32_t, int32_t>>& out,
                                  uint32_t maxCount) {
    out.clear();
    if (!impl_->readMapCommon<int32_t>(
            mapObj, maxCount, 0x18,
            [](const uint8_t* e, std::vector<std::pair<int32_t, int32_t>>& dst) {
                dst.emplace_back(loadPod<int32_t>(e + 0x10), loadPod<int32_t>(e + 0x14));
            },
            out)) {
        out.clear();
        return false;
    }
    return true;
}

bool Il2CppRuntime::readCString(uint64_t va, std::string& out, size_t maxLen) {
    return readCStringStrict(impl_->backend, va, out, maxLen);
}

bool Il2CppRuntime::readIl2CppString(uint64_t strObj, std::string& outUtf8, uint32_t maxChars) {
    return readIl2CppStringStrict(impl_->backend, strObj, outUtf8, maxChars);
}

bool Il2CppRuntime::readRaw(uint64_t va, void* dst, size_t size) {
    return impl_->backend.read(va, dst, size);
}

bool Il2CppRuntime::scatterRaw(std::vector<drv::ScatterEntry>& entries) {
    return impl_->backend.readScatter(entries);
}

} // namespace jcc::il2cpp
