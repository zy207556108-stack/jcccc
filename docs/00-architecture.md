# 00 架构（重评修订版）

## 1. 目标、边界与副作用口径

产品目标从最初“记牌 + 自动拿牌 + 自动 D 牌”扩展为分层的自走棋辅助：

1. **Observe（观测）**：卡池/概率、商店、棋盘/备战席、装备、羁绊、经济、回合阶段和对手侦查时间线。
2. **Advise（建议）**：买牌、刷新、升级、阵容/羁绊缺口、装备合成与分配、强化符文和站位建议，附带理由、评分分解和不确定性。
3. **Assist（确认执行）**：用户按键确认单条建议，执行器完成一次受控动作并验证后置条件。
4. **Auto（受限自动）**：仅对单独通过验证的子模块（先做愿望清单买牌，再条件 D 牌）开放自动化。

边界规则（修订后）：

- **目标游戏进程地址空间**采用外部只读：不写 `jkchess_hd.exe` 内存、不注入 DLL、不 APC/线程劫持、不创建远程线程、不调用游戏内函数（含 `il2cpp_*` 导出）、不修改游戏代码页或交换链。自动买牌/D 牌对游戏业务状态的改变**只通过显式输入动作**完成。
- **“不直接写游戏内存”不等于“整机零驻留、零副作用”**：驱动加载/卸载、兼容加载链对 CI 的临时修改、hypervisor 启动、DWM 合成器 hook、HID 类输入注入以及用户输入抢占都会改变系统状态。这些副作用在 `docs/03` 单独分级验收。
- 研究与生产严格隔离：解密/元数据离线工具、受控断点/EPT 观测、布局实验只进入独立研究 target；正式版链接目标里物理排除写内存和远执行代码路径。
- 版本、规则集、布局或锚点不确定时 fail-closed：记牌器可降级展示已确认部分，所有输入动作停止并回只读/暂停。
- 每次验证只改一个变量，并记录工具、驱动、SDK、客户端构建及游戏阶段。

## 2. 总体分层与数据平面

客户端同一对局同时存在**协议/Jce 结构**、**对局逻辑容器（如 `CSoGame`）**、**玩家逻辑对象（`Z_PVE.CPlayer`）**和 **UI 视图代理（如 `HeroShopSlotItemProxy`）**。架构明确区分这些平面，禁止无校验跨平面拼接：

```text
 Offline sources (no game process access)
 ┌───────────────────────────┐  ┌──────────────────────────────┐
 │ PE resource 130 decryptor │  │ Official CDN / local JSON    │
 │ tools/decrypt_metadata.py │  │ encyclopedia / traits/items  │
 └────────────┬──────────────┘  └──────────────┬───────────────┘
              v                                v
      dump.cs / IdCatalog               Ruleset / StaticConfig
              │                                │
              v                                v
 Live external read plane (GA_base + RVA anchors, IReadBackend only)
 ┌─────────────┐   ┌──────────────────────────────────────────┐
 │ IReadBackend│-->| runtime metadata walker (Il2CppImage/Class/│
 │ read/scatter│   │ FieldInfo.offset, static_fields)         │
 └──────┬──────┘   └────────────────────┬─────────────────────┘
        │                               │
        v                               v
 ┌─────────────────────────────────────────────────────────────────┐
 │ Plane extractors:                                               │
 │  P1 UI ViewModel (shop slot proxy, lock flags, UI text)         │
 │  P2 Logic state (CSoGame / CPlayer / CTAC_HeroPool / CPlayerMgr)│
 │  P3 Optional external Vision/OCR cross-check (read-only desktop)│
 └──────────────────────────────┬──────────────────────────────────┘
                                v
                  Evidence Arbitrator & Snapshot Builder
        (consistency check, epoch, freshness TTL, PoolKey canonicalization,
         mirror/summon filtering, conflict downgrade)
                                │
                 immutable GameSnapshot (published with localSeq)
                /                                  \
               v                                    v
     Counter / PoolEstimate [L,U]            Decision Engine
     (pure probability model)               (Observe -> Advise -> Assist/Auto)
               \                                    /
                \_____ shared snapshot / audit ____/
                                   │
                     ActionPlanner / ActionQueue (single in-flight)
                                   │
                  LastCheck -> InputBackend -> Postcondition Verify
                                   │
        OverlayBackend (geometry/text badges) / Config / Hotkeys / Panic
```

依赖约束：
- `counter`、概率模型、`strategy` 和 `ActionPlanner` 不接触驱动或 OS API，纯函数、输入可回放。
- `game` 负责把某个已验证平面的对象转换为领域结构，不决定买什么，也不发输入。
- `ui` 只消费已发布的不可变快照，绝不在绘制回调里读游戏内存或调用驱动。
- `input` 只执行类型化 `ActionPlan` 步骤，不理解卡池或阵容，只检查前置条件、焦点/窗口状态、超时和急停原子位。

## 3. 模块契约与接口收窄

### 3.1 驱动层：`IReadBackend` 与研究接口物理分离

现有 `drv::Driver` 同时暴露 `read` 和 `write`/`writePhysical`，mock 也编进 `jcc_core`。修订后：

- 正式接口 `IReadBackend` 只包含：`open`、`close`、`attach(pid, expectedStartTime)`、`processIdentity()`（`pid, startTime, cr3, peb, mainModuleBase`）、`moduleBase`（返回 `base, size, timeDateStamp`）、`read(va, dst, size)` 和 `readScatter(entries)`。
- **生产 `game`、`il2cpp`、`ui` 编译单元只依赖 `IReadBackend`**，编译期无法写出内存。`write`、`writePhysical`、EPT、APC、分配只存在于 `ResearchMemoryBackend`（独立 target `jcc_research`）。
- **目标上下文串行化与绑定校验**（针对 SDK `CvmMemSetProcess` 是上下文全局状态、且 `CvmDrawInit` 会临时切到 DWM PID 的事实）：
  1. 所有读取和绘制/其他 SDK 调用共享同一把**上下文互斥锁**，或者输入/绘制使用独立 `CVM_CONTEXT` 实例并实测是否共享底层全局状态；在未证明独立前，强制全局单锁串行化所有 `CvmMemSetProcess` + 读取组合。
  2. 每次批量读取前在同一临界区内确认当前上下文 PID/CR3 匹配目标，读取后抽查模块基址/CR3 未变；检测到目标切换必须重新 `attach` 并复核 PE/CR3，绝不假定上次绑定的 PID 仍然有效。
  3. 禁止多线程同时通过同一个 `Driver` 对象读内存（SDK 内部有 per-context SRWLock，但上层切换目标 PID 与读之间不是原子事务，必须在 `jcc` 层加锁）。
- **读取返回语义**：`Result<T>` 区分“成功读到值”“读到空/0”“读失败/部分失败”。`readOr` 只允许用于可选装饰字段，禁止用于金币、等级、商店槽、列表长度等关键字段。
- **批量与连续块优先**：提供 `readScatter`（逐项检查每项状态码，任一项失败整批拒绝），同一对象相邻字段一次读连续字节块在本地切字段，避免几十次 4 字节驱动往返扩大撕裂窗口和通信特征。单次驱动读取请求大小上限按后端实测能力封装，上层接口禁止无分片 `size_t → uint32_t` 溢出。
- **进程生命周期**：绑定记录 `pid + ProcessStartTime + CR3 + GameAssembly base`；任何变化即递增 `processEpoch` 并销毁旧根缓存，防止 PID 复用或进程重启读到错误地址。

### 3.2 元数据层 `il2cpp`

职责（不执行远程函数）：
- 用模块 RVA 锚点读取 `assembly` 向量、image、class cache、已初始化 `Il2CppClass` 与内联 `FieldInfo`（精确偏移见 `docs/02` 第 4 节）。
- 按字段名与签名（`field_count`、`FieldInfo.type`、`offset` 范围、`FieldInfo.parent`）解析目标类并核对运行时字段偏移；生成带验证时间的内存布局表。
- 不直接在运行时 `s_GlobalMetadata` 字符串池裸读未访问过的加密字符串；只读 `Il2CppClass.name`、`FieldInfo.name` 的已解码 C 字符串。
- 自定义容器适配器分开实现：`List<T>`、`FixedDataList<T>`、`LinkedHashMap<K,V>`、`TKDictionary<K,V>`。每个适配器必须验证长度/容量、元素步长、最大节点数、环检测和并发变化（首尾 key/指针摘要一致性）。

### 3.3 领域模型 `game::GameSnapshot`（替代扁平草案）

原 `docs/00` 的扁平 `level/gold/hp/stage + visibleOthers` 与 `counter::Snapshot` 双轨并存会产生转换歧义，统一为单一快照加显式适配视图：

```cpp
enum class EvidenceSource { MemoryLogic, MemoryUI, StaticConfig, Vision, Inferred };
struct EvidenceMeta {
    EvidenceSource source;
    uint64_t observedAtMs;     // steady_clock 毫秒
    uint32_t ttlMs;            // 有效期，过期不再用于自动化
    float confidence;          // 0..1
};

struct PoolKeyTag {};          // 跨星级的卡池实体键（由已验证 IdCatalog 映射）
struct UnitTemplateTag {};     // 具体 definitionId（可能含星级/形态编码）

struct UnitInstance {
    uint64_t instanceUid;      // 对象地址/实例 ID 组合的当轮稳定标识，用于去重
    int64_t definitionId;      // 原始客户端 definition ID
    int64_t poolKey;           // 规范卡池键；映射未确认时 poolKey=0
    uint32_t kind;             // PoolChampion / ShopOffer / Summon / Clone / Mirror / Unknown
    int star, hp, maxHp, mana, maxMana;
    int row, col;              // 逻辑棋盘格；无效时为 -1
    std::vector<int64_t> itemIds;
    std::vector<int32_t> traitIds;
    bool belongsToBench, belongsToBoard;
};

struct ShopSlot {
    int index;
    bool occupied, sold, lockFlag, shopLocked;
    int64_t definitionId, poolKey;
    int star, cost;            // cost 为实际读到的价格，未知则 cost=-1，不用 tier 冒充
    uint64_t offerToken;       // 商店刷新指纹 + 槽内容摘要，防刷新后同 ID 误点
};

struct PlayerState {
    int32_t playerId, chairId;
    bool alive, isLocal, isMirror;
    int hp, level, exp, gold, unitCap, benchCapacity;
    int streakEstimate;        // source=Inferred 时标置信度
    uint64_t lastScoutedAtMs;  // 该对手棋盘最后观测时间，未侦查为 0
    std::vector<UnitInstance> board, bench;
};

struct GameSnapshot {
    uint64_t localSeq;         // 本地发布序号（每次发布递增）
    uint64_t processEpoch;     // PID/CR3/主模块基址变化递增
    uint64_t matchEpoch;       // battleId/roomId/场景根变化递增
    uint64_t shopRevision;     // 本地商店语义指纹变化递增（非服务器事务号）
    uint64_t capturedAtMs, snapshotHash;
    bool validForRead, validForAuto; // 关键字段全读到且锚点一致 / 所有自动前置满足
    LayoutEvidence layout;     // 见下方坐标契约
    RulesetRef ruleset;        // season/setId/mode/version/configHash
    Phase phase;               // Planning/Combat/Carousel/PvE/AugmentSelect/Transition/Unknown
    uint64_t phaseRemainingMs; bool shopLocked;
    int gold, level, exp, hp, xpToNextLevel, refreshCost;
    int unitCap, unitCount, benchCapacity;
    std::vector<ShopSlot> shop;
    std::vector<UnitInstance> ownBoard, ownBench;
    std::vector<int64_t> ownedAugmentIds;
    std::vector<PlayerState> players; // 本地 playerId + 各对手独立 PlayerState，带 lastScoutedAt
};
```

`LayoutEvidence` 必须落地为具体 C++ 结构：`clientScreenRect`（虚拟桌面物理像素矩形）、`backbufferSize`、`dpiScale`、`windowMode`、`foregroundAndUnoccluded`、`layoutRevision`、`source`（固定参考分辨率+CanvasScaler 换算 / UI 锚点 / CV 校验）、`slotRects[5]`、`refreshButtonRect`、`lockButtonRect`、`verifiedAtMs`、`confidence`。不定义结构就无法测试“坐标漂移”。

### 3.4 卡池与计数层 `counter`

- 由唯一的纯适配函数 `toCounterView(const GameSnapshot&, const Ruleset&, const IdCatalog&) -> Expected<CounterView, Error>` 生成输入，过滤非池实体、镜像体、过期对手快照并处理去重。
- 输出 `PoolEstimate { copiesLower, copiesUpper, coverageRatio, assumptions, valid }`，不返回看似精确的单一整数；概率未知、费用概率未定义与概率为 0 严格分开（`Unavailable` / `Unreachable` / `Available(p)`）。
- 详细现有代码缺陷与修正公式见 `docs/04` 第 1 节。

### 3.5 策略与规划层 `strategy` / `planner`

输出两级对象：
- `Advice`：面向人的可解释建议，包含 `kind`（Buy/Roll/Level/CombineItem/EquipItem/PickAugment/PositionHint）、目标、评分分解、成本（含机会成本与利息影响）、收益区间、置信度和中文理由。
- `ActionPlan`：仅对允许自动化的 `kind` 生成，包含 `preconditions`（快照过期时间、阶段、模态阻塞、`offerToken`、焦点/窗口状态）、`steps`（移动到安全空白路径/点击/拖拽，分段可中断）、`postconditions`、`timeoutMs`、`compensation`（失败只清理按键状态并冻结，不盲目重发）。

不可逆或高代价动作（出售棋子、装备重铸、复制器/特殊消耗品使用）在默认路线图中**只产生 `Advice`**，不进入自动执行白名单。

### 3.6 输入 `input` 与绘制 `ui`

- `InputBackend`：原语只含相对移动、绝对桌面像素移动、按钮 Down/Up、滚轮与键位 Down/Up。上层不使用未经本封装坐标语义验证的 `CvmInputMouseMoveSmooth` 黑盒轨迹；自己实现固定随机种子可回放、可被急停立即中止的分段轨迹，避开 tooltip 与其他商店按钮走廊，终点落在非交互边缘/安全点击点，动作后可选移回预验证空白停放点。
- 坐标系统一：内部全部使用**物理像素、虚拟桌面坐标系**；`PerMonitorV2` 应用清单；只有唯一一个转换函数负责把桌面坐标转成 `CvmInputMouseMoveAbs` 所需的入参（并先按 `docs/03` 验证其多显示器标志行为，未验证前只支持已验收的主屏/无边框固定模式）。每次窗口移动/分辨率/DPI 改变使 `layoutRevision` 递增并冻结自动化。
- 窗口与遮挡策略不再自相矛盾地写“绝不查任何窗口却保证窗口移动准确”：只支持**预验证的无边框全屏固定模式**作为首个自动版本，或在启动标定一次目标主窗口句柄并缓存校验（不做循环窗口枚举扫描）。最小化、失焦、前台不是游戏、被其他窗口遮挡时输入立即禁止。
- **自输入与用户输入区分**：工具维护自己已发出的 down/up 序列与时间窗口，并通过 Raw Input 设备来源或明确接管热键区分用户物理接管，防止自动点击被自己的钩子当成“用户接管”而误急停。
- `OverlayBackend` 有两个候选实现：SDK DWM 合成后端（需接受其对 DWM/COM 的接管风险，单独过 G4 稳定性门）和普通用户态透明置顶可穿透窗口后端（无窗口 DWM hook，但存在窗口/进程驻留面）。通过同一绘制抽象切换，不在架构里预设某一个天然更隐蔽。SDK 公开原语无图片纹理接口，首版采用费用色条 + 星级圆点 + 文字数值的紧凑几何卡片。

## 4. 近似一致性模型（替代不存在的游戏侧原子 generation）

游戏未证实存在一个所有商店、金币、棋盘字段同步递增的单调根代际。使用如下工程近似：

1. 一轮采集在限定时间预算内完成（初值目标 `<80ms`，超出则标 `ReadStale`），优先一次读连续结构块或 scatter 批量读。
2. 稳定化检查：读关键根/阶段字段 → 读商店与金币块 → 复读关键根/商店摘要。要求进程身份、根指针、商店 `semanticHash` 在短间隔（例如 30–100ms，实测定参）内一致才发布 `validForAuto=true`。最多重试 2 次，仍不稳定返回只读展示快照且 `validForAuto=false`。
3. 可交互判据：阶段为允许准备操作阶段、无模态弹窗/结算/断线遮罩、窗口在前台无遮挡、商店锁与策略条件匹配、布局未变、快照 `age <= maxAgeMs`（初值 500ms）。
4. 执行前最后微预检：输入线程在鼠标 Down 前用 1–2 次小批量读复核该槽 `offerToken`、可用性、金币、阶段和窗口状态，预检到 Down 发出超过预算（例如 30ms，实测校准）即放弃。
5. **单在途动作原则**：任何时刻最多一个未完成的买牌或刷新动作。鼠标 Down 和 Up 在队列中成对保证清理，急停时若正处于按下状态必须补一次释放并立即停后续输入。
6. 后置条件与歧义冻结：
   - 买牌确认：超时窗口（按实测网络延迟定，如 0.5–2s）内槽位变为不可用/空且金币扣减符合（排除同时刻利息收入窗口则等待收入稳定），备战席/棋盘数量或合并符合预期。禁止仅凭“槽 ID 变了”确认（可能恰好刷新）。
   - 刷新确认：不能只看五张牌 ID 变化（服务器可能刷出完全相同的五张）。联合扣费（排除同窗口金币收入）、阶段内刷新计数/冷却字段（若可读到）或至少金币扣除与商店内部对象更新证据；无法确认就冻结等人工看屏。
   - 任一 epoch 变化、结果自相矛盾、窗口变化、连续读失败或超时：清队列、关闭自动、回 `Paused`/只读，**从不自动补发一次**。

## 5. 应用状态机与急停

```text
Detached
  -> DriverValidated         驱动后端初始化/卸载基线已过，但尚未读游戏
  -> Validating              绑定进程、核对 CR3/模块/运行时类锚点
  -> ReadOnly                周期快照成功，counter 可用
  -> Advising                建议层可用（默认最高日常模式，不自动发游戏输入）
  -> AssistArmed             用户显式确认某条建议（单次或短时授权）
  -> AutoArmed(moduleMask)   每个自动子模块独立开关，前置条件全部满足
  -> Paused(reason)          状态过期/阶段不符/用户接管/输入自检异常/驱动租约预警
  -> Stopping                清队列、释放按键、关 overlay、恢复绘制资源、两阶段卸载驱动
```

- 急停路径独立于游戏内存读取：热键监听线程写 `std::atomic<bool> panic` 并用 Win32 事件通知输入/主线程；输入循环在每次移动步和 Down/Up 前检查，不等待游戏快照锁或卡住的读取请求。
- SDK 云租约/驱动状态监控：发现驱动进入清理、断连或租约接近到期阈值时，先切 `Stopping`/`Paused` 并等待输入队列清空后再执行驱动卸载/关闭，避免 DWM 渲染回调或输入设备栈在驱动卸载中途引用已释放资源。

## 6. 构建形态与链接审计

| 构建 | 用途 | 链接约束 |
| --- | --- | --- |
| `jcc_core_read`（新拆分） | 纯只读接口 + 领域逻辑 + 容器读取 | 不含 `write`/`writePhysical`；mock 移到测试专用库 |
| `jcc` 正式版 | 记牌、建议、可选受控输入/overlay | 生产后端按需链接；`/MAP` 验证 SDK 研究对象文件未拉入；嵌入 `requireAdministrator`（若驱动需要）与 `PerMonitorV2` 清单 |
| `jcc_probe` 诊断版 | 环境/模块/定点只读诊断 | 返回码正确反映失败；不链接输入/EPT；做字符串与导入门禁 |
| `jcc_research` 独立研究版 | 元数据实验、布局观测、受控断点/HC 仿真 | 只供研究环境；不与日常正式二进制混用 |
| 测试程序 | 离线夹具、故障注入、回放、概率验证 | 链 `jcc_core_read` 与测试 mock，不链真实 SDK |

原评审时发现的问题与 2026-12-24 修复后实测状态（保留原证据与结论对照，详见 `docs/03`、`docs/04`、`docs/05` 与 `docs/07` 最新里程碑）：
- **原评审问题**：旧 `build/jcc_probe.exe` 和 `jcc_selftest.exe` 导入表含 `ReadProcessMemory`、`WriteProcessMemory`、`DeviceIoControl` 等，且 `jcc_probe.exe` 含 `avgSP_Avar`、`g_CiOptions` 字符串——证明“代码里不调用就不会被链入”的假设不成立。**已修复**：`jcc_core_read`/`jcc_counter`/`jcc_app_lib` 物理排除 `drv_sdk`/`drv_mock`，mock 移到 `tests/mock_read_backend.h`，旧可写 `Driver` 隔离在无人链接的 `jcc_sdk_research`；`jcc_probe` 重写为窄 `IReadBackend`（`--mock` 用 `VirtualQuery`+`memcpy` 本进程只读）。2026-12-24 主 `build/jcc_probe.exe` 实测**仅导入 `KERNEL32.dll`（138 个函数）**，`RPM/WPM/DeviceIoControl/OpenProcess` 导入与字符串、`avgSP_Avar`/`g_CiOptions`、URL 均为 **0**。`jcc` 正式版导入表与 `/MAP` 门禁由 `tools/audit_binary.py`（CTest `audit_production_binaries`）统一执行。
- **原评审问题**：`CMAKE_MSVC_RUNTIME_LIBRARY` 写成 `MultiThreaded$<$<CONFIG:Debug>:Debug>` 导致 Debug `/MTd` 与 SDK `/MT` `LNK2038`。**已修复**：固定为 `MultiThreaded`（全配置 `/MT`），实测 Debug 配置链接 `jcc_drv_host`（链 `DEV_TAO_CLIENT_LIB.lib`）成功、无 `LNK2038`。
- **原评审问题**：旧 `tools/probe.cpp` 在 `--mock --name nonexistent.exe` 时忽略名字 attach 自身，`--read` 失败返回 0，并支持 `--key` argv 传密。**已修复**：`--mock --name` 不匹配返回 1、`--read` 失败返回 1（参数非法返回 2）、`--key` 一律拒绝返回 2 且不回显其值；5 个 CTest `probe_*` 回归测试已加入并全通过。
