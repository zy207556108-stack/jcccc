# 02 数据管线与解密方案（重评修订版）

> 验证口径：
> - **离线解密与类型导出：已验证**。已从磁盘 `GameAssembly.dll` 提取加密元数据、完成三层解密和标准 v31 头重排，并用原版 Il2CppDumper v6.7.46 生成 `dump.cs`/`script.json`/`il2cpp.h`/`DummyDll`。
> - **运行时外部只读结构偏移：真机 attach 已验证（2026-12-24）**。第 4 节 `Il2CppClass`/`FieldInfo` 偏移与 `magic`/`asmCount` 已在真机大厅 attach 实测，`TAC_BuyHero`/`TAC_HeroEntity`/`HeroShopSlotItemProxy`/`CSoGame`/`CPlayer`/`CPlayerMgr`/`CTAC_HeroPool` 的运行时 `FieldInfo.offset` 与 `dump.cs` 100% 一致；静态 `attrs` 标志位与字符串指针对齐规则已按真机证据修正（见 4.2）；商店槽数值与画面闭环仍待进对局后核验。
> - **对局商店/玩家/金币/牌库运行时绑定：部分已真机验证**。两局真机只读确认 `CSoGame._vecBuyHero` 为商店逻辑主平面、`m_vecPlayer` 为玩家主表（排除 `m_mirroPlayer`）、`m_iTAC_Money(0x480)` 为真实金币密文字段（算法解密），牌库初始张数与等级权重已实测（见 5.1/6.3 与基线 JSON）。尚待画面直读对照金币/5 槽名单（GDI 抓不到底部 HUD 层）及 UI `HeroShopSlotItemProxy` 活实例第二平面交叉。
> - **FBAU 资源包整体解密：未完全打通**。详见第 8 节，当前静态赛季百科与卡池参数已拆分处理。

## 1. 产物、路径与样本身份

客户端安装根（下文 `<ROOT>`）：

```text
D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)
```

| 项 | 正确位置 / 值 |
| --- | --- |
| 主程序 | `<ROOT>\x64\package\jkchess_hd.exe`（452,728 B，壳加载器） |
| 基础壳库 | `<ROOT>\x64\package\jkchess_hdBase.dll`（38,170,512 B，`TPShell64.pdb` TenProtect 壳） |
| IL2CPP 映像 | `<ROOT>\x64\package\GameAssembly.dll`（282,307,120 B，SHA-256 `F770C1A11C21FF212F3867F70CB53A0E5D193C1E4A30AC84B4F3DCC4E69AB60A`） |
| Unity 数据目录 | `<ROOT>\jkchess_hd_Data`（**在安装根目录下，不在 `x64\package` 下**；原文档子路径写法已纠正） |
| 磁盘元数据文件 | `<ROOT>\jkchess_hd_Data\il2cpp_data\Metadata\global-metadata.dat`：8 B，`54 5F 54 20 20 54 5F 54`（`T_T  T_T`），SHA-256 `8FD43F8952BC226B44549145B377D83ACBF2E98D92BF99A325478481CD2E4476` |

产物目录（`data/dumps/` 已被 `.gitignore` 忽略）：

```text
data/dumps/
  raw/<build>/                     # 原始 PE 资源与外层 XXTEA 后中间产物（保持只读、记录哈希）
  derived/<build>/
    global-metadata.dat            # 标准 v31 重排元数据，可直接交原版 Il2CppDumper
    metadata_manifest.json         # 算法链、源哈希、解密结果哈希与计数
    dumper/                        # dump.cs、script.json、il2cpp.h、stringliteral.json、DummyDll/
    offsets/                       # 经运行时 FieldInfo 与画面核验后的 offsets baseline
```

## 2. 磁盘 `T_T  T_T` 的真正含义与运行时加载链（静态已证实）

磁盘 `global-metadata.dat` 不是被截断的普通元数据，而是**被 TenProtect / WuKong 保护链替换后的占位文件**：

1. `sub_1804F50C0`（VA `0x1804F50C0`）拼接 `...\Metadata\global-metadata.dat` 并调用文件映射函数 `sub_1804EB920`。
2. 磁盘 `sub_1804EB920`（VA `0x1804EB920`）入口已被直接改写为 17 字节跳桩：

   ```asm
   0x1804eb920  push rax
   0x1804eb921  movabs rax, 0x18b9ffc30
   0x1804eb92b  xchg qword ptr [rsp], rax
   0x1804eb92f  ret
   ```

   原函数剩余主体从 `0x1804EB931` 继续执行。
3. 跳入的 WuKong 钩子（位于可执行保护节 `.Sgxm0`）逻辑：
   - 先调用原始函数体（`0x18B9FFCB0` → `jmp 0x1804EB931`）并把返回值留在 `rbx` 作兜底。
   - 检查一次性字节 `[GA_base + 0xBA697F8]`（VA `0x18BA697F8`），执行后清零，即**只在第一次映射元数据时替换**。
   - 调用 `0x18B9FB820(ctx, "global-metadata.dat", &size)`：把文件路径做 FNV-1a 高 32 位 + `sum(131*prev+c)` 低 32 位双哈希，映射到资源 ID（其中 `"global-metadata.dat"` 哈希 `0x81C4C24B68A9F0B2` → **资源 ID 130**，资源类型字符串为 `"CFG"`，语言 2052，位于 `.rsrc2` 节，加密资源大小 `0x43A9674` = 70,948,468 B；另两个分支映射资源 120、121）。
   - 调 `0x18B9F5F30` 做外层 XXTEA 解密，结果指针同时写入全局槽 `0x18BA6C2F0` 并作为函数返回值交给 IL2CPP。
4. IL2CPP `GlobalMetadata` 初始化（`sub_180555BB0`）拿到该缓冲区后：
   - 先用 `sub_1804EC0C0` 原地解密文件名字符串（20 B）。
   - 再调用 `sub_1804EC0C0(v4 + 8, v4 + 8, 32, unk_18B07B9F0, unk_18B07B9F0, 0)` **原地解密 `metadata+8..0x27` 的 32 字节头部字段**。
   - 后续类型/字段名通过 `sub_1805553A0` **按需惰性 XOR 解密**；字符串字面量通过 `sub_180555590` 按需解密。

因此原方案“在运行时扫内存找 `AF 1B B1 FA` 再直接喂 Il2CppDumper”有双重错误：
- 元数据来自 `GameAssembly.dll` 内嵌 PE 资源而非磁盘 `.dat`；
- 即使拿到外层 XXTEA 输出，字符串池/字面量仍是加密的，且前 4 组头部字段顺序也不是原版顺序，原版 Il2CppDumper 会读错。离线完整还原比运行时赌瞬时缓冲更干净、更确定。

## 3. 已验证的完整离线解密与标准头重排（核心交付）

仓库工具：

- `tools/decrypt_metadata.py`：主流程与标准 v31 重排（自动用 `tools/xxtea_decrypt.cpp` 编译的 MSVC 小工具加速外层 XXTEA，4 秒级完成；提供 `--python-xxtea` 纯 Python 参考回退）。
- `tools/xxtea_decrypt.cpp`：外层 XXTEA 快速实现，只用标准库，参数为输入路径、输出路径和 16 字节密钥 hex。

运行命令（只读磁盘文件，不加载驱动、不启动游戏）：

```powershell
$ga = 'D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\x64\package\GameAssembly.dll'
python tools/decrypt_metadata.py `
  --game-assembly $ga `
  --out data/dumps/derived/jkchess_hd-2022.3.54f1/global-metadata.dat `
  --manifest data/dumps/derived/jkchess_hd-2022.3.54f1/metadata_manifest.json

# 用原版 Il2CppDumper v6.7.46（支持 metadata v31）解析
# 注意：Il2CppDumper 最后调用 Console.ReadKey()，stdin 重定向时会在所有产物写完后抛 InvalidOperationException；
# 验证产物看 dump.cs / script.json / DummyDll 是否齐全，或在交互式控制台/PTY 下运行。
```

已验证基线结果（本次实测）：

| 产物 / 指标 | 数值 |
| --- | --- |
| 加密资源大小 | 70,948,468 B |
| 外层 XXTEA 解密后 SHA-256 | `00ec8b8deaee6a0a9761def44bd361fb964444d80a9e9e324aa70a076c87a193` |
| 最终标准 `global-metadata.dat` 大小 | 70,948,464 B（`0x43A9670`） |
| 最终标准 `global-metadata.dat` SHA-256 | `e4507dd97f3dce11d8b941f62046ac2b3f380b519cb6ea56af6c0c9b75a14158` |
| 元数据字符串池 | **617,777** 个字符串，逐字符串解密后**恰好走到池末尾**（长度 `18,155,416` B） |
| `stringLiteral` 索引条数 | **77,817** 条（每条 8 B，共 `0x97FC8` B） |
| 字面量数据区大小 | 2,301,816 B（`0x231F78`） |
| 工具端到端耗时（含自动编译检查、提取、解密、重排） | 实测 **4.19 s**，与先前独立修复版 SHA-256 完全一致 |
| Il2CppDumper 输出 | Metadata v31 / IL2CPP v31；找到 `CodeRegistration` 与 `MetadataRegistration`；`dump.cs`（约 114 MB）、`script.json`（约 275 MB）、`il2cpp.h`（约 126 MB）、`stringliteral.json`、107 个 `DummyDll` 全部生成 |

### 3.1 外层 XXTEA（`0x18B9F5F30` → `0x18B9F5DE0` → `0x18B9F5D40`）

- 密钥：`"E8FF"`（hex `45 38 46 46`）+ 12 个零字节，组成 4 个 LE `uint32`：`[0x46463845, 0, 0, 0]`（`.data` 常量 VA `0x18BA43070`）。
- 输入按 4 字节小端打包成 `uint32` 数组 `v[n]`；执行 XXTEA 变体反向轮：初始和 `0xB54CDA56`（长度大时 `0x34/n=0`），每轮 `sum += 0x61C88647`（即减 `0x9E3779B9`），直到 0 为止，本样本恰为 **6 轮**。每个 `v[p]` 减去标准 XXTEA `MX`（`y` 为已更新的高邻元素、`z=v[p-1]`、键索引 `(p&3)^((sum>>2)&3)`）。
- 最后一字 `v[n-1]` 保存真实字节长度，校验范围 `[4n-7, 4n-4]`，截出定长字节流。

### 3.2 自定义头部 32 字节：ChaCha20 变体

- PRF `sub_1804EB590`：标准 ChaCha20 20 轮（quarter round 旋转 16/12/8/7，编译器写成 `ror16/ror20/ror24/ror25`）。
- 状态 16 个字顺序：4 个自定义常量 `[0x8C2790DC, 0xF29F7667, 0x185EAA71, 0x2A9371C7]` + 8 个密钥字（`0x18B07B9F0` 处 32 字节）+ `[counter_lo=0, counter_hi=0, nonce_lo, nonce_hi]`（nonce 为密钥前 8 字节 `a5[0..7]`）。
- 用生成的密钥流前 32 字节 XOR `metadata[8:40]`。解密后 8 个 `uint32` 为：
  - `+0x08`: `stringOffset=0x2CA040`，`+0x0C`: `stringSize=0x1150798`
  - `+0x10`: `eventsOffset=0x141A7D8`，`+0x14`: `eventsSize=0x48C0`
  - `+0x18`: `stringLiteralDataOffset=0x980C8`，`+0x1C`: `stringLiteralSize=0x97FC8`
  - `+0x20`: `stringLiteralDataSize=0x231F78`，`+0x24`: `stringLiteralOffset=0x100`
- 自洽性：前 4 个物理区段紧密相邻，最后 `events` 末尾 `0x141A7D8 + 0x48C0 = 0x141F098` 正好接上未加密的 `propertiesOffset`（`metadata+0x28`），一直到最后第 30 对字段末尾等于文件总字节数 `0x43A9670`。

### 3.3 字符串池和字面量的惰性 XOR

- **标识字符串池**（函数 `0x1805553A0`，每条字符串存于其 `stringIndex` 相对池起点的字节偏移处）：
  - 起始相位：`phase = (((stringOffset + relOffset) * stringSize) mod 2^32) mod 0x11D53 & 0xF`（全部按 32 位无符号运算，先加法、32 位乘法、再取模），密钥表起点 `k0 = phase * 16`。
  - 从 `k0` 起逐字节加一并按 256 回绕，读取 `.data` 的 256 字节表 `0x18B07BA20` 与密文 XOR，直到解出 `0x00` 终止字节为止（终止字节也写入并计入池长度）。
- **字符串字面量**（函数 `0x180555590`）：第 `i` 条索引记录为 `(length, dataIndex)`，数据地址为 `stringLiteralDataOffset + dataIndex`：
  - 起始相位：`k0 = 16 * (( (i & 0xFF) + ((length & 0xFF) * (dataIndex & 0xFF)) ) & 0xF)`。
  - 用 `.data` 表 `0x18B07BB20` 以 `(k0 + j) & 0xFF` 逐字节 XOR 共 `length` 字节。
- **标准 v31 重排原理**：所有结构内部通过 `string` 池内相对字节偏移或 `stringLiteral` 数组下标引用字符串，不引用文件绝对偏移；因此把 4 个解密区段按原版顺序 `[stringLiteral表, stringLiteralData, string池, events]` 排列、保持尾部 27 对未加密区段相对布局不变并改写头字段 offset/size，即可得到原版 Il2CppDumper 直接接受的文件，无需修改任何业务结构体内容。

## 4. 运行时外部只读类型与字段链（优先于运行时全局字符串池）

生产运行时**不应**直接在 `s_GlobalMetadata` 字符串池里按偏移裸读字符串：该池在游戏内按需惰性 XOR 解密，未被游戏访问过的条目仍是密文。正确做法是走 `Il2CppClass.name` 与 `FieldInfo.name`（类装载时已解码的 `const char*` 指针）。

以下偏移由本构建导出函数/访问器机器码直接证实（ImageBase `0x180000000`；运行时用 `GA_base + RVA`）：

### 4.1 全局锚点

| 锚点 | RVA | 说明 |
| --- | --- | --- |
| `s_GlobalMetadata` 指针槽 | `0xB0C99E8` | 元数据缓冲区基址（可用于离线指纹对比，不用于裸读未解密字符串） |
| `s_GlobalMetadataHeader` 指针槽 | `0xB0C9A48` | 与上者相同缓冲区 |
| 根 domain 指针槽 | `0xB0C97A0` | `il2cpp_domain_get`（导出 `0x18057ACF0` → `jmp 0x180553BD0`）读取的全局槽 |
| 全局 `Il2CppAssembly*` 向量对象 | `0xB0C8A28` | 标准 24 B `std::vector`：`begin=[+0]`、`end=[+8]`、`cap=[+16]`；`count=(end-begin)/8`（`il2cpp_domain_get_assemblies` 机器码直接证实） |
| 按 typeIndex 索引的 `Il2CppClass*` 缓存数组指针槽 | `0xB0C97E8` | 先读 `classCacheArray=*(GA_base+0xB0C97E8)`，槽为 `0` 表示该类尚未装载，外部只读跳过、不触发装载器 |

### 4.2 运行时结构偏移（本构建实测指令，不套用通用网络版本）

- `Il2CppAssembly`：`image` 在 `+0x00`；短名 `const char*`（不带 `.dll`）在 `+0x18`。
- `Il2CppImage`：`name`（如 `"ChessBattle.dll"`）在 `+0x00`；`typeCount` (`uint32_t`) 在 `+0x18`；元数据类型信息指针在 `+0x28`（该指针指向结构的首个 `uint32_t` 为 `typeStart`，第 `i` 个类 `typeIndex = typeStart + i`）。
- `Il2CppClass`（x64）：
  - `image` `+0x00`；`name` (`const char*`) `+0x10`；`namespaze` (`const char*`) `+0x18`；`parent` `+0x58`。
  - `fields`：**内联 `FieldInfo` 数组基址**在 `+0x80`（不是指针数组！），元素步长 **`0x20`**；`field_count` 为 `uint16_t` 在 `+0x124`。
  - `static_fields` (`uint8_t*`) 在 `+0xB8`；`instance_size` (`int32`) `+0xF8`；`flags` `+0x118`；`typeToken` `+0x11C`。
  - **字段初始化门控**：`byte [klass+0x136] & 1` 必须为真（`class_ensure_fields` 检查位）；未置位说明字段未就绪，外部只读跳过/稍后重读，不主动触发游戏初始化。
- 内联 `FieldInfo`（元素大小 `0x20`）：`name` (`const char*`) `+0x00`；`type` (`const Il2CppType*`) `+0x08`；`parent` (`Il2CppClass*`) `+0x10`；`offset` (`int32_t`) `+0x18`。
- 字段地址计算（已核对 `0x1804F6251..0x1804F62B1`）：
  - 静态字段地址 = `static_fields_of_declaring_class + (int64_t)field.offset`（对类自身声明的字段即 `*(uint64_t*)(klass+0xB8)`；若字段继承自父类/泛型基类如 `ReleaseSingleton<T>.ms_instance`，必须取**声明类**（`FieldInfo.parent`）的 `static_fields` 加 `field.offset`，不能取派生类的 `static_fields`）。**`offset < 0`（含 `offset == -1`）为未就绪/慢路径标记，必须判无效**；`type` 在 `type+8` 按 4 字节读出 `attrs` 与 `typeEnum`（`typePtr` 本身不要求 `char*` 之外的强对齐）。
  - **`isStatic` 真机纠正（2026-12-24 在线实测）**：`type+8` 处低 16 位（`uint16`）是 `FieldAttributes`：`Static=0x10`、`Literal(const)=0x40`、`InitOnly(readonly)=0x20`，判定静态字段用 `attrs16 & 0x50`（原写的 `byte [type+8] & 0x40` 只是 `const` Literal 标志，会漏普通静态字段；且原宿主用 2 字节 scatter 读 `type+8` 实测全得 0，需按整字/4 字节读）。实测值：`0x11`=Static|Private、`0x16`=Static|Public、`0x8056`=Literal|Static|Public、`0x21`=InitOnly|Private（非静态）。`Il2CppTypeEnum` 在 `byte [type+0xA]`（`0x08`=I4、`0x02`=bool、`0x15`=GenericInst）。
  - **指针对齐与地址上限实测纠正**：`FieldInfo.name`/`klass->name`/`image->name` 是字节对齐 `const char*`（常 `%4=1/2/3`），指针有效性检查**不能要求 4 字节对齐**（否则大量退回默认地址变成 `field_N`/`"M"`）；本进程 `GameAssembly.dll` 及 `Il2CppType*` 位于 `0x7FF9...` 段，用户态地址上界应取 `0x800000000000`（含 `0x7FFFFFFFFFFF`），不能写成 `0x7FF000000000`（会误杀 DLL 内 `Il2CppType*`）。已验证完整遍历实现见 `tools/dump_live_snapshot.py`。
  - 实例字段地址 = `objectBase + field.offset`（IL2CPP 对象头 `klass` 在 `+0x00`，字段偏移已含对象头）。运行时用 `FieldInfo.parent` 与 `klass->instance_size` 校验边界，并确认继承字段归属。

### 4.3 运行时按名找类并缓存偏移的端到端链

1. 校验模块身份与进程身份：模块 `SizeOfImage=0x11030000`、PE 特征字节、PID 创建时间、CR3、模块基址。读取 `s_GlobalMetadata` 首 dword `0xFAB11BAF`（两指针非空对齐）。
2. 读取 assembly 向量 `[begin,end)`，检查对齐、`0 <= count <= 1024` 并复读首尾；遍历 `assembly → image = [assembly]` → 读 ASCII C 字符串 `image->name`（≤260 字节可打印字符）定位 `"ChessBattle.dll"` / `"ChessBattleData.dll"`（静态离线产物中 `ChessBattle.dll` 在 107 个 image 中编号约 96，运行期以实际枚举为准）。
3. 读 `typeCount` 与 `typeStart`，通过 `classCacheArray[typeStart+i]` 获取非空 `klass`；检查 `[klass+0x136]&1` 后读 `name`、`namespaze` 匹配候选类，必要时沿 `parent` 链检查。
4. 枚举内联 `FieldInfo` 数组：记录字段名 → `offset`、静态/实例属性与 `parent`。**`FieldInfo.offset` 是 IL2CPP 布局引擎算出的当前进程真实偏移**，包含基类对齐和继承累计，优于盲信 `dump.cs` 静态数字。
5. 用两批复读确认 `classCache`、`fieldsArray`、`static_fields` 指针未变后写入本地 baseline 缓存；跨局/重连后重新验证类指针与字段签名。

### 4.4 IFix 与 TenProtect 方法保护的影响

- `dump.cs` 中大量业务类带 `<>iFixBaseProxy_*` 方法和 `_IFix` 字段，部分函数在 `.tvm0` 保护节内；**IFix 替换方法体/解释桥，不重排既有 AOT 类的实例字段偏移**。
- 因此生产路线只读字段，不使用 `script.json` 方法 RVA，也不远程调用 `il2cpp_runtime_invoke` 或任何 `il2cpp_*` 导出（导出入口多是指向 `[rcx]` 或短跳桩的机器码，共享地址主要是链接器 ICF 合并）。
- 注意语义边界：IFix 可以把方法逻辑改去读写代理对象/外部字典/新容器（`__Generated` 程序集已存在）。所以“字段偏移真实”不等于“字段语义未变”，仍需画面与多字段联合锚点核验。

## 5. 字段值解密与数值编码（元数据之外的解密层）

即使字段偏移正确，字段值也可能不是裸 `int`：

1. **普通明文字段**：最常见，先做候选。
2. **数值包装/掩码结构体**：字段存的是 XOR/移位后的密文或 key+value 对；离线逆编译其 getter/setter 的纯计算部分，在外部对已读字节重放同样数学变换，不远程调用游戏函数。
3. ** getter 内瞬时解密 / 临时栈缓冲**：持久内存里找不到稳定明文时，纯外部路径退到已解码的 UI `Text` 字符串（`Il2CppString`）或屏幕视觉识别（CV/OCR），不在生产用 EPT 抓瞬时缓冲。
4. **配置/资源文件与字段流密码（`LQTCryptoUtil`）**：子任务在 `UnityPlayer.dll` 定位并仿真验证了 `UnityEngine.LQTCryptoUtil` 的原生实现——属于 **HC-256 系流密码**（128-bit Key/IV 展开、双 512 字表、16 字计数状态，加解密共用同一 XOR 函数）：
   - `Internal_Create` VA `0x1802E4BE0`，`Encrypt_Internal` 与 `Decrypt_Internal` 均注册到 `0x1802E4DE0`（对称流 XOR 直接证据）。
   - 密钥扩展 `0x181554280`、表步进 `0x181554840`、生成 16 字流块 `0x1815536A0`、输入输出 XOR `0x1815545B0`（参数 `ctx, in, len, out, out_cap`）。E 任务已用 Unicorn 映射原生代码完成往返加解密验证（脚本 `build/review/E_work/hc_emu.py`）。
   - 默认主 Key/IV（`Internal_Create` 栈常量）：
     - Key hex：`c8c2725d212717b181260fb1bf53ab0a`
     - IV hex：`63a3f8e1cb33b8e92d5aca8532cba76b`
   - 另有字段级解密代码先调用 `0x18073A480(全局对象, 路径/标识字符串, KeyBuf, IVBuf, 2)` 按上下文派生 Key/IV，再与上下文 `+0x4A8` 表混合后解密，且部分整数字段做 `bswap`。遇到配置数组/结构体字段读出来是噪声时，沿这条“按资源名/字段名派生密钥”路线复现，而不是对所有字节做固定 XOR。

### 5.1 已真机验证的整数包装加密与外部算法解密（金币/等级/经验/血量）

以下 4 个 `CPlayer` 持久字段在内存中存的是线性包装密文，getter 在调用时解密到寄存器返回（无持久稳定明文可裸读）：

| 业务字段 | `FieldInfo` 偏移 | 类型属性 | 明文同步镜像字段（setter 同步写入明文） |
| --- | --- | --- | --- |
| 真实金币 `m_iTAC_Money` | `0x480` | 加密 `int` | `m_iFakeMoney` `0x39C`（解密值与镜像 8/8 相等） |
| 等级 `iTAC_Level` | `0x2E0` | 加密 `int` | `m_iFakeLevel` `0x390`（注意：本模式镜像值不总等于等级，不作主判据） |
| 经验 `iTAC_Exp` | `0x2EC` | 加密 `int` | `m_iFakeExp` `0x398`（实测 8/8 与解密经验相等） |
| 血量 `m_iPlayerLife` | `0x374` | 加密 `int` | `m_iFakeLife` `0x38C`（实测 8/8 与解密血量相等；`0x370` 为初始生命 100，`0x37C` 为 `m_deductedLife` 已扣血） |

- **干扰字段**：`refreshMoney`（`0x220`）读值恒为刷新相关小整数（实测为 2），不是金币。
- **算法与密钥位置**（来自 `get_Money/get_Level/get_Exp/get_iPlayerLife` 及 `set_*` 活代码反汇编，只读分析，不调用游戏函数）：
  - 解密函数 `GA_base + RVA 0x2425C70`，加密函数 `GA_base + RVA 0x2425ED0`。
  - 加密公式（32 位回绕）：`enc = (((plain + 1) * M) & 0xFFFFFFFF) ^ X`。
  - 解密公式（C `idiv` 有符号向零截断除法）：`plain = trunc_div((enc ^ X) as i32, M as i32) - 1`。
  - 密钥链：`slotVa = GA_base + (0x2425CB4 + 0x88F48F4)`（即 `GA_base + 0xAD1A5A8`，由解密函数 `mov rax,[rip+disp]` 指令计算，勿手加十六进制）→ `klass = *(u64*)slotVa` → `sf = *(u64*)(klass+0xB8)` → `keyObj = *(u64*)sf` → `M = u32(keyObj+0x18)`、`X = u32(keyObj+0x1C)`。
  - **`M`/`X` 每局变化**（实测第 1 局 `M=11, X=0x5878C2DB`，第 2 局 `M=37, X=0x1B02EC10`），必须每次/每局重读，禁止硬编码。
  - **纯外部算法重放**：只读密文与 `M/X`，在外部工具本地 Python/C++ 计算，不在游戏进程内执行解密代码、不 hook getter、不写内存。
- **验收门（fail-closed）**：要求本快照所有解密字段满足 `(enc ^ X) % M == 0`（整除余数为 0），且金币解密值等于镜像 `m_iFakeMoney`（`0x39C`）；任一不满足即整轮判无效不发布。两局 8 名玩家共 32 项/轮全部通过。
- **画面实证**：第 1 局解密本地等级 `8` 与桌面截图小小英雄角标 `8` 一致；第 2 局解密本地等级 `4` 与截图角标 `4` 一致（`kolyy` 角标位于 3D 场景层，可被截图抓到）。

## 6. 静态候选模型与多平面数据源选择（来自已生成 `dump.cs`）

当前客户端存在多套表达同一对局的模型：**协议/Jce 模型**、**对局逻辑容器**、**玩家逻辑对象（`Z_PVE.CPlayer`）**和 **UI 视图代理**。生产必须给每个字段指定单一主源，并用第二平面做校验，严禁把 UI 代理的商店槽与逻辑容器的金币不加校验地拼在一帧。

### 6.1 商店槽与协议结构

- `ZGameClient.TAC_BuyHero`（`JceStruct`）：
  - `stHeroEntity` (`TAC_HeroEntity*`) `+0x10`；`iCostMoney` `+0x18`；`iPos` `+0x1C`；`iLeftCount` `+0x20`；`iSrcPos` `+0x24`。
  - `iLeftCount` **已通过同窗口对照**：第 2 局备战/稳定快照中 5 个槽的 `iLeftCount` 与共享牌库 `CTAC_HeroKuNode.m_iCount` **5/5 完全相等**（例：26/24/23/16/15 对 26/24/23/16/15；初始 1 费 30、2 费 25、3 费 18，差值即已被池外拿走的张数）。
  - 注意同一英雄在商店出现两槽时（如双佛耶戈、双妮蔻）两槽 `iLeftCount` 相同，都是刷新时点的池快照值，**卡池估算不能把每槽 `iLeftCount` 简单当独立计数重复扣减**；买牌瞬间扣除与回流仍以公共牌库主源 `m_iCount` 或明确规则建模（买后即时联动留待下一轮单步验证）。
- `ZGameClient.TAC_TCmdS2CNotifyRefreshBuyHeroList`：
  - `i8ChairID` `+0x14`；`vecBuyHero` (`List<TAC_BuyHero>`) `+0x18`；`iMoney` `+0x20`；`iBuyHeroSkillID` `+0x30`；`iBuyHeavenSelectBuffID` `+0x34`。
  - 它是协议刷新通知结构，适合理解字段语义，但不应默认就是当前屏幕正在显示的商店对象（消息处理后可能被消费、替换或缓存）。
- UI 视图候选：`Assets.Scripts.ZGame_Chess.Stage_ChessBattle.BuyHero.HeroShopSlotItemProxy`：
  - `_slotIndex` `+0x78`；`_isReady` `+0x7C`；`_buyHeroData` (`TAC_BuyHero*`) `+0x80`；`_buySkillID` `+0x88`；`_lock` `+0x8C`。
  - 这是与实际画面槽位最接近的对象（槽下标、锁定、展示的 `TAC_BuyHero` 引用）；UI 组件 `HeroShopSlotItem` 还持有 `HeroRoot_pc`（0x78）及图片/费用框控件引用。上述 5 个 `FieldInfo` 运行时偏移已在真机与 `dump.cs` 核对一致；但活 `HeroShopSlotItemProxy` 实例尚未在局部窗口抓到（本环境 GDI/`PrintWindow` 也抓不到底部 HUD 层），当前商店主平面采用逻辑层 `CSoGame._vecBuyHero`（实测 `size=5`、`iPos=0..4`、按费用升序，价格与等级权重分布一致），UI 代理实例定位留作后续第二平面补强。

### 6.2 对局级聚合根 `CSoGame`（同名类含嵌套类，取字段数 112 的主类）

| 字段 | 偏移 | 类型 / 用途候选 |
| --- | --- | --- |
| `UserInfoDic` | `0x40` | `LinkedHashMap<int, TABLE_USER_INFO>`（玩家静态/公共信息） |
| `_vecBuyHero` | `0x78` | `List<TAC_BuyHero>`（商店/购买项列表，归属需对照） |
| `_vecWaitHero` | `0x80` | `List<TAC_WaitHero>`（备战席/等待英雄） |
| `_vecBattleGroundHero` | `0x88` | `List<TAC_BattleGroundHero>`（场上棋子） |
| `_setID` / `setCfgID` | `0x98` / `0x9C` | 赛季/玩法集合 ID 与配置 ID |
| `m_CurrTurnState` | `0xB0` | `ChessTurnStateEnum`（回合阶段枚举，配合状态时间表） |
| `m_listSharedSelectItem` / `m_CurrTurnSelectState` | `0xE8` / `0xF0` | 共享选秀（carousel）物品列表与阶段状态 |
| `_roomId` / `_battleId` / `_sceneId` / `_mySeatId` / `_playMode` | `0xF8` / `0x100` / `0x108` / `0x10C` / `0x114` | 房间 ID、对局 ID、场景 ID、本地座位号、模式枚举（天然适合构造 `matchEpoch` 与 `modeRuleset`） |
| `PlayerMgr` | `0x160` | `CPlayerMgr`（全部玩家管理器） |
| `chessBattleCore` / `customizedRefreshHeroMgr` | `0x170` / `0x178` | 战斗核心与特殊刷新商店控制器（如特殊商店模式适配入口） |

`CPlayerMgr`（`Z_PVE.CPlayerMgr`）：`_playerPool` `0x10`、`m_vecPlayer`（`LinkedHashMap<int, CPlayer>`）`0x20`、`m_obPlayer` `0x28`、**`m_mirroPlayer`（镜像玩家）`0x30`**、`m_judgePlayer` `0x38`、`_listOutPlayer` `0x50`。
- **镜像玩家（mirror player）是重大去重风险**：真机两局实测 `m_mirroPlayer.internalCount` 有时为 `0`，有时出现镜像时变为 `1`（非恒 0）。因此必须只用 `m_vecPlayer` 做真玩家集合，绝不能用 `m_mirroPlayer`。
- **运行时 `LinkedHashMap<int, CPlayer>` 实测布局与遍历**：`entries` 数组对象指针在 `map+0x10`、`internalCount`（int32）在 `+0x40`、`headIndex` 在 `+0x50`（`tailIndex` 在 `+0x54`）；`entries` 数组元素区在 `arr+0x20`，`Entry` 步长 `0x20`：`+0x00` key（int，实测 `0..7` 与 `i8ChairId` 逐一相等）、`+0x08` last/prev（int）、`+0x0C` next（int，尾节点 `-1`）、`+0x10` value（`CPlayer*` 8 字节指针）。从 `headIndex` 沿 `next` 链表走 `internalCount` 步即可跳过空闲槽。
- **主玩家定位已验证**：`CSoGame._mySeatId`（`0x10C`）对应 `m_vecPlayer` 中 `key`（或 `CPlayer.i8ChairId`）相等的 `CPlayer`。两局实测 `_mySeatId` 分别为 `2` 和 `6`（每局不同，不能写死）。

### 6.3 玩家级逻辑对象 `Z_PVE.CPlayer` 与牌库对象 `CTAC_HeroPool`

- `CPlayer`（主类字段数 203）：
  - `CSoGame` 引用 `0x30`；`_heroPool` (`CTAC_HeroPool*`) `0x38`；`StoreController` `0x50`。
  - `WaitHeroCtl_Ref` `0x180`；`i8ChairId` (`short`) `0x248`；`i16PlayerId` (`short`) `0x268`。
  - `iTAC_Level` `0x2E0`；`iTAC_Exp` `0x2EC`；`RefreshBuyHerovecTACHero`（`FixedDataList<CTAC_Hero>`）`0x3D0`；`m_stPBattleGround` `0x448`；`m_stTACBuyHero` (`CTAC_HeroMgr*`) `0x450`；`m_stTACWaitHero` `0x458`。
  - **真实金币字段已验证**：`m_iTAC_Money`（`0x480`，线性包装加密，见 5.1 节公式）为权威逻辑字段；`m_iFakeMoney`（`0x39C`）为 setter 同步写的明文镜像；`refreshMoney`（`0x220`）为干扰项（值常为 2）。血量权威字段为 `m_iPlayerLife`（`0x374` 加密）。
  - **商店主平面实测**：`CSoGame` 在运行时的实例类为子类 `SegmentCSogame`（基类 `CSoGame` 字段偏移完全适用，不能只用 `klass==CSoGame klass` 精确相等去筛对象实例，应沿 `parent` 链判子类）。`CSoGame._vecBuyHero`（`0x78`）是 `List<TAC_BuyHero>`：在 `turnState=3`（`TURN_START` 备战环节）必为 5 槽；`turnState=5`（抵达环节）保持同一 5 槽；`turnState=6`（战斗环节）有时保留上次结果（`size=5`）有时清空（`size=0`）。元素 `iPos=0..4`（多按费用升序排列，`srcPos` 为原抽取槽下标的 `0..4` 排列），`_iHeroConfID` 直接等于本地 `chess.js` 的 key（实测 `chess.js` S20 `19.19.3` 与屏幕羁绊吻合，`price` 与 `iCostMoney` 全部一致；费用不能靠 ID 位猜，例如 `13567` 悠米为 4 费）。
- `Z_PVE.CTAC_HeroPool`（**已验证直接提供共享牌库与等级概率真值**）：
  - `m_stHeroKuGroup` `+0x18`（`CTAC_HeroKuGroup`，其 `m_mapQualityHeroKu` 在 `+0x18` 为 `LinkedHashMap<品质1..5, LinkedHashMap<confID, CTAC_HeroKuNode>>`）；`m_mapLevelWeigth` `+0x20`（`LinkedHashMap<等级, LinkedHashMap<费用,权重>>`）、`m_heroPool` (`List<uint>`) `+0x30`、`IsCustomPool` `+0x38`、`_player` `+0x50`。
  - `CTAC_HeroKuNode`（`FieldInfo` 已验证）：`m_iHeroConfID=0x10`、`m_iHeroQuality=0x14`、`m_iWeight=0x18`（实测基础值 100）、`m_iCount=0x1C`（当前剩余张数）、`m_iInitCount=0x20`（初始张数）。内层 `LinkedHashMap<int,int>` 的 `Entry` 步长为 **`0x18`**（`next` 在 `+0x0C`、`key` 在 `+0x10`、权重 `value` 在 `+0x14`）。
  - **已实测规则真值（本 S20/模式）**：每个费用档位所有节点的 `m_iInitCount` 唯一固定为 **1费30、2费25、3费18、4费10、5费9**；`m_mapLevelWeigth` 覆盖等级 `1..10`，各档权重行合计均严格等于 `100`（完整表与全部偏移存档见 `data/dumps/baseline/jkchess_hd-2022.3.54f1/live_offsets_verified.json`）。8 名玩家共享同一个 `_heroPool` 池实例。

### 6.4 根对象定位与容器解析规则

- 优先根来源：从已定位的 `CSoGame` 类找 `static_fields`（静态实例或管理器指针），或在 `Il2CppClass` 层面查找引用 `CSoGame`/`CPlayerMgr` 的控制器静态字段；备选由已知 `UnityEngine.Object` / UI 面板单例沿托管字段引用反查（每个 hop 校验 `[ptr]` 的 `klass` 名称与 `instance_size`）。不建议一上来在 282MB 模块或全堆扫指针特征。
- 自定义容器不能当 `List<T>` 直接套偏移：
  - `List<T>`（现有 `Mem`）：托管 `items` 指针、`size`，先核对 `items->max_length >= size` 和元素类型/步长。
  - `FixedDataList<T>`：固定容量结构，单独逆向其长度、容量和元素数组字段偏移，不套 `0x10/0x18`。
  - `LinkedHashMap<K,V>` / `TKDictionary<K,V>`：先恢复桶/链表节点布局（参考 `MetadataClass` 或 AOT 枚举器代码），加节点数上限、环检测和 `FieldInfo.type` 泛型参数验证；带 key 遍历才能去重。
- `Mem` 工程约束：关键字段一律用返回错误的 `Result<T>`/`bool read`，禁止 `readOr(addr, 0)` 把读失败伪装成 `gold=0` 或空槽；指针必须做 x64 canonical 范围、对齐和模块/堆地址类型校验。

## 7. 静态配置与赛季表：已可用部分与缺口

- **本地与官方 CDN 已验证可用**：安装根 `jkchess_hd_Data\Cache\jcc-store-*.json` 缓存了 S20 `19.19.3` 的 `chess.js`、`trait.js`（108 个羁绊档位，含 `numList`）、`equip.js`（172 件装备，含 `synthesis1/synthesis2` 合成对和纹章 `fetterID`）、`hex.js`（364 个强化符文）、推荐阵容列表；从 `version-config` 得到的 CDN URL `.../19/19.19.3-S20/config.js` 等公开静态文件实测 HTTP 200（`config.js` 内是 `race/job/hero/trait/equip/hex/tinyhero` 等百科字典）。
- **图鉴 ID 与卡池实体 ID 必须分层**：`chess.js` 475 个键全部是 5 位数字且首位为 `1..4`（如伊莉丝 `11550/21550/31550/41550`），对应 118 组 4 条记录 + 1 组 3 条记录，名称共 96 个唯一值（排除非普通价格或 `heroType!=0` 后为 94 个）；含同名变体和 `price=0` 的特殊单位，且 `buyPrice` 全为字符串 `"0"`。所有 475 条绝不能直接写成 475 个独立卡池英雄；`1xxxx` 为常规 1 星图鉴基准、`2/3/4xxxx` 对应更高星级行的规律需用运行时 `TAC_HeroEntity`/`UnitData.heroId` 实测确认后再编码进 `IdCatalog`。
- **仍缺权威来源的数值**：共享卡池每种英雄初始张数、各等级费用概率总和与特殊规则、4 星池消耗与合成数量、淘汰玩家卡牌回流规则、商店未买牌在刷新时是否退回池。优先候选：运行时 `CTAC_HeroPool.m_mapLevelWeigth`/`m_stHeroKuGroup`、游戏内配置类对象（如 `TACG_Hero_Client`/`CSoConfig` 解包后的配置表）或受控离线配置解包；在核验前 `odds` 标为 `Unknown` 而不是套样例表。

## 8. 资源容器（`FBAU` / `.cos`）路线评估与降级策略

子任务 E 对 823 个文件的精确核查（详见 `docs/reviews/2026-12-24/E-fbau-decryption.md`）：

- 820 个文件是 `FBAU\x00` 头（803 个 `.cos`、19 个 `.def`），头部不是单一连续流密码（字节 `69..79` 在组内为连续 11 个明文字节 `00`）；`bytes[5:21]` 为分组标识（全样本约 133 组），组内字段有不同固定/变化区间；`134..165` 与 `194..225` 在最大两组中可解出位置相关 XOR 后的 32 位小写 hex 字符串（同组内两段相等，但不是文件 MD5）。普通 PE 明文化代码里搜不到 `FBAU` 整数常量，解析逻辑很可能在 TenProtect 运行时解壳代码或热更代码中。
- **短期不建议把 FBAU 整体解密当成主阻塞点**：静态百科/羁绊/装备/强化符文已由缓存与 CDN JSON 覆盖；运行时静态配置和概率可直接读已解密对象图。
- **若后续仍要解 `.cos` 配置包**，优先顺序：
  1. 用已解开的 2 个非 FBAU `.def`（16/12 字节头 + gzip，解压后 `+0x10` 处是 LMDB 魔数 `0xBEEFC0DE`）恢复 `assetdatabase` 48 字节句柄页映射，建立“逻辑路径 ↔ 32hex 哈希文件名 ↔ 大小”映射（注意：这些键不是 LMDB named DBI，直接 `mdb_dbi_open` 传它们会崩）。
  2. 利用 `local_v2.filelist`（头 42 B，823 条 × 40 B 记录，其中 `r[0:16]` 就是本地文件名 16 字节哈希）和 `<ROOT>\x64\package\yxzg\net\...` 中的**游戏自身结构化明文日志**（不是抓包，含 `TKFrame.COSResource` 包名、`config/...cos` 和装备名+数字 ID 对照）扩充映射与已知大小样本。
  3. 对字段加密模型复现 `0x18073A480` 的 Key/IV 派生并用 E 已验证的 Unicorn `LQTCrypto` 仿真测试已知明文字段（如 `134..165` 已解出的 hex 字符串），每个字段独立重置流密钥。
  4. 仍不命中则在独立研究构建中对已定位的配置加载完成返回点做短时受控观测，导出 1 个配置 `.cos` 的内存明文反推离线参数；生产不携带该观测代码。

## 9. `offsets.json` 与基线治理升级

`offsets.json` 升级为 schema 2，区分“类字段布局偏移”“运行时对象链”“根实例定位方式”与“值解码器”：

- `build`：进程/`GameAssembly.dll`/`UnityPlayer.dll` SHA-256、固定元数据 SHA-256（`e4507d...`）、元数据版本（31）、IFix/热更指纹、模式/赛季规则集版本。
- `runtimeStructs`：本节第 4 节经指令核实的引擎结构偏移（`klass`、`FieldInfo` 步长与字段、`image` 等）及模块相对 RVA 锚点。
- `fields`：每个业务字段存 `declaringType`、字段名、候选静态 offset、**运行时从 `FieldInfo` 校验的来源标识**、类型/步长、`valueCodec`（`plain`、包装 XOR/移位参数或外部解码器标识）和值域锚点。
- `roots`：根发现策略（静态类字段 + 类型名锚点 + 引用链），禁止只存裸堆地址或纯 ASLR VA。
- `evidence`：每条字段映射附带验证日期、验证场景、3 次商店刷新/画面截图哈希或回放序列编号、验证状态（`static-only` / `runtime-matched`）。

版本更新流程：旧 baseline 归档 → 用 `tools/decrypt_metadata.py --force-build` 对新 `GameAssembly.dll` 试跑并严格检查头不变量 → 新元数据跑 Il2CppDumper 产出类型/字段 diff → 运行时 `FieldInfo` 偏移与类指针 diff → 单槽三次刷新 → 全量只读 → 建议层抽检；任何一步失败保持 fail-closed。
