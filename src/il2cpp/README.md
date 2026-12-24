# il2cpp 模块（已实现，外部只读）

实现文件：`src/il2cpp/il2cpp_runtime.h` / `src/il2cpp/il2cpp_runtime.cpp`（CMake 静态库 `jcc_core_read` 的一部分；只依赖 `drv::IReadBackend`，不链接 SDK，不执行远程函数）。

- **锚点与失败关闭**：`bind(gaBase, gaSize)` 读取模块 `MZ`、`s_GlobalMetadata`（`magic=0xFAB11BAF`、`ver=31`）、`classCache` 指针槽与 assembly 向量 `[begin,end)` 槽位计算 `asmCount` 并检查 `MetadataAnchors::pass()`；`verifyAnchors()` 重读核对；`clearCaches()` 在进程身份变化时清类/字段缓存。
- **类缓存与 `FieldInfo` 缓存**：`loadClassCache(maxSlots=65536)` 一次性幂等读 classCache 槽数组（覆盖非泛型 TypeDef `typeIndex` 空间；实测槽数上限约 45,917，闭合泛型不在其中），批量 scatter 读 `0x140` 类头与页内 C 字符串（类名/命名空间/`FieldInfo.name`，不裸读 `s_GlobalMetadata` 字符串池）。`classInfo` 返回的 `const ClassInfo*` 在 `clearCaches` 前地址稳定；字段数组 `fieldCount` 上限 1024，`FieldInfo` 步长 `0x20`，从 `type+8` 读 4 字节得到 `attrs16`（`typeEnum` 在 `type+0xA`）。静态标志为 `(attrs & 0x50) != 0`（`Static=0x10` | `Literal=0x40`）。`fieldOffset` 沿继承链**派生→基**查找，支持精确运行时字段名与友好属性名（自动匹配 `<name>k__BackingField`）；`staticFieldAddress` 沿链定位**声明类**并用其 `static_fields` 计算槽地址（`offset<0` 判无效）。
- **闭合泛型与容器适配**（全部 fail-closed：失败清空 `out` 并返回 `false`，绝不把失败读当 0 值使用）：
  - `List<T>`：从列表实例自身 `klass`（不在 classCache 的闭合泛型）的 `FieldInfo` 解析 `_items`/`_size` 偏移并按 `klass` 缓存；校验 `0 <= size <= maxCount`、`size <= array.maxLength`（`+0x18` 8 字节 `uintptr`）且数组长度合理。
  - 自定义 `LinkedHashMap`（`int→ptr` 步长 `0x20`：key `+0x00`、next `+0x0C`、value `+0x10`；`int→int` 步长 `0x18`：next `+0x0C`、key `+0x10`、value `+0x14`）：读 `map+0x10` entries 数组指针、`+0x40` `internalCount`、`+0x50` `headIndex`，沿 `head→next` 链用 visited 位图做环检测与 `[0, maxLength)` 越界检查，严格校验收集节点数 `== internalCount`；空 map（`internalCount==0`）返回 true 空结果。
- **测试**：`tests/il2cpp_test.cpp`（185 项断言，含非对齐类名字符串、不在 classCache 的闭合泛型 `List`、容器链表乱序/环/越界/计数不符/部分读取失败、跨页与代理对 `Il2CppString`、继承静态字段声明类 `static_fields` 等）与 `tests/selftest.cpp`（只读 `mem` 辅助函数 49 项断言）。
