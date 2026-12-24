// External read-only IL2CPP runtime metadata walker (no remote il2cpp_* calls, ADR-003/011).
// Caches class headers and FieldInfo per process; resolves closed-generic List<T> FieldInfo from
// the instance's own klass rather than scanning classCache; validates custom containers strictly.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "drv/read_backend.h"

namespace jcc::il2cpp {

struct Il2CppOffsets {
    uint64_t asmVecBeginRva = 0xB0C8A28ULL;
    uint64_t asmVecEndRva = 0xB0C8A30ULL;
    uint64_t classCacheSlotRva = 0xB0C97E8ULL;
    uint64_t globalMetadataSlotRva = 0xB0C99E8ULL;

    uint64_t klassImage = 0x0;
    uint64_t klassName = 0x10;
    uint64_t klassNamespace = 0x18;
    uint64_t klassParent = 0x58;
    uint64_t klassFieldsPtr = 0x80;     // uint64 pointer to FieldInfo array
    uint64_t klassStaticFields = 0xB8;  // uint64
    uint64_t klassInstanceSize = 0xF8;  // int32
    uint64_t klassFieldCount = 0x124;   // uint16
    uint64_t klassInitByte = 0x136;     // byte; bit0 = initialized

    uint64_t fieldStride = 0x20;
    uint64_t fieldName = 0x0;
    uint64_t fieldType = 0x8;
    uint64_t fieldParent = 0x10;
    uint64_t fieldOffset = 0x18;        // int32
};

struct FieldEntry {
    std::string name;       // runtime field name (may be "<prop>k__BackingField")
    int32_t offset = 0;
    uint8_t typeEnum = 0;   // byte [typePtr + 0xA]
    uint16_t attrs = 0;     // u16 [typePtr + 8]
    uint64_t typePtr = 0;
    bool isStatic() const noexcept { return (attrs & 0x50) != 0; } // Static=0x10 | Literal=0x40
};

struct ClassInfo {
    uint64_t klass = 0;
    std::string name;
    std::string namespaceName;
    uint64_t parentKlass = 0;
    uint64_t image = 0;
    uint64_t fieldsPtr = 0;
    uint64_t staticFields = 0;
    int32_t instanceSize = 0;
    uint16_t fieldCount = 0;
    uint8_t initByte = 0;
    bool headerValid = false;
};

struct MetadataAnchors {
    bool mzOk = false;
    uint64_t globalMetadata = 0;
    uint32_t metadataMagic = 0;
    uint32_t metadataVersion = 0;
    uint64_t classCachePtr = 0;
    uint64_t asmBegin = 0;
    uint64_t asmEnd = 0;
    uint32_t asmCount = 0;
    bool pass() const noexcept {
        return mzOk && metadataMagic == 0xFAB11BAFu && metadataVersion == 31u &&
               asmCount >= 16u && asmCount <= 512u &&
               drv::isUserVa(globalMetadata) && drv::isUserVa(classCachePtr);
    }
};

class Il2CppRuntime {
public:
    explicit Il2CppRuntime(drv::IReadBackend& backend, Il2CppOffsets offsets = {});
    ~Il2CppRuntime();
    Il2CppRuntime(const Il2CppRuntime&) = delete;
    Il2CppRuntime& operator=(const Il2CppRuntime&) = delete;

    bool bind(uint64_t gameAssemblyBase, uint64_t gameAssemblySize);
    bool verifyAnchors(); // re-reads metadata magic + version + GA MZ; false on drift

    uint64_t gaBase() const;
    uint64_t gaSize() const;
    const MetadataAnchors& anchors() const;
    void clearCaches();   // clears klass/field/generic caches; keeps binding

    // One-time load of class cache pointer array (cached for process lifetime).
    bool loadClassCache(size_t maxSlots = 65536);
    bool classCacheLoaded() const;
    size_t cachedClassCount() const;

    // Batched ensure of class headers and FieldInfo (+ names, type attrs/typeEnum).
    // Works for closed generic klass NOT present in classCache as well.
    // For direct klass addresses do NOT require init byte bit0, only structural sanity
    // (name printable ASCII/UTF-8, 0<=fieldCount<=1024, valid fieldsPtr when fieldCount>0, instanceSize sane).
    bool ensureKlasses(const std::vector<uint64_t>& klassAddrs, bool needFields = true);
    bool ensureFields(const std::vector<uint64_t>& klassAddrs);

    const ClassInfo* classInfo(uint64_t klass); // loads header on demand; pointer stable until clearCaches()
    const std::vector<FieldEntry>* ownFields(uint64_t klass); // loads fields on demand; nullptr on failure
    std::vector<FieldEntry> allInstanceFields(uint64_t klass); // base -> derived, non-static, bounded chain <=32
    std::vector<FieldEntry> allStaticFields(uint64_t klass);   // base -> derived, isStatic()

    bool isSubclassOf(uint64_t klass, uint64_t baseKlass); // bounded <=32 chain with cycle protection

    // Deterministic match among classCache klasses: highest fieldCount first, then lowest address.
    uint64_t findClass(const std::string& name, const std::string& namespaceName = "", uint16_t minFieldCount = 0) const;
    std::vector<uint64_t> findClasses(const std::string& name, uint16_t minFieldCount = 0) const;

    // Field offset lookup across base chain (derived class first). When staticOnly=false only instance fields
    // are considered (offset >= 0). Matches exact name OR "<name>k__BackingField" when given friendly property name.
    std::optional<int32_t> fieldOffset(uint64_t klass, const std::string& nameOrProperty, bool staticOnly = false);
    std::optional<uint64_t> staticFieldAddress(uint64_t klass, const std::string& name);

    // Containers (fail-closed: out is cleared on failure and false returned):
    // List<T>: _items/items and _size/size offsets from live FieldInfo of list object's klass (cached per klass).
    // Validates 0 <= size <= maxCount, size <= array.maxLength (u64 at +0x18), array.maxLength sane.
    bool readListPtr(uint64_t listObj, std::vector<uint64_t>& outElems, uint32_t maxCount = 1024);
    bool readListInt32(uint64_t listObj, std::vector<int32_t>& outVals, uint32_t maxCount = 4096);

    // Custom LinkedHashMap (live-verified layout):
    // outer: entries arr ptr +0x10, internalCount i32 +0x40, headIndex i32 +0x50; array len u64 +0x18, data +0x20.
    // Linked traversal via headIndex -> next (+0x0C) with visited bitmap, bounds 0 <= idx < maxLength,
    // stops at next == -1; requires visited entry count == internalCount and internalCount <= maxCount.
    // LinkedHashMap<int,Tptr> (stride 0x20): key i32 @+0x00, next i32 @+0x0C, value ptr u64 @+0x10.
    // LinkedHashMap<int,int> (stride 0x18): next i32 @+0x0C, key i32 @+0x10, value i32 @+0x14.
    // Empty map (internalCount==0) is a valid empty result (returns true, out empty).
    bool readMapIntPtr(uint64_t mapObj, std::vector<std::pair<int32_t, uint64_t>>& out, uint32_t maxCount = 4096);
    bool readMapIntInt(uint64_t mapObj, std::vector<std::pair<int32_t, int32_t>>& out, uint32_t maxCount = 4096);

    // Strict C string reader: VA may be byte-aligned (no %4 alignment requirement); rejects control chars,
    // missing NUL within page-bounded maxLen, and read failures. Returns true with out set on success.
    bool readCString(uint64_t va, std::string& out, size_t maxLen = 96);
    // Strict Il2CppString reader (length i32 @+0x10, UTF-16LE chars @+0x14); empty string returns true with "".
    bool readIl2CppString(uint64_t strObj, std::string& outUtf8, uint32_t maxChars = 256);

    // Shared read helpers (backend ioStats tracks all IO).
    template <typename T>
    bool readVal(uint64_t va, T& out) { return readRaw(va, &out, sizeof(T)); }
    bool readRaw(uint64_t va, void* dst, size_t size);
    bool scatterRaw(std::vector<drv::ScatterEntry>& entries);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace jcc::il2cpp
