# game 模块（已实现：正式只读对局绑定）

负责通过窄只读接口 `drv::IReadBackend` 把已验证的内存平面（逻辑容器 `CSoGame`/`CPlayer`/`CTAC_HeroPool` 与可选 PC UI 平面 `CoinInfoView`/`HeroShopSlotItemProxy`）转换成统一的领域 `GameSnapshot`。本模块**不含任何写内存、远程调用 `il2cpp_*`、注入或输入代码**。

## 文件组成

- `snapshot_types.h`：领域结构（`GameSnapshot`、`ShopSlot`、`UnitInstance`、阶段 `Phase` 映射、枚举字符串转换）。
  - `Phase` 以实测 `ChessTurnStateEnum` 映射：`3 -> Planning`（备战）、`2 -> Carousel`（选秀）、`6/7/8/1012 -> Combat`、`12 -> Settlement`（`TURN_USER_OUT`）、`13 -> PostGame`（`GAME_END`）。
- `game_reader.h` / `game_reader.cpp`：`GameReader`（实现 `ISnapshotSource`），核心只读绑定逻辑。
- `snapshot_json.cpp`：`GameSnapshot` 的无损 JSON 序列化/反序列化（`schema=1`，`uint64` 精确十进制输出，`kind` 等枚举附带字符串），供 `--json` 导出与 `--replay` 回放使用。
- `counter_adapter.h` / `counter_adapter.cpp`：`GameSnapshot` 到 `counter::Snapshot` / 实时池占用计数的纯转换（不含策略）。

## 已落地的关键不变量

- **身份与根链（O(1) 静态快链 + 有界 BFS 兜底）**：`bindProcess` 校验目标进程 `StartTime`/PID（及后端提供的 CR3）；每轮快照复核进程身份、根对象类子类关系、`PlayerMgr` 与 `CSoGame` 双向回指、`_mySeatId` 与本地 `CPlayer` 的 `i8ChairId` 匹配。根发现先过 `rootRediscoverCooldownMs` 冷却门（冷却内严格 **0 内存 IO**），随后优先尝试静态单例快链（主链 `LockStepCoroutineAdapter.ms_instance` → `_World` → `CSoGame`，备用 `ChessModelManager` / `TeamLeaderSoGame` / `SkillCalculator` 链；静态槽地址取声明类 `static_fields`，继承自泛型基类的 `ms_instance` 亦可正确解析），候选全部走与 BFS 完全相同的 `tryVerifyCandidates` 严格根门验证；快链失败再回退有界 BFS（受 `rootDiscoveryMaxObjects` 与 `rootDiscoveryTimeBudgetMs` 限制）。命中后缓存根 VA。
- **类与字段元数据缓存**：类缓存、`FieldInfo` 按声明类解析（含继承静态字段的声明类 `static_fields`）、泛型 `FieldInfo` 从实例实际 `klass` 的泛型参数解析；元数据缓存进程生命周期内复用，不随对局切换清空。
- **镜像与非池隔离**：玩家列表只取 `PlayerMgr.m_vecPlayer` 主表，`m_mirroPlayer` 单独计数到 `mirrorPlayerCount` 并排除出池消耗统计；单位区分 `PoolChampion / ShopOffer / Summon / Clone / Mirror`。
- **外部算法解密（fail-closed）**：`plain = trunc((enc ^ X) / M) - 1`，`M`/`X` 每局从密钥对象动态读取并缓存；严格校验整除余数为 0（等级/经验/生命/金币）且 `m_iMoney` 解密值等于 `m_iFakeMoney` 镜像。`M==0`、余数非零或镜像不等时 `cryptoOk=false`，`validForRead=false`。
- **sceneEpoch 生命周期**：`turnState==13`（`GAME_END`）、根结构失效、`matchKey` 改变、`CSoGame` 被释放复用（回指/座位关系破坏）时调用 `invalidateMatchRoots`：`sceneEpoch` 恰好 +1，立即清空缓存的对局根 VA、`keyObj` 缓存和场景级 UI VA，保留类/字段元数据缓存。`turnState==12`（`TURN_USER_OUT`）按 `Settlement` 阶段保留只读观察（`validForAuto=false`）不立即失效。注意 `snapshot_types.h` 的 `isMatchEndTurnState` 内联 helper 把 12 也算结束，但 `GameReader` 失效逻辑并未调用它。
- **双读一致性**：只比较商店语义内容（槽位、`confID`/`poolKey`/`entityId` 等）、金币与等级及根指针，**绝不混入 `turnState`**（避免回合切换边界误判不稳）。`stabilizeGapMs`（默认 40ms）间隔重读，超限降级。
- **公共池计数口径**：以 `CTAC_HeroPool` 节点 `m_iCount` 为主平面，**不再重复扣减商店槽 `iLeftCount`**；池树按 `poolRefreshMs`（默认 1000ms）低频刷新，商店变化/场景变化/进入备战环节时强制刷新。
- **UI 第二平面对照**：可选读取 `CoinInfoView` 金币 `Il2CppString` 与 `HeroRoot`（`Index`/`MoneyText`/`NameText`/`lock`）做交叉核验。UI 金币缺失或不一致不影响 `validForRead`（镜像与余数正确时），但 `requireUiGoldForAuto=true` 时会拉低 `validForAuto`。
- **自动资格硬关闭**：`GameReaderConfig::enableAutoEligibility` 默认 `false`，此构建下 `validForAuto` 恒为 `false`。日常 Observe/Advise 只看 `validForRead`。

## 稳态读取预算（离线合成全链夹具实测）

稳态 `captureOnce(false)` 只沿缓存根链读取小块并合并 scatter（双读开启、`stabilizeGapMs=2ms` 测试参数）：

- `tickBytesRequested = 8553` 字节（约 8.35 KiB，含 UI 平面）
- `maxItemBytes = 1256` 字节（单块均小于 2 KiB）
- `tickReadCalls = 0`（全部走批量 scatter），`tickScatterCalls = 23`
- 夹具内耗时约 **3ms**（双读间隔改用 `CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` 精确睡眠，不再被 Windows 默认 15.625ms 计时器量化放大）。

离线测试（`tests/game_test.cpp`）共 **613 项断言全过**，覆盖身份/CR3/StartTime、静态快链（继承 `ms_instance` 可达、<128KB 无 BFS 512KB 扫描证明、假候选严格门拒绝、断链回退）、BFS 根发现与缓存根校验、镜像隔离、外部解密余数与镜像 fail-closed、`M/X` 换局轮换与 `keyObj` 迁移重试、`CSoGame` 复用与 `sceneEpoch` 失效、UI 冲突、冷却期零 IO、JSON 无损往返与 S20 真实规则集集成。

## 真机验证状态与延迟口径

- 宿主客户端 `HostClientReadBackend` 对真实内核驱动 + 自派生测试进程已验证：200 KB 严格读逐字节一致（走文件版 `rscatter`）与小批量内联 `rscatter_hex` 部分失败隔离（见 `docs/audits/host-cpp-backend-live-smoke-20261224.json`）。在中等完整性级别（模拟普通用户非提升终端）下同样通过，事件唤醒正常。
- 宿主文件队列延迟（最终宿主 PID `19760`）：`HostClientReadBackend` 单次 `readScatter` 平均 **2.25ms**（原 31.14ms），`processIdentity` 平均 **1.34ms**（原 61.80ms）。按稳态 23 次 scatter + 默认 `stabilizeGapMs=40ms` 估算，真机一轮双读 `captureOnce` 约 **95ms** 量级，满足 200ms 轮询节奏（实际对局内数值需开局实测）。
- 对真实游戏对局进程的 `GameReader` 端到端读取、PC UI `GoldInfo`/`HeroRoot` 实抓与买牌联动，需在用户进入对局后运行 `jcc --once` / `jcc --observe-buy` 验证（命令见根目录 `NEXT_SESSION.md` 顶部交接节与 `src/app/README.md`）。
