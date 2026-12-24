# 06 架构决策记录

状态说明：

- `Accepted`：当前正式设计遵循的实现约束。
- `Proposed`：方向已定，尚待代码、离线夹具或真机对照验证。
- `Superseded`：原方案已被后续决策替代，保留编号供旧日志检索。

本次重评的关键变化：把“目标游戏进程外部只读”与“整台机器零驻留、零内核副作用”分开；把元数据解密/运行时类图恢复、驱动加载链准入、多源证据与新鲜度、建议层先行写成硬架构约束。

## ADR-001 目标游戏进程采用外部只读边界

- 状态：`Accepted`（范围收窄后重述）
- 决策：正式版对 `jkchess_hd.exe` 不写内存、不注入 DLL、不 APC/线程劫持、不创建远程线程、不调用游戏函数、不修改游戏代码页和渲染交换链。
- 澄清：该约束只描述**目标游戏进程地址空间**，不代表驱动加载、内核通信、hypervisor、DWM 绘制或输入通道对系统无副作用。系统级副作用必须单独按 ADR-012、ADR-006 验收。

## ADR-002 先验证解密/数据链与驱动准入，再扩展功能

- 状态：`Accepted`（修订原“数据线先行”的范围）
- 决策：静态配置导入与确定性代码缺陷修复可离线并行；真机侧必须先通过驱动加载链风险门（G1）和最小数据链门（单槽商店/单单位英雄 ID），之后才投入完整 `GameState`、overlay 和自动化。
- 门槛：不用全模块 AOB 扫描或“长期运行没弹窗”替代准入验证。

## ADR-003 使用版本化偏移与运行时锚点，不在生产中远程调用 IL2CPP API

- 状态：`Proposed`（C++ `Il2CppRuntime` 已实现并通过 185 项离线夹具断言：classCache 一次性缓存零重复 IO、闭合泛型按实例 `klass` 读 `FieldInfo`、继承静态字段用声明类 `static_fields`；真机新进程 `GameReader` 联调进行中）
- 决策：离线恢复类型与字段布局，运行时只读全局指针、静态字段和对象字段；`il2cpp_domain_get`、`il2cpp_class_*` 等导出只作为**外部读取其底层数据结构时的线索和布局参照**，不作为要远程执行的函数。
- 版本绑定：`GameAssembly.dll` SHA-256、运行时解密后元数据 SHA-256（若可完整 dump）、元数据版本、IFix/热更状态指纹共同构成 layout baseline。任一硬锚点失败即 fail-closed。

## ADR-004 仅凭磁盘 GameAssembly.dll 静态 xref 定位明文元数据

- 状态：`Superseded`（由 ADR-011 替代）
- 原假设：直接从磁盘 `GameAssembly.dll` 的 `global-metadata` 路径 xref 找到固定解密后缓冲区。
- 废弃原因：实测主 EXE 是只导入 `jkchess_hdBase.dll` 的壳加载器；`jkchess_hdBase.dll` 含 TenProtect `TPShell64.pdb` 与 `.tvm0`；`GameAssembly.dll` 含 `.Sgxm0`、`.Sgxm1`、`.rsrc2`、`.tvm0` 等保护节区，磁盘静态代码与运行时映像可能不同。单纯静态 xref 不足以作为唯一首选路线。

## ADR-005 输入统一抽象，但不预设“内核输入等于无特征”

- 状态：`Proposed`（修订）
- 决策：定义窄接口 `InputBackend`（相对移动、绝对移动、按下、抬起、拖拽、键盘热键/单击）和串行动作队列；动作携带本地快照序号、商店指纹、目标槽 token、坐标空间版本和超时时间。
- 约束：SDK `CvmInputMouseMoveSmooth` 等高层函数在库内包含 `GetCursorPos`、计时和多次调用的用户态插值，正式版优先自己实现可回放、可中断的分段轨迹，不把每次插值都当成不可见特性。
- 自输入归因约束：SDK 注入事件不带 `LLMHF_INJECTED` 且进入同一 OS 输入流，不能直接把钩子收到的事件当“真人接管”。工具必须跟踪自己发出的 down/up 序列与时间窗并结合 Raw Input 设备来源/显式接管热键区分，避免第一次自动点击就把自己急停。
- 坐标已核实细节：`CvmInputMouseMoveAbs` 入参按虚拟桌面像素归一化为 0..65535，且写出的 `Flags=3` 未带 `VIRTUALDESK(0x4000)`，多显示器行为未实测前只支持已验收的固定主屏模式；工具必须嵌入 `PerMonitorV2` 清单。
- 待验证：设备栈来源、绝对坐标映射、raw input 一致性、真实 HID 状态、焦点与遮挡、行为统计特征。

## ADR-006 Overlay 不挂钩游戏渲染，但不把 SDK DWM 绘制当成“无 hook”

- 状态：`Proposed`（修订）
- 已核实事实：SDK `cvm_draw.h` 与静态库符号显示 `CvmDrawInit` 会操作 `dwm.exe`、扫描交换链/COM 对象、替换 vtable、做 module stomping 与 EPT cloak，并在 `CvmDrawShutdown` 恢复 `dxgi.dll` 钩子。它避免的是**游戏进程内** Present hook，不是对全系统“零 hook”。
- 绘制能力边界：公开原语仅线、矩形、填充矩形、圆、填充圆、填充三角形和文字（每帧上限 3072，直推路径上限 640），没有图片/纹理图元接口。
- 决策：
  1. 首版 overlay 使用文字 + 费用色块 + 星级圆点/角标等几何原语，控制图元数与刷新率；不承诺原生英雄头像渲染。
  2. 把 SDK DWM 绘制和“普通用户态透明置顶窗口（可点击穿透）”作为两个独立 `OverlayBackend` 评估；后者的窗口/驻留面与前者对 `dwm.exe` 的修改面分开做检测对照，不默认哪条更安全。
  3. 防截屏开关默认关闭单独验收，因为它可能改变用户正常截图、直播或触发捕获通道异常特征。注意已反汇编确认 **`CvmDrawInit` 传 `Flags=0` 时默认就会开启 anti-capture**：关闭它需要显式传 `CVM_DRAW_FLAG_NO_ANTI_CAPTURE (0x40)`；研究/诊断可一并加 `CVM_DRAW_FLAG_NO_EPT_CLOAK (0x10)` 与 `CVM_DRAW_FLAG_NO_STOMP (0x20)`，但这些 flag 不会消除 DWM COM/vtable 接管本身。SDK 原语上限为每帧 3072、直推 640 且无图片纹理接口。

## ADR-007 研究与生产构建、驱动契约和链接产物三层隔离

- 状态：`Accepted`（加强；C++ 只读目标拆分已落地：`jcc_core_read`/`jcc_counter`/`jcc_app_lib` 不链 SDK、mock 移入 `tests/mock_read_backend.h`、旧可写 `Driver` 隔离在无人链接的 `jcc_sdk_research`、`jcc`/`jcc_probe` 开启 `/MAP` 并接入 `tools/audit_binary.py` CTest 门禁、`/MT` 全配置统一且 Debug 链接 SDK 实测无 `LNK2038`）
- 决策：
  1. 驱动接口拆分：正式数据层只拿到 `IReadBackend`（不含 `write`、`writePhysical`、`memAlloc`、注入、EPT 方法）；研究代码在独立 target 和独立目录。
  2. 构建期验证：不仅查导入表，还生成链接 `/MAP` 文件和提取字符串清单，确认生产 EXE 未链入 SDK 的注入、APC、线程劫持、EPT Hook 等模块。由于 SDK 静态库大量接口集中在同一 `.obj`，仅靠“代码里没调用”不能假定链接器不会拉入，必须以 map 和 PE 资源/字符串实测为准。
  3. 研究观测优先在独立测试机/独立硬盘干净系统上进行；VM 可能额外触发反虚拟化，结论不能直接外推到真机生产。

## ADR-008 版本或锚点不符时 fail-closed

- 状态：`Accepted`
- 决策：构建哈希、模式/赛季规则集、根对象、字段布局或值域锚点失败时，自动化停用、相关数值标为未知；禁止沿用上一局对象堆地址、旧赛季偏移或旧商店快照补点。
- 热更处理：IFix 或配置热更新即使不改文件哈希，也更新本地规则指纹并要求重新确认关键字段路径。

## ADR-009 不默认叠加驱动摘链或修改 ACE

- 状态：`Accepted`（加强）
- 决策：不主动开启 `PsLoadedModuleList` 断链，不 patch ntdll/ETW/ACE，不伪造心跳或上报数据，不修改系统回调链。
- 理由：摘链、内核全局 hook 与 PatchGuard/回调完整性冲突，且“隐藏加载列表”本身不构成其他内核结构不存在证据。

## ADR-010 计数与信息表达可见信息边界和不确定区间

- 状态：`Accepted`（加强）
- 决策：剩余卡池和对手模型以区间、置信度、最后观测时间和覆盖率表达；陈旧对手棋盘必须标记 TTL 过期，不能混入实时快照；未知 ID、特殊棋子、非卡池召唤物和无法确认的池豁免规则进入 `unknown` 桶，不静默当作普通卡。
- 校验：不同赛季/模式的卡池张数、抽卡规则、淘汰回流规则和星级折算由 `Ruleset` 提供，需有权威来源或实测验证。

## ADR-011 数据解密与类型恢复采用“离线完整解封 + 运行时 FieldInfo 布局”双支柱

- 状态：`Accepted`（离线元数据解密与重排已验证）/ `Proposed`（运行时对象链与字段语义绑定）
- **已验证实现（2026-12-24）**：元数据存放在 `GameAssembly.dll` 的 PE 资源 **类型 `"CFG"`、ID `130`**（语言 2052）。运行时文件映射函数 `sub_1804EB920` 被 TenProtect/WuKong 改写跳转到 `.Sgxm0` 内的 `0x18B9FFC30`，由后者一次性用资源 130 替换磁盘占位文件。
  - 第 1 层：外层变种 XXTEA（6 轮，密钥 `"E8FF"` 补零到 16 字节）→ 70,948,464 B 容器（SHA-256 `00ec8b8d…c87a193`）。
  - 第 2 层：`GlobalMetadata` 初始化 `0x180555BB0` 调 `0x1804EC0C0`（20 轮 ChaCha 变体，自定义常量 `0x8C2790DC/0xF29F7667/0x185EAA71/0x2A9371C7`，密钥 `0x18B07B9F0`）原地解 `metadata+8..0x27` 的 32 字节。自定义字段顺序解出后首尾与后 27 对未加密表无缝相接。
  - 第 3 层：名字池（`0x1805553A0`，表 `0x18B07BA20`）与字面量数据（`0x180555590`，表 `0x18B07BB20`）按各自位置派生相位做 256 字节循环 XOR。
  - 第 4 步：按原版 v31 顺序重排 4 个区段并更新头字段 offset/size（内部引用为池内相对偏移/索引，无需改业务结构）。
  - 工具 `tools/decrypt_metadata.py` + `tools/xxtea_decrypt.cpp` 端到端实测 **4.19 秒**，输出固定元数据 SHA-256 `e4507dd97f3dce11d8b941f62046ac2b3f380b519cb6ea56af6c0c9b75a14158`，原版 Il2CppDumper v6.7.46 完整产出 `dump.cs`/`script.json`/`DummyDll`。
- **运行时分工**：生产运行时**不再依赖 dump 完整元数据文件**，而是按模块 RVA 锚点读取运行时 `assembly` 向量、`image`、class cache 和已初始化 `Il2CppClass` 的内联 `FieldInfo`（`+0x80`、步长 `0x20`、`field_count` `+0x124`、`static_fields` `+0xB8`、初始化位 `+0x136`），直接拿到当前进程真实 `FieldInfo.offset` 与已解码的 `klass->name`/`FieldInfo.name`（不裸读游戏内按需惰性解密、未访问仍为密文的 `string` 池）。
- 其余字段值若仍有包装加密或配置流密码（如 `UnityPlayer.dll` 内 `LQTCryptoUtil` 的 HC-256 系实现及路径派生密钥函数 `0x18073A480`），按纯计算离线复现其解码器在外部解码，不远程调用游戏 getter。
- 路线：
  1. **静态容器与资源解密线（离线优先）**：还原 `FBAU` / `.cos` 自定义资源包及其他加密配置的封装、压缩和加密算法；产出英雄/装备/羁绊/强化符文/卡池规则配置。运行时元数据若来自独立加密 blob，同样在此线定位算法、输入 blob 与密钥派生。
  2. **元数据运行时恢复线**：在解壳/定位运行时元数据加载器后，优先定点只读解密完成后的元数据缓冲；如果内存中不存在标准完整头（例如头被抹除、按表解密、自定义注册结构），则直接只读 IL2CPP 已初始化的 domain → assembly/image → class → fields 结构恢复类型名、字段偏移和对象实例，不强迫内存必须符合磁盘 `global-metadata.dat` 格式。
  3. **研究态受控观测线**：静态路线无法给出稳定指针时，在独立研究构建中对元数据加载/注册关键返回点设置短时观测，捕获返回缓冲或全局结构指针，随后移除并由独立只读 pass 复核。
  4. **配置/视觉交叉线**：公开 CDN 配置与本地缓存只做百科和候选映射，卡池张数、等级概率、赛季特殊机制必须与游戏内配置或实测对齐；必要时用图标/模板/文字识别对商店槽做外部交叉验证。
- 元数据有效性：magic 只是一个候选信号；即使 magic 被异或、重定位或已擦除，也允许通过字符串表、类型/字段索引边界、Image/Assembly 名称列表交叉验证。反过来，单有 magic 也不能证明数据可直接喂给原版 Il2CppDumper。

## ADR-012 驱动加载链与 SDK 供应链独立准入，默认不做真机生产依赖

- 状态：`Proposed`（强烈建议升级为准入红线）
- 已核实静态证据（表示代码存在，不等于每次分支都执行）：
  - `DEV_TAO_CLIENT_LIB.lib` 包含 `av_dse.obj`、易受攻击/牺牲驱动加载与设备打开相关符号（`AvgOwnedServiceGuard`、`kSacrificialCandidates` 等）以及 `ExecuteWithTemporaryCiOptionsZero`、字符串 `g_CiOptions`；说明兼容加载路径可能临时修改内核代码完整性选项。
  - SDK 初始化会从云端拉取驱动、向授权服务发送包含 `hwid` 的鉴权请求、启动内部 watchdog 线程（`CvmpAuthWatchdogProc`），默认 `AutoStopOnExpiry=TRUE`（24 小时租约）；通信层存在 `NtQueryInformationAtom` 与 `CvmpDispatchEptTransportCall` 符号，并非 `drv_sdk.cpp` 注释所称的普通“注册表通道”。
  - SDK 强制开启其 hypervisor/嵌套虚拟化环境，DWM 与输入功能共享该驱动上下文。
- 决策：
  1. 将驱动后端分为 **B1 常规签名驱动只读后端（首选验证基线，无 BYOVD/g_CiOptions 修改/不依赖强制 hypervisor）** 与 **B2 DEV_TAO_VM 后端（高系统驻留/云依赖后端）**；两者都实现 `IReadBackend`，用同一批离线夹具与单槽验收对照。
  2. 任何真机实验先跑无游戏的 G1（仅加载/卸载与 30–60 分钟驻留观察）和 G2（游戏运行、只加载驱动不 attach），并记录代码完整性日志、系统事件、蓝屏转储、驱动对象/服务/Atom/虚拟化状态。出现异常立即停止并禁止在主力游戏系统反复重试。
  3. 生产自动输入与 SDK 云授权/24 小时租约到期必须解耦：工具发现驱动进入清理或断连，立即清动作队列并回只读/停止态，不能等输入中途驱动失效。
  4. 进一步反汇编确认：兼容加载设备为 `\\.\avgSP_Avar`，内核读/写 IOCTL 为 `0x9989C028`/`0x9989C034`；SDK 内含“已有保护/反作弊驱动运行则要求先退出或先启动本程序”的拒绝分支，而本机 `ACE-BOOT` 是 System-start、开机即 Running。因此驱动准入实验（无游戏 G1）排在一切游戏 attach 之前；B2 若在既有 `ACE-BOOT` 下拒绝或必须走 BYOVD/g_CiOptions 临时清零链，即判 B2 生产路线 No-Go，转 B1 常规签名只读后端。

## ADR-013 功能演进先“建议层”，后“单步执行”，再“受限自动化”

- 状态：`Accepted`
- 决策：能力分层互不捆绑：
  - `Observe`：记牌、棋盘/装备/羁绊/经济与对手时间线展示。
  - `Advise`：买牌、刷新、升级、装备合成与分配、阵容转型、站位和强化符文给出排序建议、评分分解与理由，由人执行。
  - `Assist`：用户按热键或确认按钮执行当前单条建议。
  - `Auto`：只开放单独验证过的子模块（如愿望清单自动买、条件 D 牌），每个模块有独立开关、每阶段硬上限、急停和后置校验。
- 理由：一个准确的建议型助手已经能覆盖大部分价值，并可通过“人执行建议 → 观察内存状态变化”低成本标注 ground truth；站位拖拽、出售、选秀等高风险动作不得随买牌一起默认开放。

## ADR-014 快照字段携带证据来源、时间与新鲜度

- 状态：`Proposed`
- 决策：关键状态附带 `EvidenceMeta { source(Memory/StaticConfig/Vision/Inferred), observedAtMs, ttlMs, confidence, layoutHash }`。内存只读、静态配置、视觉识别和推断结果分开标注。
- 仲裁规则：内存与视觉对同一关键字段（商店槽、等级、人口、金币）冲突超过阈值时，快照 `validForAuto=false`，界面提示冲突；过期对手数据只用于历史记录，不作为实时站位或精确卡池结论。

## ADR-015 不虚构游戏侧单调 generation，用语义摘要稳定化与前后置条件近似一致性

- 状态：`Accepted`
- 背景：现有文档假设存在可直接读取并每次变化递增的 `root generation`，该字段是否真实存在尚未证实；对象指针不变也不代表字段未更新。
- 决策：
  1. `snapshotSeq` 由本地采集器每次成功发布递增；`sceneEpoch` 在对局标识、根地址重建、阶段大切换或进程重启时递增。
  2. 对商店、棋盘、金币、等级等关键字段计算语义摘要 `semanticHash`；在准备阶段采用“读一轮 → 短间隔复读关键区 → 摘要一致才发布”，检测列表容量/长度/元素联合变化。
  3. 每个商店槽生成 `offerToken`（由商店刷新计数/阶段/槽位及语义内容计算），动作绑定具体 `offerToken` 而不仅是槽位下标或英雄 ID，避免刷新后同英雄重复误买。
  4. 动作分 `Prepare -> LastCheck -> Dispatch -> AwaitPostcondition`：最后一次确认后立即发输入；在超时窗口内验证预期变化（金币、槽位已售、人口/备战席变化），超时进入冻结，禁止无状态盲重试。承认网络延迟与乐观 UI 更新使事务原子性不可实现。

## ADR-016 图鉴 ID、星级、形态与卡池单位 ID 显式分层

- 状态：`Proposed`
- 已核实本地静态证据：当前 S20 缓存 `chess.js` 的 475 个键全部是五位 ID，首位为 `1..4`；按后四位分组得到 118 组四条记录和 1 组三条记录，名称共 96 个唯一值（排除非普通价格或 `heroType!=0` 后为 94 个；完整四行分组内去重名为 95 个）。例如伊莉丝同时存在 `11550/21550/31550/41550` 等条目。说明图鉴条目同时混合了星级前缀、形态/皮肤或卡池变体信息，不能把 `chess.js` 的 key 直接当 `UnitRef.championId` 填入现有卡池模型。
- 决策：引入 `ChampionKey`（跨星级不变的卡池实体键）与 `UnitTemplateId`（客户端实际对象/配置 ID，可能随星级、形态变化），通过经真机对照验证的 `IdCatalog` 转换；`UnitInstance` 另用实例标识区分同名多个棋子。同名不同形态（如 K/DA 与真实伤害版本）不默认合并池计数。

## ADR-017 卡密、SDK 云服务与第三方闭源库纳入安全边界

- 状态：`Accepted`（源码侧已执行：`sdk_key.h` 移出 git 跟踪与 `src/`、内联卡密默认关闭改走环境变量/本机限权 `driver_key.txt`；**供应商后台轮换卡密与远端 git 历史清理仍待用户执行**——初始提交 `5919a5d` 历史中仍有原 key）
- 已核实：仓库 `src/drv/sdk_key.h` 已被 git 跟踪，内含硬编码 32 位字符串宏 `JCC_SAMPLE_DRIVER_KEY`（本次不在文档记录其值）。
- 决策：
  1. 若该字符串是有效卡密，应立即在服务端轮换；从源码移出并只保留本机未跟踪配置或会话环境变量读取。环境变量同样可能被本机其他高权限进程读取，不作为“不落内存”的保证。
  2. SDK 每次初始化与运行期可能联外网鉴权、上报机器硬件标识 `hwid`、同步 PDB 偏移并受 24h 租约约束；部署前审计 `.lib` 的链接 map、WinHTTP 目标、线程行为和网络端点，接受“厂商云服务不可用则驱动不能初始化”的可用性约束。
  3. SDK 版本升级必须固定 `.lib` SHA-256，重新审计加载链、通信通道、DWM/输入差异后提升 baseline。


## ADR-018 多平面数据源指定主源、交叉校验与镜像隔离

- 状态：`Accepted`（架构约束）/ `Proposed`（具体主源映射待 M1 真机确认）
- 已证实背景：客户端 `dump.cs` 同时存在协议结构（`TAC_BuyHero`、`TAC_TCmdS2CNotifyRefreshBuyHeroList`）、对局逻辑聚合（`CSoGame._vecBuyHero` 等）、玩家逻辑对象（`Z_PVE.CPlayer` 及其 `CTAC_HeroPool`/`StoreController`）和 UI 视图代理（`HeroShopSlotItemProxy._buyHeroData`/`_slotIndex`/`_lock`）等多层表达；`CPlayerMgr` 还同时维护 `m_vecPlayer` 与 `m_mirroPlayer`（镜像玩家）。
- 决策：
  1. 每个业务字段在 layout baseline 中声明**唯一主平面**（例如商店展示英雄与锁图标优先核对 UI 槽代理链；卡池袋/等级权重核对逻辑牌库对象）和可选的第二校验平面；禁止无一致性检查把不同平面、不同刷新时刻的字段拼进同一可执行快照。
  2. 卡池占用只统计主玩家的真实持有实例，显式排除镜像对象、召唤物、技能克隆体与不属于共享池的特殊棋子；同名多实例按实例 UID 区分，绝不按 `(名字, 星级)` 去重。
  3. 优先在训练/自定义环境完成首轮对象链与单槽核验，再在正常模式复核锚点同一性（训练模式配置类独立，不能直接假定根容器相同）。

## ADR-019 生产 C++ 只读二进制经常驻宿主文件队列访问驱动，不在生产进程内链接 SDK

- 状态：`Accepted`（2026-12-24 落地并真机实测通过）
- 背景与问题：
  - `DEV_TAO_CLIENT_LIB.lib` 把内存读、写、物理读写、EPT、APC/注入、DWM 绘制、BYOVD 兼容加载等大量接口集中在同一组 `.obj` 中，静态链接进生产客户端会把写内存符号、敏感字符串甚至 `DeviceIoControl` 等拉进二进制；旧 `jcc_probe`/`jcc_selftest` 已被实测拉入 `ReadProcessMemory`/`WriteProcessMemory`。
  - 每个客户端进程自己 `CvmSdkInitializeAndWipeKey` 会产生第二套 SDK 会话与 watchdog/鉴权上下文，且 `CvmMemSetProcess` 是上下文全局状态：若多个工具各自 `attach` 再分别 `read`/`scatter`，存在“检查后绑定到别的 PID”的交错窗口。
  - 但 Python 每轮 subprocess 调 `jcc_drv_host.exe send` 实测每次约 `0.28s` 客户端进程启动开销，是单发快照 5s、BFS 25–35s 的主要来源之一。
- 决策：
  1. 常驻 `jcc_drv_host` 是持有 SDK `CVM_CONTEXT` 的唯一用户态进程；正式 `jcc`、`jcc_probe` 和 `jcc_core_read` 只链接自研只读代码，通过宿主文件队列（`inbox/*.cmd` → `work/*.rsp`）与宿主通信，**进程内零 SDK `.lib`、零子进程 spawn、零 `OpenProcess`/`ReadProcessMemory`**。
  2. 新增宿主只读原语 `pinfo <pid>`（实时 CR3/PEB/主模块/GA 模块查询）与 `rscatter <pid> <expectedCr3> <pairs> <out> <ok>`。`rscatter` 把“绑定目标 PID → 读前实时 CR3 比对 → scatter/兜底只读 → 读后 CR3 复查”放在**同一条宿主串行命令**内完成，从结构上消除多客户端并发 `attach` 互相串目标的竞争。
  3. 严格读取语义：`outBin` 固定步长布局、`okFile` 逐项 `1/0`；客户端任何 `!ok` 子项对应父项 `ok=false`，`read()` 必须所有分片全成功才返回 true，绝不把失败槽位的零填充当成功数据发布。`>64KB` 的逻辑读取由客户端切成 `<=64KB` wire 项并重组。
  4. 唤醒与生命周期：命名事件 `Local\JccDrvHostInboxEvent` 秒唤醒 + 50ms 超时兜底；客户端 `close()` 绝不向宿主发送 `disconnect`/`exit_keep_driver`/`shutdown_driver`/`init`（驱动卸载与宿主退出只由显式运维命令触发）。
  5. 边界澄清（不夸大隔离效果）：本决策消除的是**生产二进制链接面与目标访问竞态**；常驻宿主进程本身仍持有 SDK 能力上下文、系统级驱动驻留风险仍按 ADR-012/003 单独验收。
- 已验证证据（2026-12-24）：新宿主 PID `24368` 热切换重连 `Deducted=0`、租约 `ExpiresAtUnix=1798134271` 不变；`rscatter` 在自派生无害子进程上读出 3 段共 135,168 字节逐字节精确、1 个未映射项 `ok=0` 固定步长零填充；CR3 不符拒绝且不写文件；C++ `HostClientReadBackend` 一次 200KB 严格读逐字节一致（仅 1 次 `rscatter` 往返），`jcc_probe` 导入表实测仅 `KERNEL32.dll` 且无敏感字符串/URL。证据 JSON 见 `docs/audits/`。
- 附：无句柄进程 StartTime 查询用 `NtQuerySystemInformation(SystemProcessInformation)`（动态从已加载 `ntdll.dll` `GetProcAddress` 解析，不 `OpenProcess`、不导入 `NtQuerySystemInformation`）。在本机 Win10 19045 x64 上**实测**结构偏移为 `CreateTime @ +0x20`、`UniqueProcessId @ +0x50`（已用自进程 `GetProcessTimes.CreateTime` 逐位相等校验——注意勿照抄其它系统版本的 `+0x28/+0x58` 偏移）。

## ADR-020 `poolKey` 规范与共享池剩余主平面：`CTAC_HeroKuNode.m_iCount` 为主、`iLeftCount` 仅作镜像核对

- 状态：`Accepted`（2026-12-24 基于真机基线落盘；C++ 模型同步实现）
- 已核实事实：
  - 运行时 `_iHeroConfID` 等于本地 `chess.js`（S20 `setId=19 version=19.19.3`）的精确 key（487 行）；`price` 与商店 `_iCostMoney` 抽检全部一致，但 `price` **不能**按 ID 数字位推断（如 `13567` 悠米 `price=4`、`17553` 5 费、`175xx` 等多位变体）。
  - `chess.js` 487 行按 `id % 10000` 后缀分成 128 组，同组 `name/price` 完全一致、首位 `1..4` 对应 1..4 星行；同名的不同形态有不同后缀组（如伊莉丝 `11550` 与 `11565`），而 `11550/21550/31550/41550` 属于同一形态组。
  - 真机 `CTAC_HeroPool`（8 名 `CPlayer` 共享同一 `_heroPool` 实例）的 `m_mapQualityHeroKu` 内层 map key、`mapKey` 与节点 `m_iHeroConfID` 实测一致且以 1 星形态组根键表示；完整遍历各档 `sum(m_iInitCount) == kinds × {30,25,18,10,9}[quality]` 精确成立（14×30、14×25、16×18、22×10、23×9）。`TAC_BuyHero._iLeftCount` 与同窗口池节点 `m_iCount` 5/5 相等；两槽同英雄时 `iLeftCount` 相同（池快照镜像，不是各槽独立剩余）。
- 决策：
  1. **`DefinitionId`（UnitTemplateId）与 `PoolKey` 分离**：`DefinitionId = _iHeroConfID`；静态 `IdCatalog` 用离线生成并绑定 manifest SHA-256/指纹的显式映射表把每个 `definitionId` 映射到所属形态组的 1 星组根 `poolKey`（非池 `heroType!=0`/非价格档行 `poolKey=0`），运行时不做任何字符串截位或除 10000 猜测。同名不同后缀组默认不同 `poolKey`（不违反 ADR-016）；运行时再用 live `m_mapQualityHeroKu` 键集做本局池成员资格门控（不在 live 池键集的候选形态 `poolEligible=false` 不扣池）。
  2. **卡池剩余主平面**：共享池剩余与初始张数以 `CTAC_HeroKuNode.m_iCount`/`m_iInitCount` 为主平面（`Pool` 的 live pool counts 模式直接使用 `m_iCount`，**不再重复减 owned 或 shop**，也不把 `iLeftCount` 累加扣池）。`iLeftCount` 作为同窗口交叉校验/参考字段保存；`Pool` 在非 live 占用模型模式下把“当前商店占位”与“刷新退回后池”分成两个明确视图（D13），并标注规则核验状态。
  3. **已核验与未核验规则边界**：`30/25/18/10/9` 初始池与 L1–L10 权重为 `verified=true`（双来源：基线 JSON + `verified_state.json` live `m_mapLevelWeigth`）；L11（无实测权重行）、4 星池消耗、利息上限/XP 表、静态刷新费、空档重归一化与商店退池时序标 `verified=false` 或由运行时字段读值覆盖——概率接口对未核验等级严格返回 `OddsUnavailable`（`probability=nullopt`），对 4 星池消耗返回 `nullopt`，绝不填常见猜测值（如 22/20 或 L11 编造行）或向下回退等级。
- 产物：`data/sets/S20/19.19.3/{manifest,units,pool,odds,ruleset,layout_baseline}.json`、生成器 `tools/build_ruleset_bundle.py`、独立核验 `tools/verify_ruleset_crosscheck.py`（98/98 通过）与 `IdCatalog` C++ 加载器（U19 单字节篡改拒绝、U21 池配置冲突拒绝、U42 缓存双包装/哨兵解析测试全过）。
- 补充验证状态（2026-12-24 05:20）：在本文 ADR-019 之后宿主又经历数次受控热切换升级，**最终常驻宿主 PID 为 `19760`**（每次热切换 `Deducted=0`、`BalancePoints=6`、`ExpiresAtUnix=1798134271` 不变，内嵌 `requireAdministrator`+`PerMonitorV2` 清单）；最终 `jcc.exe`/`jcc_probe.exe` 均只导入 `kernel32.dll`，分别链接 12 个与 3 个项目 `.obj`，10/10 硬检查全过（见 `docs/09-build-audit.md`）。

## ADR-021 低延迟文件队列 IPC：原子 `.rsp` 提交、内联 `rscatter_hex` 能力协商与高分辨率定时等待

- 状态：`Accepted`（2026-12-24 落地并在真机内核驱动 + 普通权限 Medium IL 下实测通过）
- 背景与实测根因：ADR-019 的文件队列直连把“每命令 fork 子进程 ~0.28s”消除了，但对最终宿主做真机 RTT 基准时，单次 `HostClientReadBackend.readScatter` 固定耗时 **31.14ms**（1/5/23 项一样），`processIdentity` 固定 **61.80ms**。分解定位到五个叠加因素：
  1. Windows 默认计时器分辨率 15.625ms 下，客户端 `Sleep(10)` 稳定性二次读（实睡 15.625ms）与循环 `Sleep(2)`（实睡 15.625ms）叠加成精确 31.25ms 量化周期，慢一点就多一拍变 62.5ms；
  2. 宿主 `writeText` 直接覆盖写 `.rsp` 非原子提交，迫使客户端 sleep 二次比对；
  3. 宿主 `pinfo` 每次无条件 `CvmMemSetProcess` + 全模块 `CvmModuleEnumerate` + PEB 读取（裸命令 8.5ms）；
  4. `testScatterOnce` 以 `g_gaBase != 0` 为前提，非 `GameAssembly.dll` 目标永不启用硬件 scatter 而退化为逐项 `CvmMemReadVirtual`（裸 `rscatter` 20 项 12ms）；
  5. 每次 `rscatter` 需创建/读写/删除 `.pairs`、`.bin`、`.ok`、`.rsp` 多组中转文件，且非 `snapshot` 命令也建 `.progress`、累积了 14,923 个孤儿文件。
- 决策：
  1. **原子提交点**：宿主 `.rsp`、`.bin`、`.ok` 一律先写 `.tmp` 再 `MoveFileEx`（`MOVEFILE_REPLACE_EXISTING`）原子重命名；`.rsp` 在 `executeCommand` 返回后才写入，因此 `.rsp` 出现即代表本次响应及 `.bin`/`.ok` 已完整落盘。
  2. **能力协商的内联快路径（不破坏旧协议）**：宿主 `status` 输出新增 `rscatterHex=1` 标记；客户端在 `open()` 已有的 `status` 握手中解析该标记（不增加往返）。新命令 `rscatter_hex <pid> <expectedCr3Hex> <va> <size> ...` 把配对直接放进 `.cmd` 文本参数（不建 `.pairs` 文件），响应写入单个原子 `.rsp`：首行 `OK rscatter_hex ... n=... ok=... bytes=...` KV、第二行 `n` 个 `'0'/'1'` 成功标记、第三行固定步长 blob 的 hex 字符串。宿主仍执行读前 `CvmProcGetInfo` CR3 比对、读取、读后 CR3 复查（任一不过返回 `ERR` 且客户端 fail-closed）。
  3. **客户端双路径与回退**：`inlineHexSupported_` 为真且所有 wire 子项 `<=8192B` 时走 `rscatter_hex`（按 `<=1024` 项且 `<=32KB` 原始字节分批）；含大项（如 >8KB 大块）走原文件 `rscatter`（`>64KB` 仍按 64KB 切 wire 子项）。若宿主未声明 `rscatterHex=1`（含 `read_backend_test` 模拟宿主）绝不发送 `rscatter_hex`，因此模拟宿主测试继续 100% 覆盖文件版 `rscatter` 协议；若已声明却意外收到 `unknown` 回复，置 `inlineHexSupported_=false`、清空 `subOk` 后回退文件路径重读全部条目（`entry.ok` 仅在最后统一回填，绝不留半截成功状态）。`ioStats` 口径不变（`scatterCalls/items/bytes` 按 wire 层统计，`readCalls` 只计公开 `read()`）。
  4. **客户端等待与 IPC 文件去抖**：IPC 文件写入去掉 `FlushFileBuffers` 和 `MOVEFILE_WRITE_THROUGH`（同机 NTFS 缓存立即可见，无需磁盘物理刷盘）；等待 `.rsp` 改为 `GetFileAttributesExW` 存在预检 + 命中后即时无 sleep 复读核对（兼容极端旧宿主非原子写）+ 前 15ms `SwitchToThread()` 快旋 + 之后 `CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` 精确 1ms 等待（只用 `KERNEL32.dll` 导出，不引 `winmm.dll`/`timeBeginPeriod`，保持生产 EXE 只导入 `kernel32.dll`）。`GameReader` 的 `stabilizeGapMs` 双读间隔同样改用高分辨率可等待定时器精确睡眠（40ms 不再实睡 ~46.9ms）。
  5. **宿主命令轻量化**：`pinfo` 仅在 PID 或 `g_ctx.TargetProcessId` 变化时调 `CvmMemSetProcess`，模块基址（`mainBase/mainSize/gaBase/gaSize`）按 `(PID, CR3)` 缓存（CR3 变即重枚举），每次仍调 `CvmProcGetInfo` 取实时 CR3 并严格判 `cr3==0`；`testScatterOnce` 改为用主模块首地址前 256 字节 PE 头（任意运行进程恒映射可读）做 4 段不等长 `{32,16,24,32}` 的 packed 与 strided 精确布局自检，使**所有目标进程**都能启用 `CvmMemReadVirtualScatter`；非 `snapshot` 命令不创建 `.progress`；`send` 入队后主动 `SetEvent`、读到原子 `.rsp` 后先 `rf.close()` 再删除 `.rsp`/`.progress`（避免 Windows `ifstream` 未关句柄导致删除共享冲突）；客户端 `processIdentity` 的全表 `NtQuerySystemInformation` StartTime 复查按 **1 秒节流**（`attach` 每次仍实时查并校验 `expectedStartTime`；每轮 `pinfo` 与每次 `rscatter` 仍实时校验 CR3 兜底）。
  6. **普通权限客户端边界（已实测）**：`jcc_drv_host.exe` 内嵌 `requireAdministrator` 只在管理员终端运行宿主；正式 `jcc.exe`/`jcc_probe.exe` 内嵌 `asInvoker`，在模拟 UAC 非提升令牌（Medium IL + `Administrators` deny-only + `DISABLE_MAX_PRIVILEGE`）下实测 `OpenEventW`/`SetEvent` 成功、inbox/work 写删正常、延迟与管理员一致。客户端不因此获得任何写游戏或加载驱动权限。
- 实测结果（最终宿主 PID `19760`，详见 `docs/audits/host-rtt-benchmark-20261224.json`）：
  - `readScatter` 单次平均从 **31.14ms → 2.25ms**（约 13.8 倍），`processIdentity` 从 **61.80ms → 1.34ms**（约 46 倍）；`readScatter` 23×64B 单次合批调用平均 **2.35ms**。
  - Medium IL 非管理员下 `readScatter` 平均 **2.27ms**、`processIdentity` **1.37ms**，`canSignalHostWakeEvent=true`。
  - 真机内核驱动冒烟：200KB 走文件 `rscatter` 精确一致、3 项含 `0x1` 无效地址走内联 `rscatter_hex` 时 `ok={true,false,true}` 且首尾字节精确；`work`/`inbox` 目录压测后为 0 残留文件。三次热切换均 `Deducted=0`、租约到期不变。

## ADR-022 对局根发现：静态单例 O(1) 快链优先、统一严格根门校验、有界 BFS 兜底

- 状态：`Accepted`（2026-12-24 落地，`game_test` 613 断言含专测全过；真实游戏进程内待开局实测）
- 背景：有界 BFS 根发现在离线夹具与 Python 原型中已验证可用，但在真实游戏（数万类、静态槽对象众多）首次找根时，BFS 第一步即扫描 `classCache` 原始块（C++ 实现中固定读 `8×64KB=512KB`）并对初始化类 `static_fields` 原始块做大范围候选收集与逐层 frontier 遍历，真机文件队列下首轮可能耗时数十秒。与此同时，离线类型图最短 BFS 已证明 `CSoGame` 可从极短的已知静态单例链直达（如 `LockStepCoroutineAdapter` 继承自泛型基类的静态 `ms_instance` → `_World` → `MicroObject.CSoGame`，只需静态槽 + 2 次实例指针解引用）。
- 决策：
  1. `GameReader::discoverRoots` 顺序固定为：(a) 已有缓存根非强制时直接返回/强制时快验缓存根；(b) `rootRediscoverCooldownMs` 冷却检查（冷却期内保持 **0 内存 IO** 直接返回 false）；(c) 记录本次尝试时间戳后，先执行 **O(1) 静态快链候选收集**；(d) 快链未产出通过验证的根时，才进入原有有界 BFS（预算 `rootDiscoveryMaxObjects`/`rootDiscoveryTimeBudgetMs` 不变）。
  2. 快链候选静态槽一律通过 `staticFieldAddress` 解析（已支持沿基链找声明类 `static_fields`，泛型基类 `ms_instance` 与派生类继承关系正确）；实例字段一律按对象实际 `klass` 的 live `FieldInfo`（`fieldOffset`）解析，不硬编码偏移。当前快链列表：主链 `LockStepCoroutineAdapter.ms_instance → _World → CSoGame`；备用 `ChessModelManager._Instance → _guideMissionModel → cPlayerGameStatistics → CSoGame`、`TeamLeaderSoGame.m_instance → m_enemyLogicPlayer → m_world → CSoGame`、`SkillCalculator._ins → atkUnit → World → CSoGame`。
  3. **严格根门不因快链放宽**：所有快链产出的候选 `cso` 必须通过与 BFS 候选**完全相同**的 `im.tryVerifyCandidates`（`isCsoSubclass`、`_mySeatId` 0..7、`PlayerMgr` 指针与双向回指、`m_vecPlayer` 内 `key==mySeatId` 且 `CPlayer.i8ChairId==mySeatId` 及 `CPlayer.CSoGame` 回指等 `readCritical` 全套校验），通过后写 `csoVa/pmVa` 并置 `rootsValid=true`，不额外增加 `sceneEpoch`（与 BFS `acceptFound` 语义一致）。大厅里链存在但 `CSoGame==0` 或不在有效对局时自然判未进对局并回退/冷却，不做任何内存写或注入。
  4. 快链跳过 BFS 时不影响 UI 第二平面主路径：UI 平面独立按静态 `StoreViewDynamicLoadCore.s_active → _host → _buyHeroViewRef` 链解析（BFS 收集的 UI 候选只是兜底）。
- 验证：`tests/game_test.cpp::testFastStaticRootChains` 使用 mode 3（BFS 单独不可达 `CSoGame`）与声明在基类 `static_fields` 的 `ms_instance` 夹具，断言：(1) 快链成功找到根；(2) 发现过程 `bytesRequested` 增量 **<128KB**（严格证明未执行 BFS 的 512KB `classCache` 预读）；(3) 后续 `captureOnce` 快照金币与根 VA 精确匹配；(4) 把链末端指向无出边指针的非 `CSoGame` 死胡同对象（并清缓存根）时快链与 BFS 均拒绝、fail-closed 返回 false；(5) 断开 `_World` 并清缓存根后同样回退 BFS fail-closed。
