#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "il2cpp/il2cpp_runtime.h"
#include "mock_read_backend.h"

namespace {

using jcc::drv::ScatterEntry;
using jcc::il2cpp::ClassInfo;
using jcc::il2cpp::FieldEntry;
using jcc::il2cpp::Il2CppRuntime;
using jcc::test::MockReadBackend;

int g_pass = 0;
int g_fail = 0;

void check(bool ok, const char* what) {
    if (ok) {
        ++g_pass;
        std::printf("[PASS] %s\n", what);
    } else {
        ++g_fail;
        std::printf("[FAIL] %s\n", what);
    }
}

struct Arena {
    MockReadBackend& be;
    uint64_t cur = 0x30000000ULL;
    explicit Arena(MockReadBackend& b) : be(b) {}

    uint64_t alloc(size_t size, size_t align = 8) {
        const uint64_t p = (cur + align - 1) & ~(static_cast<uint64_t>(align) - 1ULL);
        cur = p + size + 8;
        be.mapPages(p, size + 8);
        return p;
    }

    uint64_t cstr(const std::string& s, bool unaligned = true) {
        const uint64_t base = alloc(s.size() + 4, 8);
        const uint64_t p = unaligned ? base + 1 : base;
        be.putCString(p, s);
        return p;
    }
};

struct FieldSpec {
    std::string name;
    int32_t offset = 0;
    uint16_t attrs = 0x0006; // non-zero instance attrs (0x06 & 0x50 == 0) to test real static mask
    uint8_t typeEnum = 0x12;
};

struct ClassHandle {
    uint64_t klass = 0;
    uint64_t fieldsPtr = 0;
    uint64_t staticFields = 0;
};

uint64_t makeType(MockReadBackend& be, Arena& arena, uint16_t attrs, uint8_t typeEnum) {
    const uint64_t tp = arena.alloc(0x20);
    be.putU64(tp, 0x7FFFFFFF00000000ULL); // klass-ish marker at +0 (must NOT be where attrs are read)
    be.putU16(tp + 8, attrs);
    be.putU8(tp + 0xA, typeEnum);
    return tp;
}

ClassHandle makeClass(MockReadBackend& be, Arena& arena, const std::string& name,
                      const std::string& ns, uint64_t parent, const std::vector<FieldSpec>& fields,
                      size_t staticFieldsBytes = 0x200, int32_t instanceSize = 0x100,
                      uint8_t initByte = 1, bool zeroStaticFields = false) {
    ClassHandle h{};
    h.klass = arena.alloc(0x140);
    h.fieldsPtr = fields.empty() ? 0 : arena.alloc(fields.size() * 0x20);
    h.staticFields = (staticFieldsBytes == 0 || zeroStaticFields) ? 0 : arena.alloc(staticFieldsBytes);

    const uint64_t np = arena.cstr(name, true);
    const uint64_t nsp = ns.empty() ? 0 : arena.cstr(ns, true);

    be.putU64(h.klass + 0x0, 0x21000000ULL); // image
    be.putU64(h.klass + 0x10, np);
    be.putU64(h.klass + 0x18, nsp);
    be.putU64(h.klass + 0x58, parent);
    be.putU64(h.klass + 0x80, h.fieldsPtr);
    be.putU64(h.klass + 0xB8, h.staticFields);
    be.putI32(h.klass + 0xF8, instanceSize);
    be.putU16(h.klass + 0x124, static_cast<uint16_t>(fields.size()));
    be.putU8(h.klass + 0x136, initByte);

    for (size_t i = 0; i < fields.size(); ++i) {
        const uint64_t e = h.fieldsPtr + i * 0x20;
        const uint64_t fnp = arena.cstr(fields[i].name, true);
        const uint64_t ftp = makeType(be, arena, fields[i].attrs, fields[i].typeEnum);
        be.putU64(e + 0x0, fnp);
        be.putU64(e + 0x8, ftp);
        be.putU64(e + 0x10, h.klass);
        be.putI32(e + 0x18, fields[i].offset);
    }
    return h;
}

void putAnchors(MockReadBackend& be, uint64_t ga, uint64_t metaBuf, uint32_t magic, uint32_t version,
                uint64_t classCacheArr, uint16_t mz, uint32_t asmCount) {
    be.putU16(ga + 0, mz);
    be.putU32(metaBuf + 0, magic);
    be.putU32(metaBuf + 4, version);
    be.putU64(ga + 0xB0C99E8ULL, metaBuf);
    be.putU64(ga + 0xB0C97E8ULL, classCacheArr);
    const uint64_t asmBegin = 0x29000000ULL;
    be.putU64(ga + 0xB0C8A28ULL, asmBegin);
    be.putU64(ga + 0xB0C8A30ULL, asmBegin + uint64_t(asmCount) * 8ULL);
}

void putPtrSlot(MockReadBackend& be, uint64_t arr, uint32_t stride, uint64_t slot, int32_t key,
                int32_t next, uint64_t val) {
    const uint64_t e = arr + 0x20 + slot * stride;
    be.putI32(e + 0x00, key);
    be.putI32(e + 0x04, -1);
    be.putI32(e + 0x08, 0x5A5A5A5A);
    be.putI32(e + 0x0C, next);
    be.putU64(e + 0x10, val);
    be.putU64(e + 0x18, 0x7777888899990000ULL);
}

void putIntSlot(MockReadBackend& be, uint64_t arr, uint64_t slot, int32_t key, int32_t next, int32_t val) {
    const uint64_t e = arr + 0x20 + slot * 0x18ULL;
    be.putI32(e + 0x00, -1);
    be.putI32(e + 0x04, -1);
    be.putI32(e + 0x08, 777777);
    be.putI32(e + 0x0C, next);
    be.putI32(e + 0x10, key);
    be.putI32(e + 0x14, val);
}

uint64_t mkMap(MockReadBackend& be, Arena& arena, uint32_t stride, uint64_t ml, int32_t cnt, int32_t head,
               uint64_t& outArr) {
    const uint64_t mapObj = arena.alloc(0x80);
    outArr = arena.alloc(static_cast<size_t>(0x20 + ml * stride) + 16);
    be.putU64(outArr + 0x18, ml);
    be.putU64(mapObj + 0x10, outArr);
    be.putU64(mapObj + 0x18, 0xDEAD0000ULL); // buckets pointer (must not be confused with entries)
    be.putI32(mapObj + 0x40, cnt);
    be.putI32(mapObj + 0x50, head);
    return mapObj;
}

bool hasFieldName(const std::vector<FieldEntry>& v, const std::string& name) {
    for (const auto& f : v) {
        if (f.name == name) return true;
    }
    return false;
}

const FieldEntry* findField(const std::vector<FieldEntry>& v, const std::string& name) {
    for (const auto& f : v) {
        if (f.name == name) return &f;
    }
    return nullptr;
}

} // namespace

int main() {
    MockReadBackend be;
    check(be.open(), "be.open");
    check(be.attach(be.identity_.pid), "be.attach");

    const uint64_t GA = be.identity_.gameAssemblyBase; // 0x7FF900000000
    const uint64_t GASize = 0x11030000ULL;
    Arena arena(be);

    // Anchors fixture
    const uint64_t metaBuf = arena.alloc(0x100);
    const uint64_t classCacheArr = 0x28000000ULL;
    be.mapPages(classCacheArr, 65536 * 8);
    putAnchors(be, GA, metaBuf, 0xFAB11BAFu, 31u, classCacheArr, 0x5A4Du, 107u);

    // Core classes (3 name classes' C strings placed at odd byte addresses by makeClass)
    const auto sg = makeClass(be, arena, "CSoGame", "", 0,
                              {{"_vecBuyHero", 0x78}, {"_vecWaitHero", 0x80}, {"_roomId", 0xF8},
                               {"_mySeatId", 0x10C}, {"s_globalCount", 0x8, 0x10, 0x08},
                               {"kMaxSlots", 0x10, 0x40, 0x08}});
    const auto seg = makeClass(be, arena, "SegmentCSogame", "", sg.klass,
                               {{"_segOnly", 0x500}, {"_roomId", 0x188}},
                               0x200, 0x200, /*initByte=*/0);
    const auto pl = makeClass(be, arena, "CPlayer", "Z_PVE", 0,
                              {{"_heroPool", 0x38}, {"<stHeroEntity>k__BackingField", 0x450},
                               {"s_mgr", 0x0, 0x10, 0x12}, {"s_lit", 0x4, 0x40, 0x08},
                               {"s_neg", -1, 0x10, 0x08}, {"negField", -1}, {"hugeField", 0x200000}});
    const auto dup1 = makeClass(be, arena, "CPlayer", "OtherNs", 0,
                                {{"a0", 0x10}, {"a1", 0x18}});
    const auto dup2 = makeClass(be, arena, "CPlayer", "Z_PVE", 0,
                                {{"b0", 0x10}, {"b1", 0x18}});
    const auto emptyCls = makeClass(be, arena, "EmptyClass", "Empty", 0, {});

    // Class cache slots: valid pointers, garbage non-user VA, unaligned pointer, duplicate, and zeroed fake klass.
    const uint64_t zeroFakeKlass = arena.alloc(0x140);
    be.putU64(classCacheArr + 0 * 8, sg.klass);
    be.putU64(classCacheArr + 1 * 8, seg.klass);
    be.putU64(classCacheArr + 2 * 8, pl.klass);
    be.putU64(classCacheArr + 3 * 8, dup1.klass);
    be.putU64(classCacheArr + 4 * 8, dup2.klass);
    be.putU64(classCacheArr + 5 * 8, emptyCls.klass);
    be.putU64(classCacheArr + 6 * 8, 0xFFFFFFFFFFFF0000ULL);
    be.putU64(classCacheArr + 7 * 8, 0x12347ULL);
    be.putU64(classCacheArr + 8 * 8, sg.klass + 3); // unaligned candidate must be filtered
    be.putU64(classCacheArr + 9 * 8, sg.klass);     // duplicate deduped
    be.putU64(classCacheArr + 10 * 8, zeroFakeKlass);
    // Remaining slots stay zero.

    // Closed generic List klasses are deliberately NOT placed in classCacheArr, with initByte = 0.
    const auto listStd = makeClass(be, arena, "List`1", "System.Collections.Generic", 0,
                                   {{"_items", 0x10, 0x06, 0x12}, {"_size", 0x18, 0x06, 0x08},
                                    {"_version", 0x1C, 0x06, 0x08}},
                                   0x40, 0x40, /*initByte=*/0);
    const auto listCustom = makeClass(be, arena, "List`1", "System.Collections.Generic", 0,
                                      {{"_items", 0x20, 0x06, 0x12}, {"_size", 0x28, 0x06, 0x08}},
                                      0x40, 0x40, /*initByte=*/0);
    const auto listAlias = makeClass(be, arena, "List`1", "System.Collections.Generic", 0,
                                     {{"items", 0x10, 0x06, 0x12}, {"size", 0x18, 0x06, 0x08}},
                                     0x40, 0x40, /*initByte=*/0);
    const auto listInt = makeClass(be, arena, "List`1", "System.Collections.Generic", 0,
                                   {{"_items", 0x10, 0x06, 0x12}, {"_size", 0x18, 0x06, 0x08}},
                                   0x40, 0x40, /*initByte=*/0);

    // Invalid header klasses (not in classCache)
    const auto badFc = makeClass(be, arena, "BadFc", "", 0, {{"x", 0x10}});
    be.putU16(badFc.klass + 0x124, 2000); // fieldCount > 1024

    const auto badNamePtr = makeClass(be, arena, "BadNamePtr", "", 0, {{"x", 0x10}});
    be.putU64(badNamePtr.klass + 0x10, 0x50000000ULL); // unmapped name C string

    const auto ctrlName = makeClass(be, arena, "Ctrl", "", 0, {});
    const uint64_t ctrlStrVa = arena.cstr(std::string("Bad\x01Name", 8), true);
    be.putU64(ctrlName.klass + 0x10, ctrlStrVa);

    const auto emptyNameCls = makeClass(be, arena, "", "", 0, {});

    const auto badFieldsPtr = makeClass(be, arena, "BadFieldsPtr", "", 0, {{"x", 0x10}});
    be.putU64(badFieldsPtr.klass + 0x80, 0); // fieldCount > 0 but null fieldsPtr

    const auto utf8NameCls = makeClass(be, arena, "Generic_\xE4\xBA\x9A", "", 0, {});

    // Retry klasses
    const auto retryK = makeClass(be, arena, "RetryKlass", "", 0, {{"rk", 0x10}});
    const auto retryF = makeClass(be, arena, "RetryFields", "", 0, {{"rf0", 0x10}, {"rf1", 0x14}});

    // Cycle classes A.parent=B, B.parent=A
    const auto cycA = makeClass(be, arena, "CycA", "", 0, {{"ca", 0x10}});
    const auto cycB = makeClass(be, arena, "CycB", "", 0, {{"cb", 0x10}});
    be.putU64(cycA.klass + 0x58, cycB.klass);
    be.putU64(cycB.klass + 0x58, cycA.klass);

    // 40-deep parent chain for 32-hop bound verification
    std::vector<ClassHandle> deep(40);
    for (int i = 0; i < 40; ++i) {
        deep[i] = makeClass(be, arena, "D" + std::to_string(i), "", 0,
                            {{"df" + std::to_string(i), 0x10 + i * 4}});
    }
    for (int i = 0; i < 39; ++i) be.putU64(deep[i].klass + 0x58, deep[i + 1].klass);

    // --- 1. bind / anchors / loadClassCache idempotence ---
    Il2CppRuntime rt(be);
    check(!rt.verifyAnchors(), "verifyAnchors false before bind (gaBase=0)");
    check(rt.bind(GA, GASize), "bind returns true with valid anchors");
    check(rt.gaBase() == GA && rt.gaSize() == GASize, "gaBase/gaSize stored");
    check(rt.anchors().pass() && rt.anchors().mzOk, "anchors().pass() true");
    check(rt.anchors().metadataMagic == 0xFAB11BAFu && rt.anchors().metadataVersion == 31u,
          "metadata magic/version parsed");
    check(rt.anchors().asmCount == 107u && rt.anchors().asmBegin == 0x29000000ULL &&
              rt.anchors().asmEnd == 0x29000000ULL + 107u * 8u,
          "asm vector count computed from begin/end u64 slots");
    check(rt.anchors().classCachePtr == classCacheArr && rt.anchors().globalMetadata == metaBuf,
          "classCache/globalMetadata pointers resolved");

    check(!rt.classCacheLoaded(), "classCacheLoaded false before loadClassCache");
    check(rt.loadClassCache(64), "loadClassCache(64) first call true");
    check(rt.classCacheLoaded(), "classCacheLoaded true after loadClassCache");
    check(rt.cachedClassCount() == 6, "cachedClassCount counts headerValid loaded classes (6)");

    const auto ioBefore = be.ioStats();
    check(rt.loadClassCache(64) && rt.loadClassCache(65536), "loadClassCache subsequent calls return true");
    const auto ioAfter = be.ioStats();
    check(ioAfter.readCalls == ioBefore.readCalls && ioAfter.scatterCalls == ioBefore.scatterCalls &&
              ioAfter.bytesRequested == ioBefore.bytesRequested && ioAfter.itemsRequested == ioBefore.itemsRequested,
          "loadClassCache is one-time: zero IO on second/third calls (ioStats diff == 0)");

    check(rt.findClass("CSoGame") == sg.klass, "findClass finds class loaded via classCache");
    check(rt.findClass("List`1") == 0, "closed generic List klass not found in classCache via findClass");

    // verifyAnchors drift detection
    check(rt.verifyAnchors(), "verifyAnchors true while unchanged");
    be.putU32(metaBuf, 0xDEADBEEFu);
    check(!rt.verifyAnchors() && rt.anchors().metadataMagic == 0xDEADBEEFu, "verifyAnchors detects metadata magic drift");
    be.putU32(metaBuf, 0xFAB11BAFu);
    check(rt.verifyAnchors(), "verifyAnchors recovers after restoring magic");
    be.putU16(GA, 0x9090u);
    check(!rt.verifyAnchors(), "verifyAnchors detects MZ drift");
    be.putU16(GA, 0x5A4Du);
    check(rt.verifyAnchors(), "verifyAnchors recovers after restoring MZ");

    // bind failures on separate Mock instances
    for (int mode = 0; mode < 4; ++mode) {
        MockReadBackend b2;
        b2.open();
        b2.attach(b2.identity_.pid);
        const uint64_t mb = 0x27000000ULL;
        b2.putU64(mb, 0); // ensure mapped
        b2.mapPages(mb, 0x100);
        const uint64_t ccArr = 0x28000000ULL;
        b2.mapPages(ccArr, 0x100);
        uint32_t magic = 0xFAB11BAFu, ver = 31u, asmCnt = 107u;
        uint16_t mz = 0x5A4Du;
        if (mode == 0) magic = 0x12345678u;
        if (mode == 1) ver = 29u;
        if (mode == 2) mz = 0x4D5Au;
        if (mode == 3) asmCnt = 4u; // below 16 minimum
        putAnchors(b2, b2.identity_.gameAssemblyBase, mb, magic, ver, ccArr, mz, asmCnt);
        Il2CppRuntime rtBad(b2);
        const bool ok = rtBad.bind(b2.identity_.gameAssemblyBase, 0x11030000ULL);
        check(!ok && !rtBad.anchors().pass() && !rtBad.classCacheLoaded(),
              "bind rejects bad anchor fixture");
    }

    // loadClassCache failure paths when class cache pointer slot invalid or array unreadable
    {
        MockReadBackend b3;
        b3.open();
        b3.attach(b3.identity_.pid);
        const uint64_t ga3 = b3.identity_.gameAssemblyBase;
        const uint64_t mb3 = 0x27000000ULL;
        b3.mapPages(mb3, 0x100);
        b3.mapPages(0x28000000ULL, 0x100);
        putAnchors(b3, ga3, mb3, 0xFAB11BAFu, 31u, 0x28000000ULL, 0x5A4Du, 100u);
        b3.putU64(ga3 + 0xB0C97E8ULL, 0x80ULL); // non-user VA classCachePtr before bind
        Il2CppRuntime rt3(b3);
        check(!rt3.bind(ga3, 0x11030000ULL) && !rt3.loadClassCache(16) && !rt3.classCacheLoaded(),
              "loadClassCache false when classCachePtr non-user VA");

        MockReadBackend b4;
        b4.open();
        b4.attach(b4.identity_.pid);
        const uint64_t ga4 = b4.identity_.gameAssemblyBase;
        const uint64_t mb4 = 0x27000000ULL;
        b4.mapPages(mb4, 0x100);
        b4.mapPages(0x28000000ULL, 0x100);
        putAnchors(b4, ga4, mb4, 0xFAB11BAFu, 31u, 0x50000000ULL, 0x5A4Du, 100u); // user VA, unmapped array
        Il2CppRuntime rt4(b4);
        check(rt4.bind(ga4, 0x11030000ULL), "secondary rt4 bind true (classCachePtr is user VA)");
        check(!rt4.loadClassCache(16) && !rt4.classCacheLoaded(),
              "loadClassCache false when class cache array read fails (retriable)");
    }

    // --- 2. Shared readRaw / scatterRaw & ioStats ---
    {
        uint64_t rawVal = 0;
        const auto io0 = be.ioStats();
        check(rt.readRaw(classCacheArr, &rawVal, 8) && rawVal == sg.klass, "readRaw reads bytes and returns true");
        check(be.ioStats().readCalls == io0.readCalls + 1, "readRaw IO counted in backend ioStats");
        check(!rt.readRaw(0x50000000ULL, &rawVal, 8), "readRaw returns false on unmapped page");

        uint64_t a = 0, b = 0, c = 0;
        std::vector<ScatterEntry> se = {
            {classCacheArr, &a, 8, false},
            {0x50000000ULL, &b, 8, false},
            {classCacheArr + 8, &c, 8, false},
        };
        check(rt.scatterRaw(se) && se[0].ok && !se[1].ok && se[2].ok && a == sg.klass && c == seg.klass,
              "scatterRaw returns true on transport success with per-item ok flags");
    }

    // --- 3. Headers, FieldInfo, names, static attrs, alignment tolerance ---
    const ClassInfo* ciSeg = rt.classInfo(seg.klass);
    check(ciSeg != nullptr && ciSeg->headerValid, "classInfo SegmentCSogame headerValid (initByte=0 allowed)");
    check(ciSeg != nullptr && ciSeg->initByte == 0 && ciSeg->name == "SegmentCSogame" &&
              ciSeg->namespaceName.empty() && ciSeg->parentKlass == sg.klass,
          "classInfo fields decoded (name, ns, parent, initByte)");
    check(ciSeg != nullptr && ciSeg->instanceSize == 0x200 && ciSeg->fieldCount == 2,
          "instanceSize and fieldCount parsed from 0xF8/0x124");

    const ClassInfo* ciPl = rt.classInfo(pl.klass);
    check(ciPl != nullptr && ciPl->headerValid && ciPl->namespaceName == "Z_PVE" && ciPl->name == "CPlayer",
          "CPlayer namespace Z_PVE decoded");
    uint64_t namePtrPl = 0;
    be.read(pl.klass + 0x10, &namePtrPl, 8);
    check((namePtrPl % 4ULL) != 0, "fixture class name pointer really is non-4-byte-aligned");

    const ClassInfo* ciNoFields = rt.classInfo(emptyCls.klass);
    check(ciNoFields != nullptr && ciNoFields->headerValid && ciNoFields->fieldCount == 0,
          "fieldCount==0 class header valid");
    const std::vector<FieldEntry>* fEmpty = rt.ownFields(emptyCls.klass);
    check(fEmpty != nullptr && fEmpty->empty(), "ownFields for fieldCount==0 returns non-null empty vector");

    const std::vector<FieldEntry>* fPl = rt.ownFields(pl.klass);
    check(fPl != nullptr && fPl->size() == 7, "ownFields CPlayer size 7");
    if (fPl) {
        const FieldEntry* sMgr = findField(*fPl, "s_mgr");
        const FieldEntry* sLit = findField(*fPl, "s_lit");
        const FieldEntry* heroPool = findField(*fPl, "_heroPool");
        check(sMgr && sMgr->attrs == 0x10 && sMgr->typeEnum == 0x12 && sMgr->isStatic(),
              "FieldEntry s_mgr attrs/typeEnum parsed from tp+8 4-byte read");
        check(sLit && sLit->isStatic(), "Literal field attrs=0x40 isStatic() true");
        check(heroPool && heroPool->attrs == 0x06 && !heroPool->isStatic() && heroPool->typePtr != 0,
              "instance field with nonzero non-static attrs classified non-static");
    }

    // Zero IO on cached ownFields and fieldOffset
    const auto fio0 = be.ioStats();
    (void)rt.ownFields(pl.klass);
    (void)rt.fieldOffset(pl.klass, "_heroPool");
    (void)rt.classInfo(pl.klass);
    const auto fio1 = be.ioStats();
    check(fio1.readCalls == fio0.readCalls && fio1.scatterCalls == fio0.scatterCalls,
          "cached ownFields/fieldOffset/classInfo perform zero IO");

    // Pointer stability until clearCaches
    const ClassInfo* pStable = rt.classInfo(sg.klass);
    (void)rt.classInfo(utf8NameCls.klass);
    (void)rt.classInfo(pl.klass);
    check(pStable == rt.classInfo(sg.klass) && pStable->klass == sg.klass,
          "classInfo pointer stable across subsequent inserts");

    // Static vs instance field lookups and inheritance
    check(rt.isSubclassOf(seg.klass, sg.klass), "isSubclassOf derived -> base true");
    check(!rt.isSubclassOf(sg.klass, seg.klass), "isSubclassOf base -> derived false");
    check(rt.isSubclassOf(seg.klass, seg.klass), "isSubclassOf self true");
    check(!rt.isSubclassOf(pl.klass, sg.klass), "isSubclassOf unrelated false");
    check(!rt.isSubclassOf(0, sg.klass) && !rt.isSubclassOf(sg.klass, 0), "isSubclassOf zero args false");

    const auto instSeg = rt.allInstanceFields(seg.klass);
    check(!instSeg.empty() && !hasFieldName(instSeg, "s_globalCount") && !hasFieldName(instSeg, "kMaxSlots"),
          "allInstanceFields filters out Static and Literal fields");
    check(hasFieldName(instSeg, "_vecBuyHero") && hasFieldName(instSeg, "_segOnly") &&
              hasFieldName(instSeg, "_roomId"),
          "allInstanceFields includes inherited base fields");
    if (!instSeg.empty()) {
        size_t idxVec = instSeg.size(), idxSeg = instSeg.size();
        for (size_t i = 0; i < instSeg.size(); ++i) {
            if (instSeg[i].name == "_vecBuyHero" && idxVec == instSeg.size()) idxVec = i;
            if (instSeg[i].name == "_segOnly" && idxSeg == instSeg.size()) idxSeg = i;
        }
        check(idxVec < idxSeg, "allInstanceFields orders base before derived");
    }
    const auto statSeg = rt.allStaticFields(seg.klass);
    check(hasFieldName(statSeg, "s_globalCount") && hasFieldName(statSeg, "kMaxSlots") &&
              !hasFieldName(statSeg, "_vecBuyHero"),
          "allStaticFields includes base static fields and excludes instance fields");

    check(rt.fieldOffset(seg.klass, "_vecBuyHero").value_or(-1) == 0x78, "inherited base field offset found");
    check(rt.fieldOffset(seg.klass, "_roomId").value_or(-1) == 0x188,
          "derived field hides base same-name field (derived offset wins)");
    check(rt.fieldOffset(sg.klass, "_roomId").value_or(-1) == 0xF8, "base field offset on base klass");
    check(rt.fieldOffset(pl.klass, "<stHeroEntity>k__BackingField").value_or(-1) == 0x450,
          "fieldOffset exact backing-field name match");
    check(rt.fieldOffset(pl.klass, "stHeroEntity").value_or(-1) == 0x450,
          "fieldOffset friendly property name maps to <name>k__BackingField");
    check(!rt.fieldOffset(pl.klass, "stHeroEntity", true).has_value(), "instance backing field not returned for staticOnly");
    check(rt.fieldOffset(pl.klass, "s_mgr", true).value_or(-1) == 0, "static field offset found with staticOnly=true");
    check(!rt.fieldOffset(pl.klass, "s_mgr", false).has_value(), "static field excluded when staticOnly=false");
    check(!rt.fieldOffset(pl.klass, "negField").has_value(), "negative instance offset rejected");
    check(!rt.fieldOffset(seg.klass, "_badInstOffset").has_value(), "derived negative offset rejected");
    check(!rt.fieldOffset(pl.klass, "hugeField").has_value(), "unreasonably large offset >=0x100000 rejected");
    check(!rt.fieldOffset(pl.klass, "nonexistent").has_value(), "missing field returns nullopt");

    check(rt.staticFieldAddress(pl.klass, "s_mgr") == pl.staticFields + 0x0, "staticFieldAddress s_mgr");
    check(rt.staticFieldAddress(pl.klass, "s_lit") == pl.staticFields + 0x4, "staticFieldAddress literal field");
    check(!rt.staticFieldAddress(pl.klass, "s_neg").has_value(), "staticFieldAddress rejects offset -1");
    check(!rt.staticFieldAddress(pl.klass, "_heroPool").has_value(), "staticFieldAddress rejects instance field");
    const auto noSf = makeClass(be, arena, "NoStaticMem", "", 0, {{"s_only", 0, 0x10, 0x08}}, 0x100, 0x40, 1, true);
    check(!rt.staticFieldAddress(noSf.klass, "s_only").has_value(), "staticFieldAddress null when staticFields==0");

    // Invalid headers & retries
    check(!rt.ensureKlasses({badFc.klass}) && rt.classInfo(badFc.klass) &&
              !rt.classInfo(badFc.klass)->headerValid && rt.ownFields(badFc.klass) == nullptr,
          "fieldCount=2000 header rejected and ownFields null");
    check(rt.classInfo(badNamePtr.klass) && !rt.classInfo(badNamePtr.klass)->headerValid,
          "unmapped name pointer header invalid");
    check(rt.classInfo(ctrlName.klass) && !rt.classInfo(ctrlName.klass)->headerValid,
          "class name with control character rejected");
    check(rt.classInfo(emptyNameCls.klass) && !rt.classInfo(emptyNameCls.klass)->headerValid,
          "empty class name rejected for headerValid");
    check(rt.classInfo(badFieldsPtr.klass) && !rt.classInfo(badFieldsPtr.klass)->headerValid,
          "fieldCount>0 with null fieldsPtr rejected");
    check(rt.classInfo(utf8NameCls.klass) && rt.classInfo(utf8NameCls.klass)->headerValid &&
              rt.classInfo(utf8NameCls.klass)->name == "Generic_\xE4\xBA\x9A",
          "class name with printable UTF-8 high bytes accepted");

    be.addFailRange(retryK.klass, retryK.klass + 0x140);
    check(!rt.ensureKlasses({retryK.klass}), "ensureKlasses false when header scatter item fails (addFailRange)");
    const ClassInfo* failedCi = rt.classInfo(retryK.klass);
    check(failedCi != nullptr && !failedCi->headerValid, "failed header marked headerValid=false");
    be.clearFailRanges();
    check(rt.ensureKlasses({retryK.klass}) && rt.classInfo(retryK.klass)->headerValid,
          "ensureKlasses retries headerValid=false class and succeeds after fault cleared");

    check(rt.ensureKlasses({retryF.klass}, false), "retryF header loaded with needFields=false");
    be.addFailRange(retryF.fieldsPtr, retryF.fieldsPtr + 0x40);
    check(!rt.ensureFields({retryF.klass}) && rt.ownFields(retryF.klass) == nullptr,
          "ownFields null when FieldInfo scatter items fail (ok=false)");
    be.clearFailRanges();
    const std::vector<FieldEntry>* rfFields = rt.ownFields(retryF.klass);
    check(rfFields != nullptr && rfFields->size() == 2 && (*rfFields)[1].name == "rf1" &&
              (*rfFields)[1].offset == 0x14,
          "ensureFields retries after failure and caches correct fields");

    // Transport-level readScatter failure
    be.transportFailAll = true;
    check(!rt.ensureKlasses({deep[20].klass}) && rt.classInfo(deep[20].klass) == nullptr,
          "transportFailAll causes ensureKlasses false without fabricating ClassInfo");
    be.transportFailAll = false;
    check(rt.classInfo(deep[20].klass) && rt.classInfo(deep[20].klass)->headerValid,
          "class recovers after transport failure cleared (not cached as valid)");

    // Cycle protection and 32-step chain limit
    check(rt.isSubclassOf(cycA.klass, cycB.klass), "cycle A->B: isSubclassOf(A,B) true");
    check(!rt.isSubclassOf(cycA.klass, pl.klass), "cycle A->B: isSubclassOf(A, unrelated) terminates false");
    check(!rt.isSubclassOf(cycA.klass, deep[39].klass), "cycle chain does not hang on deep unrelated target");
    check(rt.allInstanceFields(cycA.klass).size() == 2, "allInstanceFields terminates on parent cycle");
    check(rt.isSubclassOf(deep[0].klass, deep[31].klass), "32-hop chain reaches class 31");
    check(!rt.isSubclassOf(deep[0].klass, deep[32].klass), "32-hop chain bound rejects class 32");
    check(!rt.isSubclassOf(deep[0].klass, deep[39].klass), "32-hop chain bound rejects class 39");

    // findClass / findClasses sorting, minFieldCount, namespace wildcard
    const uint64_t lowDup = std::min(dup1.klass, dup2.klass);
    const uint64_t highDup = std::max(dup1.klass, dup2.klass);
    const auto allCPlayer = rt.findClasses("CPlayer");
    check(allCPlayer == std::vector<uint64_t>({pl.klass, lowDup, highDup}),
          "findClasses sorts by fieldCount desc then klass address asc");
    check(rt.findClass("CPlayer") == pl.klass, "findClass empty namespaceName acts as wildcard");
    check(rt.findClass("CPlayer", "OtherNs") == dup1.klass, "findClass namespaceName filter OtherNs");
    check(rt.findClass("CPlayer", "MissingNs") == 0, "findClass unmatched namespace returns 0");
    check(rt.findClass("CPlayer", "Z_PVE", 5) == pl.klass, "findClass minFieldCount satisfied");
    check(rt.findClass("CPlayer", "Z_PVE", 8) == 0, "findClass minFieldCount filters out");
    check(rt.findClasses("CPlayer", 3) == std::vector<uint64_t>({pl.klass}), "findClasses minFieldCount filters");
    check(rt.findClasses("NoSuchClass").empty() && rt.findClass("NoSuchClass") == 0, "findClass/findClasses miss");

    // --- 4. List<T> closed generic containers ---
    const uint64_t itemsArr = arena.alloc(0x20 + 16 * 8);
    be.putU64(itemsArr + 0x18, 16ULL); // array.max_length u64 at +0x18
    const uint64_t e0 = 0x0000007F11110010ULL, e1 = 0x0000007F22220020ULL, e2 = 0x0000007F33330030ULL;
    be.putU64(itemsArr + 0x20, e0);
    be.putU64(itemsArr + 0x28, e1);
    be.putU64(itemsArr + 0x30, e2);

    auto mkListPtrObj = [&](uint64_t kList, uint64_t itemsPtr, uint64_t itemsOff, uint64_t sizeOff,
                            int32_t sizeVal) -> uint64_t {
        const uint64_t obj = arena.alloc(0x60);
        be.putU64(obj, kList);
        be.putU64(obj + itemsOff, itemsPtr);
        be.putI32(obj + static_cast<uint32_t>(sizeOff), sizeVal);
        return obj;
    };

    const uint64_t listStdObj = mkListPtrObj(listStd.klass, itemsArr, 0x10, 0x18, 3);
    std::vector<uint64_t> outPtr = {0xDEAD};
    check(rt.readListPtr(listStdObj, outPtr) && outPtr == std::vector<uint64_t>({e0, e1, e2}),
          "readListPtr closed generic List not in classCache with initByte=0 returns 3 elements");
    const auto lsc0 = be.ioStats();
    outPtr.clear();
    check(rt.readListPtr(listStdObj, outPtr) && outPtr.size() == 3, "readListPtr second call from cached layout");
    check(be.ioStats().scatterCalls == lsc0.scatterCalls, "List layout cached per klass: no scatter on second read");

    auto expectPtrFail = [&](uint64_t listObj, uint32_t maxCount, const char* label) {
        outPtr = {0xDEADBEEF};
        const bool ok = rt.readListPtr(listObj, outPtr, maxCount);
        check(!ok && outPtr.empty(), label);
    };

    expectPtrFail(mkListPtrObj(listStd.klass, itemsArr, 0x10, 0x18, -1), 1024, "List size<0 rejected and out cleared");
    expectPtrFail(mkListPtrObj(listStd.klass, itemsArr, 0x10, 0x18, 20), 10, "List size>maxCount rejected");
    expectPtrFail(mkListPtrObj(listStd.klass, itemsArr, 0x10, 0x18, 20), 64, "List size>maxLength rejected even when size<=maxCount");

    const uint64_t arrMl0 = arena.alloc(0x100);
    be.putU64(arrMl0 + 0x18, 0ULL);
    expectPtrFail(mkListPtrObj(listStd.klass, arrMl0, 0x10, 0x18, 1), 64, "List maxLength==0 with size>0 rejected");

    const uint64_t arrMlHuge = arena.alloc(0x100);
    be.putU64(arrMlHuge + 0x18, 100000ULL);
    expectPtrFail(mkListPtrObj(listStd.klass, arrMlHuge, 0x10, 0x18, 1), 1024, "List absurd maxLength rejected");

    expectPtrFail(mkListPtrObj(listStd.klass, 0x1234ULL, 0x10, 0x18, 1), 64, "List items non-user VA rejected when size>0");
    expectPtrFail(mkListPtrObj(listStd.klass, 0x40000000ULL, 0x10, 0x18, 1), 64, "List items user-VA but unmapped rejected");

    {
        outPtr = {0xDEAD};
        const uint64_t emptyList = mkListPtrObj(listStd.klass, 0, 0x10, 0x18, 0);
        check(rt.readListPtr(emptyList, outPtr) && outPtr.empty(), "List size==0 valid true even with items==0");
    }

    // FieldInfo-driven non-default offsets (decoy values at 0x10/0x18 must be ignored)
    {
        const uint64_t arr2 = arena.alloc(0x20 + 4 * 8);
        be.putU64(arr2 + 0x18, 4ULL);
        be.putU64(arr2 + 0x20, e1);
        be.putU64(arr2 + 0x28, e0);
        const uint64_t obj = arena.alloc(0x60);
        be.putU64(obj, listCustom.klass);
        be.putU64(obj + 0x10, 0xDEADBEEF0000ULL); // decoy bogus _items if hardcoded 0x10
        be.putI32(obj + 0x18, 999);               // decoy bogus _size if hardcoded 0x18
        be.putU64(obj + 0x20, arr2);
        be.putI32(obj + 0x28, 2);
        outPtr.clear();
        check(rt.readListPtr(obj, outPtr) && outPtr == std::vector<uint64_t>({e1, e0}),
              "readListPtr uses FieldInfo offsets 0x20/0x28 instead of hardcoded defaults");
    }

    // Alias field names items/size
    {
        const uint64_t obj = mkListPtrObj(listAlias.klass, itemsArr, 0x10, 0x18, 2);
        outPtr.clear();
        check(rt.readListPtr(obj, outPtr) && outPtr == std::vector<uint64_t>({e0, e1}),
              "readListPtr accepts fallback field names items/size");
    }

    // readListInt32
    {
        const uint64_t arrI = arena.alloc(0x20 + 8 * 4);
        be.putU64(arrI + 0x18, 8ULL);
        be.putI32(arrI + 0x20, 11);
        be.putI32(arrI + 0x24, -22);
        be.putI32(arrI + 0x28, 33);
        const uint64_t objI = mkListPtrObj(listInt.klass, arrI, 0x10, 0x18, 3);
        std::vector<int32_t> ints;
        check(rt.readListInt32(objI, ints) && ints == std::vector<int32_t>({11, -22, 33}),
              "readListInt32 reads packed i32 elements");
        const uint64_t objBadSize = mkListPtrObj(listInt.klass, arrI, 0x10, 0x18, 5);
        ints = {99};
        check(!rt.readListInt32(objBadSize, ints, 2) && ints.empty(), "readListInt32 size>maxCount false and clears out");
        check(rt.readListInt32(mkListPtrObj(listInt.klass, arrI, 0x10, 0x18, 0), ints) && ints.empty(),
              "readListInt32 size==0 true empty");
    }

    // Bad list klasses and FieldInfo failures
    {
        const auto listBadFc = makeClass(be, arena, "BadListFc", "", 0,
                                         {{"_items", 0x10}, {"_size", 0x18}}, 0x40, 0x40, 0);
        be.putU16(listBadFc.klass + 0x124, 1025); // > 1024
        expectPtrFail(mkListPtrObj(listBadFc.klass, itemsArr, 0x10, 0x18, 3), 1024,
                      "List with fieldCount>1024 klass rejected");

        const auto listUnmappedF = makeClass(be, arena, "ListUnmappedF", "", 0,
                                             {{"_items", 0x10}, {"_size", 0x18}}, 0x40, 0x40, 0);
        be.putU64(listUnmappedF.klass + 0x80, 0x50000000ULL); // unmapped FieldInfo array
        expectPtrFail(mkListPtrObj(listUnmappedF.klass, itemsArr, 0x10, 0x18, 3), 1024,
                      "List FieldInfo array unmapped -> scatter ok=false -> readListPtr false");

        const auto listFailInject = makeClass(be, arena, "ListFailInject", "", 0,
                                              {{"_items", 0x20}, {"_size", 0x28}}, 0x40, 0x40, 0);
        be.addFailRange(listFailInject.fieldsPtr, listFailInject.fieldsPtr + 0x40);
        expectPtrFail(mkListPtrObj(listFailInject.klass, itemsArr, 0x20, 0x28, 3), 1024,
                      "List FieldInfo scatter entry.ok=false via fail range -> readListPtr false");
        be.clearFailRanges();

        const auto listNoMatch = makeClass(be, arena, "ListNoMatch", "", 0,
                                           {{"foo", 0x10}, {"bar", 0x18}}, 0x40, 0x40, 0);
        expectPtrFail(mkListPtrObj(listNoMatch.klass, itemsArr, 0x10, 0x18, 3), 1024,
                      "List FieldInfo readable but _items/_size missing -> fail-closed false");

        const auto listStaticItems = makeClass(be, arena, "ListStaticItems", "", 0,
                                               {{"_items", 0x10, 0x10, 0x12}, {"_size", 0x18}},
                                               0x40, 0x40, 0);
        expectPtrFail(mkListPtrObj(listStaticItems.klass, itemsArr, 0x10, 0x18, 3), 1024,
                      "List static _items field ignored (must be instance) -> false");

        expectPtrFail(0x80ULL, 1024, "readListPtr listObj non-user VA false");
        expectPtrFail(0x40000000ULL, 1024, "readListPtr listObj unmapped false");
        const uint64_t nullKList = arena.alloc(0x40);
        be.putU64(nullKList, 0);
        expectPtrFail(nullKList, 1024, "readListPtr listObj klass==0 false");

        be.addFailRange(itemsArr + 0x20, itemsArr + 0x40);
        expectPtrFail(listStdObj, 1024, "readListPtr elements block IO failure -> false and out empty");
        be.clearFailRanges();

        be.transportFailAll = true;
        expectPtrFail(listStdObj, 1024, "readListPtr transportFailAll -> false and out empty");
        be.transportFailAll = false;
    }

    // --- 5. LinkedHashMap containers ---
    {
        uint64_t arr = 0;
        const uint64_t mapObj = mkMap(be, arena, 0x20, 16, 3, 2, arr);
        putPtrSlot(be, arr, 0x20, 2, 30, 0, e0);   // head=2 -> 0 -> 5
        putPtrSlot(be, arr, 0x20, 0, 10, 5, e1);
        putPtrSlot(be, arr, 0x20, 5, 50, -1, e2);
        putPtrSlot(be, arr, 0x20, 1, 999, -1, 0xDEAD0000ULL); // decoy slot not on chain
        putPtrSlot(be, arr, 0x20, 3, 888, -1, 0xBEEF0000ULL);

        std::vector<std::pair<int32_t, uint64_t>> out = {{-1, 1}};
        check(rt.readMapIntPtr(mapObj, out) && out == std::vector<std::pair<int32_t, uint64_t>>{
                  {30, e0}, {10, e1}, {50, e2}},
              "readMapIntPtr follows head->next linked chain order (2->0->5), not slot scan");

        auto expectMapPtrFail = [&](uint64_t m, uint32_t maxCount, const char* label) {
            out = {{-1, 1}};
            const bool ok = rt.readMapIntPtr(m, out, maxCount);
            check(!ok && out.empty(), label);
        };

        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 5, 2, a2);
            putPtrSlot(be, a2, 0x20, 2, 30, 0, e0);
            putPtrSlot(be, a2, 0x20, 0, 10, 5, e1);
            putPtrSlot(be, a2, 0x20, 5, 50, 2, e2); // cycle back to 2
            expectMapPtrFail(m, 4096, "Map cycle with cnt>chain unique length fails and clears out");
        }
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 3, 2, a2);
            putPtrSlot(be, a2, 0x20, 2, 30, 999, e0); // next out of bounds >= ml
            expectMapPtrFail(m, 4096, "Map next >= maxLength fails and clears out");
        }
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 3, 2, a2);
            putPtrSlot(be, a2, 0x20, 2, 30, -2, e0); // negative next other than -1
            expectMapPtrFail(m, 4096, "Map next == -2 invalid negative index fails");
        }
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 20, 2, a2); // cnt=20 > ml=16
            putPtrSlot(be, a2, 0x20, 2, 30, -1, e0);
            expectMapPtrFail(m, 4096, "Map internalCount > maxLength fails");
        }
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 5, 2, a2);
            putPtrSlot(be, a2, 0x20, 2, 30, 0, e0);
            putPtrSlot(be, a2, 0x20, 0, 10, 5, e1);
            putPtrSlot(be, a2, 0x20, 5, 50, -1, e2); // chain terminates at -1 after 3 < cnt=5
            expectMapPtrFail(m, 4096, "Map early next==-1 with visited count < internalCount fails");
        }
        {
            uint64_t a2 = 0;
            expectMapPtrFail(mkMap(be, arena, 0x20, 16, 3, -1, a2), 4096, "Map head<0 with cnt>0 fails");
            expectMapPtrFail(mkMap(be, arena, 0x20, 16, -1, 0, a2), 4096, "Map internalCount<0 fails");
            expectMapPtrFail(mkMap(be, arena, 0x20, 200, 100, 0, a2), 10, "Map internalCount > maxCount fails");
            expectMapPtrFail(mkMap(be, arena, 0x20, 0, 1, 0, a2), 4096, "Map maxLength==0 with cnt>0 fails");
            expectMapPtrFail(mkMap(be, arena, 0x20, 250000, 1, 0, a2), 4096, "Map maxLength > 200000 cap fails");
        }
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 3, 0, a2);
            be.putU64(m + 0x10, 0);
            expectMapPtrFail(m, 4096, "Map entries ptr==0 with cnt>0 fails");
        }
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 0, -1, a2);
            check(rt.readMapIntPtr(m, out) && out.empty(), "Empty map internalCount==0 returns true with empty out");
            const uint64_t m2 = mkMap(be, arena, 0x20, 16, 0, 0, a2);
            be.putU64(m2 + 0x10, 0);
            out = {{-1, 1}};
            check(rt.readMapIntPtr(m2, out) && out.empty(), "Empty map internalCount==0 true even with arr==0");
        }
        expectMapPtrFail(0x80ULL, 4096, "readMapIntPtr mapObj non-user VA fails");
        expectMapPtrFail(0x40000000ULL, 4096, "readMapIntPtr mapObj unmapped fails");
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x20, 16, 3, 2, a2);
            putPtrSlot(be, a2, 0x20, 2, 30, 0, e0);
            putPtrSlot(be, a2, 0x20, 0, 10, -1, e1);
            be.addFailRange(a2 + 0x20, a2 + 0x20 + 16 * 0x20);
            expectMapPtrFail(m, 4096, "readMapIntPtr entries bulk read IO failure fails and clears out");
            be.clearFailRanges();
        }

        // LinkedHashMap<int,int> stride 0x18
        {
            uint64_t a2 = 0;
            const uint64_t m = mkMap(be, arena, 0x18, 16, 3, 1, a2);
            putIntSlot(be, a2, 1, 101, 3, 7);
            putIntSlot(be, a2, 3, 303, 0, -9);
            putIntSlot(be, a2, 0, 100, -1, 12);
            putIntSlot(be, a2, 2, 404, -1, 99); // decoy
            std::vector<std::pair<int32_t, int32_t>> outI = {{-1, -1}};
            check(rt.readMapIntInt(m, outI) && outI == std::vector<std::pair<int32_t, int32_t>>{
                      {101, 7}, {303, -9}, {100, 12}},
                  "readMapIntInt stride 0x18 key@+0x10 value@+0x14 next@+0x0C chain order");

            putIntSlot(be, a2, 3, 303, 1, -9); // cycle 1->3->1
            outI = {{5, 5}};
            check(!rt.readMapIntInt(m, outI) && outI.empty(), "readMapIntInt cycle detected and out cleared");

            putIntSlot(be, a2, 1, 101, 300, 7); // next out of bounds
            check(!rt.readMapIntInt(m, outI) && outI.empty(), "readMapIntInt next out of bounds false");

            check(!rt.readMapIntInt(mkMap(be, arena, 0x18, 16, 5, 0, a2), outI, 3) && outI.empty(),
                  "readMapIntInt maxCount respected");

            uint64_t a3 = 0;
            const uint64_t m0 = mkMap(be, arena, 0x18, 8, 0, -1, a3);
            check(rt.readMapIntInt(m0, outI) && outI.empty(), "readMapIntInt cnt==0 returns true empty");
        }
    }

    // --- 6. readCString & readIl2CppString on Il2CppRuntime ---
    {
        std::string s;
        const uint64_t odd = arena.alloc(64, 8) + 3; // %4 == 3
        be.putCString(odd, "OddAddressString");
        check(rt.readCString(odd, s) && s == "OddAddressString" && (odd % 4 != 0),
              "readCString odd byte-aligned VA succeeds");

        const uint64_t pageBase = 0x2A000000ULL;
        const uint64_t crossVa = pageBase + 0xFF5ULL; // 11 bytes left in page 1, rest in page 2
        be.mapPages(pageBase, 0x2000);
        be.putCString(crossVa, "CrossPageString_12345");
        check(rt.readCString(crossVa, s, 96) && s == "CrossPageString_12345",
              "readCString cross-page string concatenated correctly");
        check(!rt.readCString(crossVa, s, 10) && s.empty(), "readCString maxLen exceeded without NUL returns false");
        check(!rt.readCString(crossVa, s, 21) && s.empty(), "readCString maxLen == strlen (no NUL in range) false");
        check(rt.readCString(crossVa, s, 22) && s == "CrossPageString_12345",
              "readCString maxLen == strlen+1 includes terminating NUL succeeds");

        const uint64_t ctrlVa = arena.cstr(std::string("ab\x01" "cd", 5), false);
        check(!rt.readCString(ctrlVa, s, 96) && s.empty(), "readCString rejects 0x01 control character");
        const uint64_t tabVa = arena.cstr(std::string("ab\tcd", 5), false);
        check(!rt.readCString(tabVa, s, 96) && s.empty(), "readCString rejects tab 0x09 control character");
        const uint64_t delVa = arena.cstr(std::string("ab\x7F" "cd", 5), false);
        check(!rt.readCString(delVa, s, 96) && s.empty(), "readCString rejects 0x7F DEL character");

        const uint64_t emptyC = arena.cstr("", false);
        s = "x";
        check(rt.readCString(emptyC, s, 96) && s.empty(), "readCString allows empty C string returning true");

        const uint64_t utf8C = arena.cstr("placeholder", false);
        be.putCString(utf8C, "\xE4\xB8\xAD\xE4\xBA\x9A");
        check(rt.readCString(utf8C, s, 96) && s == "\xE4\xB8\xAD\xE4\xBA\x9A",
              "readCString preserves printable UTF-8 bytes");

        check(!rt.readCString(0, s) && s.empty(), "readCString va=0 false");
        check(!rt.readCString(0x800ULL, s) && s.empty(), "readCString non-user VA false");
        check(!rt.readCString(0x50000000ULL, s) && s.empty(), "readCString unmapped page false");

        // Cross-page read where continuation page read fails must fail (no partial fabrication).
        const uint64_t edgePage = 0x2B000000ULL;
        const uint64_t edgeVa = edgePage + 0xFF8ULL; // 8 bytes left in page 1, 14 more in page 2
        be.putCString(edgeVa, "ABCDEFGHIJKLMNO");   // 15 chars + NUL spans both pages
        check(rt.readCString(edgeVa, s, 96) && s == "ABCDEFGHIJKLMNO",
              "readCString 15-char string across pages succeeds when both pages readable");
        be.addFailRange(edgePage + 0x1000ULL, edgePage + 0x2000ULL); // page 2 IO failure
        check(!rt.readCString(edgeVa, s, 96) && s.empty(),
              "readCString fails when continuation page IO fails and clears out");
        be.clearFailRanges();

        const uint64_t neverMapped = 0x2C000000ULL;
        check(!be.isMapped(neverMapped, 4) && !rt.readCString(neverMapped, s, 96) && s.empty(),
              "readCString on genuinely never-mapped user VA page returns false");
    }

    {
        std::string s;
        const uint64_t strCn = arena.alloc(0x100);
        be.putIl2CppString(strCn, std::wstring(L"亚索"));
        check(rt.readIl2CppString(strCn, s) && s == "\xE4\xBA\x9A\xE7\xB4\xA2",
              "runtime readIl2CppString Chinese BMP");
        be.putIl2CppString(strCn, std::wstring(L""));
        be.putI32(strCn + 0x10, 0);
        check(rt.readIl2CppString(strCn, s) && s.empty(), "runtime readIl2CppString empty length=0 true");

        const uint64_t strE = arena.alloc(0x100);
        be.putI32(strE + 0x10, 2);
        be.putU16(strE + 0x14, 0xD83D);
        be.putU16(strE + 0x16, 0xDE00);
        check(rt.readIl2CppString(strE, s) && s == "\xF0\x9F\x98\x80",
              "runtime readIl2CppString U+1F600 surrogate pair to F0 9F 98 80");

        be.putU16(strE + 0x16, 0x0041);
        check(!rt.readIl2CppString(strE, s) && s.empty(), "runtime readIl2CppString invalid surrogate pair false");
        be.putI32(strE + 0x10, 1);
        be.putU16(strE + 0x14, 0xDC00);
        check(!rt.readIl2CppString(strE, s) && s.empty(), "runtime readIl2CppString lone low surrogate false");

        be.putI32(strE + 0x10, -1);
        check(!rt.readIl2CppString(strE, s) && s.empty(), "runtime readIl2CppString negative length false");
        be.putI32(strE + 0x10, 300);
        check(!rt.readIl2CppString(strE, s) && s.empty(), "runtime readIl2CppString length > default maxChars 256 false");

        const uint64_t str300 = arena.alloc(0x40 + 300 * 2);
        be.putI32(str300 + 0x10, 300);
        for (int i = 0; i < 300; ++i) be.putU16(str300 + 0x14 + i * 2, 0x0041);
        check(rt.readIl2CppString(str300, s, 512) && s.size() == 300 && s[0] == 'A' && s[299] == 'A',
              "runtime readIl2CppString custom maxChars honored");
        check(!rt.readIl2CppString(0, s) && s.empty(), "runtime readIl2CppString strObj=0 false");
        check(!rt.readIl2CppString(0x100, s) && s.empty(), "runtime readIl2CppString non-user VA false");
    }

    // clearCaches keeps binding, clears caches and classCacheLoaded
    rt.clearCaches();
    check(rt.gaBase() == GA && rt.gaSize() == GASize, "clearCaches keeps gaBase/gaSize binding");
    check(rt.anchors().pass(), "clearCaches keeps anchors");
    check(!rt.classCacheLoaded(), "clearCaches resets classCacheLoaded to false");
    check(rt.cachedClassCount() == 0, "clearCaches clears cached class count");
    check(rt.findClass("CSoGame") == 0, "clearCaches clears findClass cache");
    check(rt.loadClassCache(64) && rt.findClass("CSoGame") == sg.klass,
          "reload after clearCaches restores class cache");

    check(rt.ownFields(0) == nullptr && rt.ownFields(0x50000000ULL) == nullptr,
          "ownFields invalid/unmapped klass returns nullptr");
    check(!rt.ensureFields({0x50000000ULL}), "ensureFields on invalid klass returns false");

    {
        const ClassHandle baseStatic = makeClass(be, arena, "StaticBaseHolder", "", 0,
            {FieldSpec{"ms_instance", 0, 0x16, 0x15}}, 0x200);
        const ClassHandle derivedStatic = makeClass(be, arena, "StaticDerivedHolder", "", baseStatic.klass,
            {FieldSpec{"_ownInstanceField", 0x10, 0x06, 0x12}}, 0x200);
        check(baseStatic.staticFields != derivedStatic.staticFields, "fixture distinct static_fields buffers");
        const auto sfa = rt.staticFieldAddress(derivedStatic.klass, "ms_instance");
        check(sfa.has_value() && *sfa == baseStatic.staticFields,
              "inherited static field address uses declaring class static_fields (not derived)");
    }

    std::printf("il2cpp_test summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
