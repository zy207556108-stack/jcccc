# 子任务 F 报告：运行时元数据入口与 IL2CPP 外部只读结构锚点复核

> 范围：仅静态与本地文件分析（未启动游戏、未加载 DEV_TAO_VM SDK、未注入/附加进程、未改游戏文件）。
> 样本：`D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\x64\package\GameAssembly.dll`
> ImageBase（静态首选基址）：`0x180000000`（运行时必须加上实际模块基址，以下同时给出 VA 与 RVA）。
> 样本磁盘 SHA-256（沿用 docs/07 基线）：`F770C1A11C21FF212F3867F70CB53A0E5D193C1E4A30AC84B4F3DCC4E69AB60A`。

---

## 0. 结论速览

1. **可以不依赖运行时解密整个 metadata 文件头来枚举已加载类型和字段偏移**：本客户端 IL2CPP 运行时在 `GameAssembly.dll` 内保留了真实内存结构。外部只读直接读 `s_GlobalMetadata` / domain 的 assembly 向量或 image→typeIndex→classCache 链，最终读取 **`klass->fields`（内联 `FieldInfo` 结构数组，步长 `0x20`）的 `FieldInfo.offset`（+`0x18`）** 即可拿到运行时真实字段偏移。
2. **字段偏移与 IFix 正交**：IFix 替换的是方法执行体/解释桥（method pointer / runtime_invoke 路径），不重排已有原生类的实例字段布局。外部只读 `FieldInfo.offset` + `klass->static_fields` 天然拿到运行时布局引擎算出的实际偏移（含继承累积），比 `dump.cs` 静态偏移或自算字段尺寸更稳；但 IFix 仍可改变字段*语义*、引入代理对象（`__Generated` 程序集已存在于 image 列表），因此数值必须与画面交叉验证。
3. **导出表可用但大量地址相同是链接器 ICF，不是假导出**：核查了导出桩的最终跳转目标，例如 `il2cpp_class_get_name`、`il2cpp_field_get_parent`、`il2cpp_image_get_assembly` 共享同一代码是因为它们都只是 `mov rax,[rcx+0x10]; ret`。少数 API 如 `il2cpp_object_get_class`、`il2cpp_assembly_get_image`、`il2cpp_image_get_name`、`il2cpp_field_get_name`、`il2cpp_class_get_image` 都返回 `[rcx]`，同样符合各自结构首字段布局。**但正式外部方案不应远程调用任何 `il2cpp_*` 导出**，只把它们的函数体当作静态确认结构偏移的证据。
4. 外部只读有两个必要前置门控：
   - 类字段初始化标志：`byte [klass + 0x136] & 1`（`class_ensure_fields` 检查该位后才视为可用）。
   - 类型 class 缓存槽非空：按 `typeIndex` 查全局缓存 `Il2CppClass*` 表时，未实例化/未加载的类型槽可能为 `0`；不能假定所有 typeIndex 都有非空 `klass`。已进入对局后目标战斗/管理类一般已被加载，仍需运行时实测验证。

---

## 1. 模块身份与 TenProtect 补丁证据（已证实·静态）

### 1.1 PE 与保护节

- `GameAssembly.dll` 397 个命名导出，其中 252 个以 `il2cpp_` 开头。`il2cpp_init` 在 VA `0x18057B0E0`（RVA `0x57B0E0`）。
- `il2cpp_init` 反汇编（`.text:0x18057B0E0`）：
  - `0x18057B0E9 lea rdx, [rip+0x8ba537f]` → `0x18912046F`：该处首字节为 `0x00`，即**空字符串 `""`**；下一段文本是 `"MakePatchByFile"`，不要误读成自定义解密钩子参数。
  - `call 0x1805B4F74`：后续函数涉及 `AreFileApisANSI`、`EnumSystemLocalesEx` 等，属于全球化/locale 初始化。
  - `call 0x1804F3870`：真正的 `Runtime::Init`（内部打开 `mscorlib.dll`、`__Generated` 并初始化核心类型）。

### 1.2 元数据文件读取路径被 TenProtect 接管（运行期有效）

- 文件打开主体 `sub_1804F50C0`（VA `0x1804F50C0`）拼接 `Metadata` 目录路径、打开 `global-metadata.dat`，在 `0x1804F51FC` 调用 `sub_1804EB920` 读取/映射文件。
- 磁盘上 `sub_1804EB920`（VA `0x1804EB920`）入口已被改写为跳转桩：
  ```asm
  0x1804eb920  push rax
  0x1804eb921  movabs rax, 0x18b9ffc30
  0x1804eb92b  xchg qword ptr [rsp], rax
  0x1804eb92f  ret
  ```
  原函数剩余主体正好从 `0x1804EB931` 开始（`0x1804EB920 + 0x11`）。
- 跳到的 WuKong 钩子 `0x18B9FFC30`（位于可执行节 `.Sgxm0`）：
  1. 先调用原始主体（经 `0x18B9FFCB0` `jmp 0x1804EB931`）并把返回值保存在 `rbx`。
  2. 检查一次性开关字节 `[0x18BA697F8]`（文件内初值 `1`），随后清零。
  3. 调 `0x18B9FB820(ctx, "global-metadata.dat", &size)`：按文件名双哈希（`0x81C4C24B68A9F0B2`）选择资源 **`FindResourceA(hModule, MAKEINTRESOURCE(0x82), "CFG")`**，再 `SizeofResource`/`LoadResource`/`LockResource`。
  4. 调 `0x18B9F5F30`（XXTEA 变体，基础密钥 `"E8FF"` 补零到 16 字节）解出元数据容器并替换返回值，同时存入全局槽 `0x18BA6C2F0`。
- `GameAssembly.dll` 的 PE 资源目录 RVA `0xC0E3000`（在 `.rsrc2` 节）确实只有一项：`Type="CFG"`（标准 UTF-16 存储，早期 pefile 顶层打印异常系解码方式问题，原始目录 `43 00 46 00 47 00` 明确）、**ID 130（0x82）**、语言 2052、大小 `0x43A9674`（70,948,468 字节）。
- 外层解出的缓冲区经过 `GlobalMetadata` 初始化函数 `0x180555BB0` 做第二步原地解密：调用 ChaCha20 变体流解密 `0x1804EC0C0` 解 `metadata + 8` 的 32 字节（PRF `0x1804EB590` 为 20 轮 ChaCha，自定义常量 `[0x8C2790DC,0xF29F7667,0x185EAA71,0x2A9371C7]`，密钥在 `.data:0x18B07B9F0` 共 32 字节，nonce 取该密钥前 8 字节，64 位计数器为 0）。作为交叉验证，同算法先用密钥 `0x18B07B9D0` 解 `.data:0x18B07B9B8` 的 20 字节密文，结果为精确 ASCII `"global-metadata.dat\0"`。

结论：**运行时内存中的 `s_GlobalMetadata` 指向的是 WuKong 解码后且头部 `+8..+0x27` 已解密的元数据缓冲区**。字符串标识池则按引用在首次访问时由 `GetStringFromIndex`（VA `0x1805553A0`）原地 XOR 解密（256 字节密钥表在 `.data:0x18B07BA20`），未被访问过的字符串在原始内存中仍是密文——所以**生产外部读取不要直接去全局 string 池按偏移裸读字符串**，而应走已解码的 `Il2CppClass.name`（`const char*`）和 `FieldInfo.name`（`const char*`）指针（运行时类型加载时已经通过 `GetStringFromIndex` 解码并赋值，见 `0x180551EC0`、`0x180551E00`）。此点属于关键实践差异。

---

## 2. 全局锚点（模块相对，已证实·静态代码）

外部只读时先校验 `GameAssembly.dll` 模块身份（文件哈希/大小 + PE TimeDateStamp/SizeOfImage），再用 `base + RVA` 读取以下全局指针槽：

| 锚点 | VA（ImageBase=0x180000000） | RVA | 证据与读法 |
|---|---:|---:|---|
| `s_GlobalMetadata` 指针槽 | `0x18B0C99E8` | `0xB0C99E8` | `GlobalMetadata` 初始化 `0x180555BFA: mov [rip+...], rax` 写入元数据基址；取串函数 `0x1805553B2` 读取它 |
| `s_GlobalMetadataHeader` 指针槽 | `0x18B0C9A48` | `0xB0C9A48` | `0x180555C25` 写入同一缓冲区基址 `rax`；image/class 访问器（如 `0x180551ECB`）均通过它读表偏移 |
| 根 domain 指针槽（`il2cpp_domain_get` 数据源） | `0x18B0C97A0` | `0xB0C97A0` | `il2cpp_domain_get` 导出 `0x18057ACF0` → `jmp 0x180553BD0`；`0x180553BD4 mov rax,[rip+...]` 读取该槽，非空即返回。域对象大小 `0x38`（惰性创建） |
| 全局 assembly 指针向量对象（`std::vector<Il2CppAssembly*>` 布局） | `0x18B0C8A28`（对象起始） | `0xB0C8A28` | 见下方精确向量布局，推荐作为枚举已加载程序集的首选只读入口 |
| 按 typeIndex 缓存的 `Il2CppClass*` 数组指针槽 | `0x18B0C97E8` | `0xB0C97E8` | `0x180555CCF` 分配并保存（元素数 = `typeDefinitionsSize / 0x58`）；`0x18055584E mov rax,[rip+...]` → `0x18B0C97E8`，按 `[array + typeIndex*8]` 取 `Il2CppClass*` |

### 2.1 `Il2CppAssembly` 列表指针与数量（精确）

`il2cpp_domain_get_assemblies` 导出 `0x18057AD00`：
```asm
0x18057ad09 call 0x1804c44a0      ; 返回 lea rax, [0x18B0C8A28]
0x18057ad0e mov rcx, [rax+8]     ; end
0x18057ad12 sub rcx, [rax]       ; end - begin
0x18057ad15 sar rcx, 3           ; / 8 = 指针个数
0x18057ad19 mov [rbx], rcx       ; *size = count
0x18057ad1c mov rax, [rax]       ; 返回 begin（Il2CppAssembly**）
```
同时 `0x1804CA640` 的 push_back 代码确认该 24 字节向量三个槽位：
- **`begin = *(uint64_t*)(GA_base + 0xB0C8A28)`**
- **`end   = *(uint64_t*)(GA_base + 0xB0C8A30)`**（每次 push 增加 8）
- **`capacity_end = *(uint64_t*)(GA_base + 0xB0C8A38)`**
- `assemblyCount = (end - begin) / 8`；第 `i` 个 `Il2CppAssembly*` = `*(uint64_t*)(begin + i*8)`。
- `il2cpp_domain_assembly_open`（经 `0x1804C8C70`）也遍历同一 `[0x18B0C8A28, 0x18B0C8A30)` 区间，因此该向量就是运行时 domain 查询所用的 assembly 列表。
- 旁证（部分验证）：domain 对象内部在 `0x180553C09` 处使用 `domain + 0x18` 作为内部容器地址，但不必依赖它，直接用上面的全局向量槽更明确。

---

## 3. 运行时结构偏移（均由导出函数/访问器指令直接证实）

> 以下偏移来自本客户端 `GameAssembly.dll` 内函数机器码，非套用网上通用版本结构体。

### 3.1 `Il2CppAssembly`

| 字段 | 偏移 | 证据 |
|---|---:|---|
| `image` (`Il2CppImage*`) | `+0x00` | `il2cpp_assembly_get_image` 导出 `0x180513B20` → `0x18007EED0: mov rax,[rcx]; ret` |
| assembly 名 C 字符串指针（不带 `.dll`，如 `"ChessBattle"`） | `+0x18` | `il2cpp_domain_assembly_open` 内部 `0x1804C8CA8: mov r8,[r8+0x18]` 用于名称比较；`0x180551E48` 将字符串写入 `struct+0x18` |

### 3.2 `Il2CppImage`

| 字段 | 偏移 | 证据 |
|---|---:|---|
| `name` (`const char*`，形如 `"ChessBattle.dll"`) | `+0x00` | `il2cpp_image_get_name` → `0x18007EED0 ([rcx])`；`0x180551EF8 mov [r14], rax` 直接写入 image 首字段 |
| `typeCount` (`uint32_t`) | `+0x18` | `il2cpp_image_get_class_count`（`0x18057B0C0`）调用 `0x180004AF0: mov eax,[rcx+0x18]; ret` |
| 类型元数据信息指针（首 dword 为 `typeStart`） | `+0x28` | `0x180553B10: mov rax,[rcx+0x28]; mov r8d,[rax]; add r8d, edx`；在 `0x180551F2C..0x180551F36` 可见 `[image+0x28]` 指向的结构首字段被写入 metadata 记录的 `typeStart`（record `+8`） |
| 类名哈希/查找缓存指针（惰性） | `+0x30` | `il2cpp_class_from_name` 实际体 `0x18055E1F8: cmp qword [rcx+0x30], 0` 检查并初始化查找表；外部不触发初始化，优先用下述 typeStart/typeCount 或已缓存 class 表 |

### 3.3 `Il2CppClass`

| 字段 | 偏移 | 证据（函数体指令） |
|---|---:|---|
| `image` (`Il2CppImage*`) | `+0x00` | `il2cpp_class_get_image`（`0x180513B20`）返回 `[rcx]` |
| `name` (`const char*`) | `+0x10` | `il2cpp_class_get_name`（`0x18057AA60`）→ `0x180004D50: mov rax,[rcx+0x10]; ret` |
| `namespaze` (`const char*`) | `+0x18` | `il2cpp_class_get_namespace`（`0x18057AA70`）→ `0x180008EA0: mov rax,[rcx+0x18]; ret` |
| 内联 `byval_arg`（`Il2CppType` 嵌入结构） | `+0x20` | `il2cpp_class_get_type`（`0x1804C4CA0`）：`lea rax,[rcx+0x20]; ret`（即 `&klass->byval_arg`；`Il2CppType.data` 在 type 结构 `+0`，部分类型类型码在 `type+0xA`，见 `0x18055F670`） |
| `parent` (`Il2CppClass*`) | `+0x58` | `il2cpp_class_get_parent`（`0x18057AA90`）→ `0x180514650: mov rax,[rcx+0x58]; ret` |
| `fields`（**内联 `FieldInfo` 结构数组基址**，非指针数组！） | `+0x80` | `il2cpp_class_get_fields` 实际体 `0x180512C7A: mov rax,[rbx+0x80]`；步进逻辑 `0x180512C96..0x180512CB2` 明确按 `field_count << 5`（乘 `0x20`）计算末端，迭代器每次 `+0x20` |
| `static_fields` (`uint8_t*` 静态字段数据块) | `+0xB8` | `il2cpp_class_get_static_field_data`（导出地址 `0x180004B90`）：`mov rax,[rcx+0xB8]; ret`；静态字段寻址 `0x1804F62A6: movsxd r8,[rbx+0x18]; add r8,[klass+0xB8]` |
| `instance_size` (`int32_t`) | `+0xF8` | `il2cpp_class_instance_size` → `0x180513B60: mov eax,[rcx+0xF8]; ret` |
| `data_size` (`int32_t`) | `+0x10C` | `il2cpp_class_get_data_size`（`0x18057A9C0`）：`mov eax,[rcx+0x10C]; ret` |
| `flags` (`uint32_t`) | `+0x118` | `il2cpp_class_get_flags`：`mov eax,[rcx+0x118]; ret` |
| `typeToken` (`uint32_t`) | `+0x11C` | `il2cpp_class_get_type_token`：`mov eax,[rcx+0x11C]; ret` |
| `field_count` (`uint16_t`) | `+0x124` | `il2cpp_class_num_fields` → `0x180514190: movzx eax, word ptr [rcx+0x124]; ret`；`get_fields` 中也以 `word` 检查 |
| `rank` (`uint8_t`) | `+0x132` | `il2cpp_class_get_rank`：`movzx eax, byte ptr [rcx+0x132]; ret` |
| 初始化状态位（`byte` 位域，bit0 为 fields/类初始化检查位） | `+0x136` | `class_ensure_fields`（`0x1805190A2`）：`test byte ptr [rcx+0x136], 1`；未置位则进入锁+初始化流程。**外部只读不要触发初始化，应在该位为 1 时读取，否则跳过/重试** |

同时 `Il2CppObject` 的对象头首字段 `klass` 在 `object + 0x00`（由 `il2cpp_object_get_class` 同样走 `[rcx]` 合并体证实）。

### 3.4 `FieldInfo`（内联元素，元素大小 `0x20` 字节）

数组地址：`fieldsArray = *(uint64_t*)(klass + 0x80)`，第 `i` 个字段的地址为 **`fieldAddr = fieldsArray + i * 0x20`**（`i` 从 `0` 到 `field_count-1`）。

| 字段 | 元素内偏移 | 证据 |
|---|---:|---|
| `name` (`const char*`) | `+0x00` | `il2cpp_field_get_name` → `0x18007EED0: mov rax,[rcx]; ret`（字符串已由运行时加载字段时解码，可直接外部只读） |
| `type` (`const Il2CppType*`) | `+0x08` | `il2cpp_field_get_type` → `0x1804F3460: mov rax,[rcx+8]; ret`；`field_get_flags` 亦先读 `[rcx+8]` 再读 `[type+8]` 的 uint16 flags |
| `parent` (`Il2CppClass*`) | `+0x10` | `il2cpp_field_get_parent` → `0x180004D50: mov rax,[rcx+0x10]; ret`；静态字段读取也用 `field+0x10` 作所属 klass |
| `offset` (`int32_t`) | `+0x18` | `il2cpp_field_get_offset` → `0x1804F3080: movsxd rax, dword ptr [rcx+0x18]; ret` |

**静态与实例字段寻址规则（已由 `0x1804F6251..0x1804F62B1` 机器码确认）：**
- 判断静态字段：读 `typePtr = [field+8]`，检查 `word [typePtr+8]` 属性标志（静态分支判断位见 `byte [type+8] & 0x40`，代码在 `0x1804F620C`）；也建议以 `field.offset >= 0` 和字段名/值域联合校验。
- **静态字段地址**（正常快速路径）：`staticAddr = *(uint64_t*)(klass + 0xB8) + (int32_t)field.offset`（`0x1804F62AA` 原指令 `add r8, qword ptr [rax+0xB8]`，其中 `r8` 为符号扩展后的 `field.offset`，`rax` 为 `parent klass`）。注意代码在 `offset == -1` 时走慢路径（`0x1804F625A cmp dword [rbx+0x18], -1`），所以外部读到 `-1` 时必须视为无效/未就绪而不是去减地址。
- **实例字段地址**：`instanceAddr = objectBase + (int32_t)field.offset`（IL2CPP 对象字段偏移已包含对象头；实例头 `klass` 在 `+0`、`monitor` 在 `+8`，常规首字段从 `0x10` 起）。仍需运行时单字段画面对照确认具体类字段值。

### 3.5 从 `Il2CppImage` 获取类型 index 与已缓存 `Il2CppClass*`

机器码确认的查表链（`il2cpp_image_get_class` 导出 `0x18057B0B0` → `0x180560C60` → `0x180512040`/`0x180553B10` → `0x1805557B0`/`0x180555830`）：
1. `typeCount = *(uint32_t*)(image + 0x18)`
2. `typeStart = *(uint32_t*)( *(uint64_t*)(image + 0x28) )`（即 `image+0x28` 指向结构的第一个 uint32）
3. 第 `i` 个类型的 `typeIndex = typeStart + i`
4. 已缓存类指针数组：
   - 数组基址指针槽在 `GA_base + 0xB0C97E8`：先读 `classCacheArray = *(uint64_t*)(GA_base + 0xB0C97E8)`。
   - 若 `classCacheArray != 0`：候选 `klass = *(uint64_t*)(classCacheArray + typeIndex*8)`。
   - `klass == 0` 表示该类型尚未被运行时装载到 class cache（`0x18055585C` 在槽为 0 时走 `0x180552DD0` 惰性装载）。外部只读**不应调用**该装载器，遇到 0 跳过；对目标业务类型（战斗/商店控制器）可在进入对局并产生界面后重读。

---

## 4. 推荐外部只读端到端验证链（不调用游戏函数）

1. **模块与全局一致性校验**：
   - 用驱动读 `GameAssembly.dll` PE 头，核对 `SizeOfImage = 0x11030000`、机器码及已知字节签名（如 `il2cpp_init` 或锚点周边指令字节）确认客户端构建未变。
   - 读取 `s_GlobalMetadata`（`base+0xB0C99E8`）与 `s_GlobalMetadataHeader`（`base+0xB0C9A48`）：两指针非空且用户态对齐，首 4 字节应为 `0xFAB11BAF`、版本字段为当前版本（离线解出的资源为 31，运行时以实际内存复核）。
2. **进程/域代际校验**：
   - 读根 domain 槽（`base+0xB0C97A0`）与 assembly 向量 `[begin,end)`（`base+0xB0C8A28/30`），确保 `begin <= end`、`(end-begin)%8==0`、count 合理（静态资源中 image 表为 107 项；运行时 `ScriptingAssemblies.json` 有 138 个声明程序集，实际加载数以 `end-begin` 实测为准）。注意外部只读 `end` 与 `begin` 应做两遍一致性检查（防遍历中途 push_back 扩容）。
3. **定位目标 assembly 与 image**：
   - 遍历 `begin[i]` → `assembly` → `image = *(assembly+0)`，读 C 字符串 `image->name`（`*(image+0)`，例如 `"ChessBattle.dll"` / `"ChessBattleData.dll"`，限制长度 ≤ 260 且可打印 ASCII）。
   - 也可读 `assembly+0x18` 的名称做二次匹配（如 `"ChessBattle"`）。
4. **按名字/字段签名找目标 `klass`**：
   - 路线 A（按 typeIndex 扫已缓存类）：对 image 的 `i in [0,typeCount)` 计算 `typeIndex = typeStart+i`，读 `classCacheArray[typeIndex]`；非空时先校验 `*(uint64_t*)klass`（即 `klass->image`）指回本 image 或合理模块地址，再读 `name = *(klass+0x10)`、`ns = *(klass+0x18)` 并比对候选类名（来自已生成的 `dump.cs`）。此法**不需要枚举字符串元数据池**，且名字已是解码后的 C 字符串。
   - 路线 B（从活对象反查 `klass`）：若目标类不在 class cache，可在已知 UI/战斗管理对象实例上从 `obj+0` 读 `klass`，或遍历对象字段中的引用指针并用 `klass->name`/`namespace` 校验归属——适合解决少数热更代理对象。
5. **枚举字段并生成字段偏移缓存**：
   - 检查 `field_count = *(uint16_t*)(klass+0x124)` 在 `1..2048` 合理范围，且 `byte [klass+0x136] & 1`（已初始化）为真、`fieldsArray = *(klass+0x80)` 非空。
   - 对每个字段读内联 `FieldInfo`（步长 `0x20`）：`namePtr=[f]`, `typePtr=[f+8]`, `parent=[f+0x10]`, `offset=[f+0x18]`（要求 `offset >= 0` 且 `< klass->instance_size` 或合理静态偏移；`parent` 应等于当前 `klass` 或其基类——注意运行时 `fields` 是否包含继承字段由本构建决定，外部应以 `parent` 字段过滤声明于本类的字段，必要时沿 `parent` 链遍历基类 `klass`）。
   - 对静态字段验证地址为 `*(klass+0xB8) + offset`（`static_fields` 非空、`offset != -1`）；对实例字段在活对象上验证值域。
6. **两遍一致性提交**：
   - 读取前后两次核对 `domain`、`assembly vector begin/end`、`klass`、`static_fields`、`fieldsArray`；任一变化或关键字段值域失败则丢弃本轮快照。

### 建议运行时实测的 4 个验收点（当前静态无法替代）
- `GameAssembly.dll` 运行模块基址与磁盘是否一致映射上述 `.data` 全局槽（PE 重定位后 RVA 不变，通常直接成立，但需真机 attach 读回确认）。
- `ChessBattle.dll`（静态离线解出的 107 image 中编号 96）在运行 domain 向量中是否同样存在、实际 `typeCount` 与 `klass` cache 非空率。
- `fields` 数组是否只含本类声明字段（用 `FieldInfo.parent == klass` 检查比例确认），以及实例字段 `FieldInfo.offset` 与画面金币/商店槽值是否一致。
- `byte [klass+0x136] & 1` 在不同场景（大厅、进对局、重连）的置位时机；确保未初始化时不误判为空列表。

---

## 5. IFix 与字段偏移稳定性评估

### 5.1 IFix 改什么、不改什么

- **IFix 主要替换方法体/执行桥**：它将目标方法的执行重定向到解释器（修改 `MethodInfo` 的 methodPointer/invoker 或通过 hook 进入解释桥）。因此：
  - 静态 `dump.cs` 或 `script.json` 中的方法地址/RVA 只能当研究线索；部分函数还被 TenProtect `.tvm0` 虚拟化保护，运行期方法入口也可能落到壳跳板。
  - 本报告和项目方案**不依赖方法地址**，只依赖字段布局与对象图，正确规避了这类不确定性。
- **IFix 不重排既有 AOT 类的实例字段偏移**：既有类的对象内存布局在 IL2CPP 编译期固定，并由 IL2CPP 启动时的类布局引擎写入 `FieldInfo.offset` 和 `instance_size`。热更新代码若新增字段，一般通过新热更类、代理包装类或外部容器存储实现，不会改变原有类的字段偏移。
- **但 IFix 可能改变数据存放位置与语义**：热更后的商店控制器可能从原字段改读代理对象/缓存/网络数据结构。`FieldInfo.offset` 保证“偏移是这个类的真实布局偏移”，不保证“这个字段仍然是商店数据语义来源”。所以版本/热更后仍需用画面对照和值域锚点验收语义。

### 5.2 运行时 `FieldInfo.offset` 相比 `dump.cs` 固定偏移的优势

1. **拿到的是布局引擎最终结果**：包含基类字段偏移累积、对齐、显式布局和运行时参数，不需要项目自己实现跨版本的字段布局计算器。
2. **免疫静态元数据混淆层**：本客户端磁盘元数据被打包加密、表体加密和字符串池惰性 XOR 加密；直接依赖离线 `FieldDefinition` 静态偏移不如运行时 `FieldInfo.offset` 直接。
3. **天然适配同一二进制的微小变体**：只要类结构在运行时已完成装载，读到的就是当前进程生效的偏移。
4. **边界（必须写进文档）**：对尚未初始化的类（`+0x136 & 1` 为 0 或 `fields` 为 0）不能强读；跨热更代理类字段时，需要按字段类型/引用类型找到真正承载数据的实例对象，而不是只看某个名字相同的外层管理器。

---

## 6. 已证实 vs 推断 vs 未验证清单

- **已证实（静态指令级）**：
  - `il2cpp_init`（`0x18057B0E0`）→ `Runtime::Init`（`0x1804F3870`）主链；全局 locale 调用非解密钩子。
  - `sub_1804EB920` 被改写跳转到 WuKong 钩子 `0x18B9FFC30`，钩子单次用资源 130（`"CFG"`）XXTEA 结果替换元数据缓冲；`GlobalMetadata` 初始化（`0x180555BB0`）随后用自定义常量 ChaCha20 原地解 `metadata+8` 的 32 字节。
  - 根 domain 槽 `0x18B0C97A0`、assembly 指针向量槽 `0x18B0C8A28/30/38`、`s_GlobalMetadata` 槽 `0x18B0C99E8`、classCache 指针槽 `0x18B0C97E8`。
  - `Assembly/Image/Class/FieldInfo` 上述全部字段偏移、`FieldInfo` 内联 `0x20` 步长、类初始化位 `+0x136 bit0`、静态字段 `static_fields + offset` 寻址。
- **合理推断（需真机一次确认）**：
  - 实例字段 `FieldInfo.offset` 为相对对象基址的最终实例偏移（IL2CPP 标准语义，静态寻址函数仅直接展示了静态路径）。
  - 已进入对局后 `ChessBattle.dll` 的目标商店/玩家控制器类在 classCache 中已非空；若仍为空需走对象引用反查 `klass`。
  - `FieldInfo` 数组中 `parent` 字段可用于过滤本类声明字段（标准 IL2CPP 语义，建议运行时统计验证）。
- **未验证（本次严格未做动态）**：
  - 活进程真实 `GameAssembly.dll` 基址与内存页保护、TenProtect 自校验对驱动只读的响应。
  - ACE 对驱动读取上述全局页与类结构页的观测行为。
  - 具体商店槽、金币、等级字段名与偏移值（属于主线程后续 dump.cs 候选 + 真机单槽三次刷新闭环）。

---

## 7. 本任务证据与脚本产物路径（均在 `D:\jcc\build\review\F_work\`）

- `fastpe.py`：基于 pefile/capstone 的精确导出/CFG 反汇编与向量化 E8/E9 xref 工具（支持尾部冷块跟随）。
- `f_1804f50c0.txt`：元数据文件打开函数完整反汇编（调用 `0x1804EB920`）。
- `targeted_clean.txt`、`wukong_asm.txt`、`crypto_funcs.txt`：WuKong 资源定位（`FindResourceA`/`LoadResource`/`LockResource`）、钩子 `0x18B9FFC30`、XXTEA 核心 `0x18B9F5DE0` 指令记录。
- `prf_full.txt`、`header_decrypt_callgraph.txt`：ChaCha20 变体 PRF（`0x1804EB590`）与流 XOR 器（`0x1804EC0C0`）完整反汇编。
- `runtime_offsets_evidence.txt`、`final_offsets.txt`：本报告全部结构偏移的直接机器码证据汇编清单。
- 中间实验文件 `decoded_res130.bin` 仅完成外层 XXTEA（头部 0x08..0x27 后由主线程用完整后处理管线修复并通过 Il2CppDumper v6.7.46 验证），最终元数据/类型产物以主线程 `data/dumps/derived/jkchess_hd-2022.3.54f1/dumper/` 为准。
