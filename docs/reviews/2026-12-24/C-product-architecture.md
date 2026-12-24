# C 产品能力与领域架构设计审查

> 审查人：子代理 C（重启精简版）  
> 日期：2026-12-23  
> 范围：只读审查 `docs/00-07`、`src/counter/*`、`src/auto/*`、`data/sets/README.md`、`tests/countertest.cpp`，并核对 `CMakeLists.txt`、`src/{app,game,il2cpp,input,ui,mem,drv}` 契约与本机静态缓存。除本报告外未修改源码或主文档。  
> 验证状态：文档/源码/缓存静态核验完成；离线 `jcc_selftest.exe` 17 项、`jcc_countertest.exe` 42 项当前均通过（其中 2 项断言把已知缺陷当预期）；真实对局运行时字段、初始卡池数与真实等级概率仍为**未验证**。  
> 并发修订说明：本审查期间 `docs/05-runbook.md` 与 `docs/06-decisions.md` 被并行任务修订；本报告已完成二次读取并对齐新版 ADR-005/006/007/011–017 与 `L0–L3` 门禁。`src/counter`、`src/auto`、`tests/countertest.cpp` 初末两次核对字节数与修改时间均未变。

## 0. 结论摘要与证据口径

**总体判断**：仓库当前不是“完整自走棋辅助”，而是驱动/内存读取底座 + 合成数据卡池计数器 + 单槽买牌选择器 + 里程碑文档。`src/game`、`src/il2cpp`、`src/input`、`src/ui`、`src/app` 仅有 README 规划；真实商店根对象、运行时元数据、棋盘实体绑定、输入执行器、Overlay 主程序均未实现。现有 `counter::Pool` 与 `pick::Picker` 存在多处确定性错误，且静态缓存揭示当前 S20 模式包含 **4 星单位定义、星级前缀 ID、非线性出售价格和消耗品道具**，直接冲击“1～3 星等效折算、championId 唯一、价格等于 tier”三个隐含前提。

### 0.1 优先级口径

| 级别 | 定义 | 放行约束 |
| --- | --- | --- |
| P0 | 会导致错误计数、错误购买、跨赛季污染、过期状态点击或不可逆误操作 | 未修复前禁止进入任何自动执行；M0 必须清零 |
| P1 | 使核心记牌、经济、阵容、对手或执行契约不可靠，但可在建议层降级隔离 | 对应功能模块上线前关闭；核心闭环前必须修复 |
| P2 | 健壮性、交互、可维护性或边界体验问题 | 进入对应里程碑前补齐测试与契约 |

### 0.2 当前实现能力盘点

| 子系统 | 当前代码状态 | 已验证证据 | 主要缺口 |
| --- | --- | --- | --- |
| `drv` / `mem` | `Driver` 抽象、SDK/mock 后端、`Mem` 标量/指针链/IL2CPP 容器/AOB | `jcc_selftest` mock 通过；仅 L0 离线验证，L1 驱动准入未做 | 无区域枚举；`readOr` 不宜用于关键字段；生产需按 ADR-007 收窄为 `IReadBackend`（无 `write/writePhysical`）；B2 DEV_TAO_VM 含 BYOVD/`g_CiOptions`/云鉴权/24h 租约/hypervisor 依赖待准入审计（ADR-012） |
| `il2cpp` | 仅 README | 磁盘 `global-metadata.dat` 为 8 字节占位；新 ADR-004 记录壳加载器与保护节区（`TPShell64`/`.tvm0`/`.Sgxm0` 等）证据 | 运行时类型布局与根对象均未完成；原 ADR-004“仅靠磁盘静态 xref”已 `Superseded`，按 ADR-011 改多主路并行 |
| `game` | 仅 README | 无 `GameState` C++ 定义（仅 `docs/00` 草案） | 场景代际、对象绑定、棋盘/备战席/装备/对手/阶段全未实现 |
| `counter` | `Pool`：文本表、按星级折算计数、单槽/整店概率、期望刷新 | `countertest` 通过，但覆盖的是简化独立模型 | 无 PoolEstimate 区间、无来源证据、概率表静默回退、跨表残留、无放回模型缺失 |
| `auto`（拿牌） | `Picker`：wishlist 包含过滤、`goldFloor`、等效 9 上限、1 星合并判断 | 离线测试通过，但测试断言左槽优先 | 不读 slot 锁定/售出/真实价格，无阶段上限、延迟、代际、商店锁语义 |
| `auto`（D 牌/经济/阵容/站位/装备/选秀/海克斯） | 无代码 | `docs/04` 仅有文字规格 | 领域模型与策略全部缺失 |
| `input` / `ui` / `app` | 仅 README | 无 executor、绘制封装、状态机实现；新 ADR-006 静态库证据显示 SDK `CvmDrawInit` 会修改 `dwm.exe`（交换链/COM vtable、module stomping、EPT cloak、hook `dxgi.dll`），且只有几何与文字图元、无图片图元（每帧上限 3072/直推 640） | `ActionIntent` 类型、队列、急停、OverlayBackend 双路线评估、热键、DPI、回放均未落地 |

## 1. 缺陷清单（核心表）

> 下表先给出完整核心索引；第 1.1 节补充触发输入、精确推演与修正规则。行号以本次审查读取的文件版本为准。

| ID | 优先级 | 文件 / 函数 | 缺陷摘要 | 修正要点 |
| --- | --- | --- | --- | --- |
| D01 | P0 | `src/auto/picker.cpp:30-47` `Picker::decide` | 按商店槽位从左到右返回第一个可买项，忽略 `wishlist` 顺序；`tests/countertest.cpp:146` 反而断言该行为 | 遍历 `wishlist` 优先级（或显式策略键排序），对每个目标选合法槽；排序稳定且可解释 |
| D02 | P0 | `src/auto/picker.cpp:42`、`picker.h:12` | `heldCopies >= 9` 把“9 等效张”直接等同“已有 3 星实例”；在单次直接合成、非自动/锁定合成、跨形态或 4 星模式下误判目标达成 | 用按星级分布的“合并闭包”与“已存在目标星级实例”区分判断，替代单一等效阈值 |
| D03 | P0 | `src/auto/picker.cpp:19-28` `merges` | 只数两个 1 星；漏掉两个 2 星+商店 2 星合 3 星、连锁合并、备战席净释放与人口占用 | 模拟购买后落位和合并闭包，计算 `netUnitDelta` / 是否立即减少占用槽位，并按客户端规则校验满席可买性 |
| D04 | P0 | `src/auto/picker.cpp:41`、`pool.h:20` | 假定购买价 `shopCost == tier`；缓存 `sellPrice` 与 `price` 大量不等且特殊单位出售价值非标准 | `Champion` 拆出 `costTier` 与 `shopPrice`（及来源）；买卖分别使用权威价格字段，价格未知拒绝自动买 |
| D05 | P0 | `src/counter/pool.h:29-35` `copiesForStar` | 代码实际 `star=4→27`、`star>=5→81`、`star<=1→1`，与头注释“1..5 之外算 1”矛盾；与 `docs/04`/`data/sets/README.md` 的“特殊星级先扩展模型”冲突 | 将“商店抽取消耗”“单位合成所需数量”“出售返还”拆成显式规则表；未知星级返回错误/未知而非折算 1 |
| D06 | P0 | `src/counter/pool.cpp:164-171` `shopChance` / `refreshesToHit` | `1-(1-p)^slots` 假定槽位独立；`1/shopChance` 忽略刷新间买牌、池变化、利息机会成本和有限预算 | 用“费用档选择 + 档内无放回”精确组合模型；期望值用有限预算/吸收状态 DP，输出区间和模型假设 |
| D07 | P0 | `src/counter/pool.cpp:25-48,82-97` `setChampions` / `loadTable` / `setOdds` | `setChampions` 不清 `odds_`/`oddsDefined_`；`loadTable` 边解析边 `setOdds`，后续行或英雄表失败时旧对象已被部分改写 | 暂存临时 `champions + odds` 全部校验通过后一次性原子提交；切表清空概率，缺失概率标记未定义 |
| D08 | P0 | `src/counter/pool.cpp:43-48,137-144` `setOdds` / `oddsForLevel` | 未定义等级静默向下取最近已定义等级（可退到 1 级全 1 费）；低于所有已定义等级返回全 0 导致假“永不出”；接受负数/NaN/Inf、不校验总和；硬编码 1..11 级 | `level -> odds` 精确查找，未定义返回 `OddsUnavailable`；校验有限、非负、总和容差；费用档与等级表由数据驱动 |
| D09 | P0 | `src/auto/picker.h:14-28` vs `docs/04-features.md:31-49` | 配置仅有 `wishlist/goldFloor`，缺 `allowTwoStarMerge/respectShopLock/maxActionsPerStage/reactionDelayMs`；输入 `Snapshot` 无 `sold/shopCost/snapshotSeq/offerToken/stageActions`；`respectShopLock` 文档语义自相矛盾；只返回槽下标，刷新后同槽又出同名卡时旧意图无法区分新旧报价（ADR-015） | 统一 `AutoPickConfig`、使用带 `ShopSlot` 的决策输入；明确 lock 只约束刷新还是同时禁买；动作绑定本地 `snapshotSeq` 与 `offerToken`（含刷新计数/阶段/槽位/语义摘要），过期返回 Hold |
| D10 | P0 | `pool.h:18,25` + 静态缓存 `chess.js` | 把 `championId` 当唯一卡池键；本机 `chess.js` 475 行实际覆盖 1～4 星 ID（如 `11550/21550/31550/41550`）与变体，仅 96 个唯一名称、119 个 1 星 ID | 引入 `DefinitionId`（具体星级/形态行）与 `PoolKey`（共享卡池英雄/形态键）双层映射；池消耗由实体规则给出 |
| D11 | P0 | `src/counter/pool.cpp:100-135` `recount` / `remaining` | 未知 ID 计入 `seen_` 却不计入 `tierSeen_`，抬高同费用已知牌占比；召唤物/复制体/纹章魔像可能被误扣共享池；`max(0,…)` 掩盖超额计数；`ownShop` 回流时点未建模 | 每个 `UnitRef` 显式带 `poolContribution`、`ownerId`、`instanceUid`、`kind`；不变量异常进 `Degraded`；分别建“当前可见占用”和“服务器剩余区间” |
| D12 | P0 | `src/counter/pool.h:39-44` `Snapshot::others` | `others` 为无归属扁平数组，无对手 `PlayerId`、`lastSeenMs`、TTL、淘汰时间与去重 ID；陈旧站位与已淘汰单位持续扣池，或淘汰回流被重复计算 | 改为 `map<PlayerId, PlayerBoardSnapshot>`，保存采集时间与 TTL；池占用从“当前有效持有集合”重算，淘汰只移除一次占用并处理确认区间 |
| D13 | P1 | `src/counter/pool.cpp:127-161` | `remaining` 返回伪精确整数、无覆盖度/区间；抽空费用档直接重归一化是未核验规则；`refreshesToHit` 在概率未知与概率为 0 时都倾向给 `inf` | 区分 `Unavailable / Unreachable / PositiveProbability`；`PoolEstimate` 输出 `[lower,upper]` 与假设标签，重归一化规则配置化并核验 |
| D14 | P1 | `src/counter/pool.cpp:14-33,74-93` 表校验 | 允许 `id<=0`（`id=0` 与空槽哨兵冲突）、空英雄表、空名称、`odds` 行多余尾参；`tierPool` 用 `int` 累加可溢出；表文件无 `season/version/sourceHash` 绑定 | 拒绝 `id<=0` 与重复/空表，校验行尾与整数范围（`int64`/`size_t` 饱和检查）；manifest 绑定赛季、客户端版本、源哈希，失败整体不生效 |
| D15 | P1 | `docs/00-architecture.md:58-73`、`src/mem/mem.h:57-60` | `GameState` 草案仍是扁平 `level/gold/hp/stage` + 无归属 `visibleOthers`，与 `counter::Snapshot` 双模型无转换契约；`ShopSlot` 未定义；假定游戏存在可直接读的单调“根代际”（ADR-015 指出未证实）；`Mem::readOr` 失败返回默认值易被当成真实 0 | 采用第 3 节分层聚合模型与证据；必需字段读失败整轮失败；以本地 `snapshotSeq/sceneEpoch` + 关键字段两轮 `semanticHash` 一致做冻结校验，动作绑定 `offerToken`；规定 `GameSnapshot -> counter` 显式适配器 |

### 1.1 触发反例、推导与修正规则

| ID | 最小触发反例（基于当前代码可直接推演） | 当前输出 / 后果 | 修正公式或规则 |
| --- | --- | --- | --- |
| D01 | `wishlist={201,101}`，商店 `[101,0,0,201,0]`，`gold=5, goldFloor=0, benchFree=1` | 返回槽 `0`（101），而非愿望清单第一位的 201。现有测试 145–150 行只测了左槽优先和金币过滤，从未覆盖“第一个愿望项在右侧且可买” | 先按 `wishlist` 下标升序遍历目标英雄，再在每个英雄的可买槽中选优；无显式 wishlist 时按配置权重 `(mergeValue, cost)` 排序。合并愿望项与策略权重排序需指定唯一优先级函数，保证同输入同输出 |
| D02 | 输入背景中的“2 星+3 个 1 星”按 `copiesForStar` 实际为 `3+3=6`，不是 9；9 等效的组合应为 `2×2星+3×1星`、`1×2星+6×1星` 或 `9×1星`（其 `n1` 必为 3 的倍数）。在标准自动 3 合 1 且全部可参与合成时它们做**闭包**合并最终都会得到 1 个 3 星；但“单次直接合成”并不成立。给出严格非合并的 9 等反例：**2 个锁定/不可参与合成的 2 星 + 3 个未锁定 1 星**（锁定者不可互合），未锁定闭包只把 3 个 1 星合成第 3 个 2 星，最终是 3 个 2 星、**0 个 3 星实例**，总等效却恰为 9。跨不可互合形态共用计数键时同理；且已有一个 3 星后再持 2 张，代码也无法区分“目标星级已达成”与“还差几张到下一个目标” | `heldCopies` 只输出标量总和，丢失星级分布与锁定/互合约束；`>=9` 无法表达 `targetStar`（如目标只追 2 星或模式目标为 4 星） | 用带锁定标记的星级计数向量表达持有量；`mergeClosure` 只对允许互合的子集循环执行 `while counts[s] >= mergeArity(s): counts[s] -= arity; counts[s+1]++`。分开两个谓词：`hasTargetStar = exists u: u.poolKey==k && u.star>=targetStar`（目标达成）与 `deltaAfterBuy = simulateMerge(owned + bought)`（本次购买收益） |
| D03 | 反例 A（纯单测可直接构造）：`ownBoard` 有 2 个 `star=2` 的 X，`snap.ownShop` 放入 `UnitRef{id, star=2}`（当前 `UnitRef.star` 不限制为 1），`merges` 因只统计 `unit.star==1` 返回 `false`；若规则允许特殊 2 星商品成交，满备战席本可立即合 3 星却被跳过。反例 B（普通 1 星商店即可触发）：拥有 `1 个 2 星 + 2 个 1 星`（占 3 格），买 1 个 1 星后三个 1 星合成第二个 2 星，最终为 `2 个 2 星`（占 2 格）——净释放 1 格，但当前 `merges` 因旧 1 星只有 2 个返回 `false`，在 `benchFree=0` 时直接拒绝 | 能释放备战席/连锁升星的购买被拒绝；只看两个旧 1 星而漏算净槽位变化 | 购买前把商店槽映射为实际落位星级 `boughtStar`（通常 1 星，特殊商品以数据为准），加入对应容器后执行 `mergeClosure`，再计算 `netFreedSlots = preUnitCount - postUnitCount`（含本次新买单位，需 `>=1` 才算净腾位）。另用真机确认“备战席满时立即合成购买”是否允许直接成交；若客户端要求先存在 1 个空格，则写入前置条件 |
| D04 | 构造 `Champion{tier=5}` 但实际商店售价 `shopCost=7`（缓存中 10 个非召唤 1 星特殊单位 `price=5, sellPrice=7`，而所有行 `buyPrice="0"`，说明 `price` 是费用档而非已核验购买价），玩家 `gold=6, goldFloor=0` | `gold - tier = 1 >= 0` 判定可买，实际金币不足；若 `shopCost` 更小又会低估购买能力 | `Champion` 增加 `shopCost`（可选值 + `Evidence`）与 `sellValue` 分离；购买前置条件为 `shopCost.known && gold - shopCost.value >= goldFloor && gold - shopCost.value >= 0`。`sellValue` 绝不参与卡池等效折算 |
| D05 | 直接调用 `copiesForStar(s)`：`s=1→1, s=2→3, s=3→9, s=4→27, s=5→81, s=6→81, s=0→1, s=-1→1` | 与 `pool.h:30` 注释“outside 1..5 count as 1”不符；`star=5` 静默给 81 而非报错；`docs/04:20` 只定义 1/3/9。本机缓存却真实存在 `4xxxx` 四星行（如 `41550` HP 3276、`sellPrice=27`），说明 4 星不能仅当异常输入忽略，但也不能未核验就硬编码 27 | 拆分三个函数：`poolCopiesConsumed(unitKind, poolKey, star, rules)`（抽离共享池多少张）、`mergeArity(star, rules)`（合成需要几个同级单位）、`sellGold(...)`（卖价）。`star` 不在规则表内返回 `std::optional<int>` 的 `nullopt`，上层进入“未知折算、停止自动买牌”。4 星池消耗必须按权威规则核验（缓存 `sellPrice` 只是出售金，不能当池消耗证明） |
| D06 | 设某英雄只在费用档 `t` 出现，该档只剩 `T=10` 张、`R=1` 张目标，等级 `t` 档概率为 100%，刷新 5 槽。槽内无放回时真实至少一张概率为 `1 - C(9,5)/C(10,5) = 0.5` | 代码给 `1-(1-0.1)^5 = 0.40951`，低估 9.05 个百分点；反之在跨档耦合/限重规则下独立近似也可高估。`refreshesToHit` 给 `1/0.40951=2.44` 次，且假定刷新后池和对手行为不变 | 单英雄命中用第 4.1 节超几何×多项式展开（5 槽仅 70 个费用档计数向量）精确计算；给出 `P(X>=k)`（凑 2 星/3 星）与有限预算内达成概率。`refreshesToHit` 改名为带假设的模型估计，并给出 `maxGoldBudget` 下概率与期望金币区间 |
| D07 | 先 `setOdds(9,{10,20,25,35,10})`，再 `setChampions(newSeason)`（新赛季未设 9 级概率）：`oddsDefined_[9]` 仍为 `true`。更严重的非原子反例：`loadTable` 第一行写 `odds 5 ...`，第三行写非法 `bad token` 返回 `false`，但旧 `Pool` 的 5 级概率已被替换、英雄表还是旧赛季 | 新赛季沿用旧赛季概率；`loadTable` 返回 `false` 却污染了正在服务的 `Pool` | `loadTable` 全程写入局部 `DraftTable {champions, oddsMap}`，遇到任何错误直接丢弃；成功且通过全量 schema/总和/ID 校验后一次性交换 `champions_`、`oddsByLevel_` 并清空旧概率。`setChampions` 明确是否清概率（推荐清掉并要求随后原子加载完整 `SeasonBundle`） |
| D08 | 只定义 1 级 `{100,0,0,0,0}` 与 5 级 `{45,33,20,2,0}`，`setLevel(3)` 返回 1 级概率（现有测试 95–96 行还断言此行为）；若只定义 5 级而 `setLevel(2)`，`oddsForLevel` 返回全 0，`slotChance=0, refreshesToHit=inf`（把“未知”误报“绝不可能”）。`setOdds(5, {-10, 50, 60, 0, 0})` 总和虽 100，但 1 费概率为负时 `slotChance` 直接返回负数；NaN 比较 `<0.0` 为 false 可绕过 `loadTable` 负值检查 | 概率展示错、D 牌期望错误、负概率进入 `pow` | 使用 `std::map<int, OddsRow>` 精确匹配 `level_`；找不到返回 `OddsUnavailable`，概率 API 返回 `std::optional<double>` 或 `Result<double, OddsError>`。校验每个概率 `std::isfinite(v) && v>=0`，总和在配置容差（如 `100±0.01`，内部转小数 `[0,1]`）内；等级/费用档上限由表 schema 决定，删除 `level >= kMaxLevel` 的 11 级硬上限 |
| D09 | `docs/04` 写 `respectShopLock` 为“商店锁定时只读”（第 36 行），第 44 行又写“过滤已售、锁定”——通常锁商店只是不自动刷新，玩家仍可手动买锁定商店里的牌。代码 `UnitRef` 连 `sold` 字段都没有；`Picker::decide` 不知道当前是否锁店、本阶段已买几次、已过多长反应时间；且只返回槽下标 `slotIndex`——若刷新后同一槽恰好又出现同一个英雄 ID，仅凭槽位和英雄 ID 会把“上一屏未执行意图”错当“新一屏报价”（ADR-015） | 开启锁店后策略行为与配置语义不一致；满阶段预算仍继续返回槽位；刷新后新旧同名牌报价混淆导致误买 | 明确配置：`shopLockPolicy ∈ {AllowBuyDoNotAutoUnlock, BlockWhileLocked}`，默认前者且永不自动解锁（除非单独授权）。输入改为 `PickContext{shopSlots: vector<ShopSlot>{slotIndex,poolKey,definitionId,shopCost,availability,offerToken}, shopLocked, gold, benchFree, benchCapacity, stageKey, actionsThisStage, snapshotSeq, capturedAtMs}`，动作同时绑定 `offerToken` 与 `snapshotSeq`。`maxActionsPerStage` 达到即返回 `Hold{StageBudgetExhausted}`；`reactionDelayMs` 属于执行器节流，只写入 `ActionPlan.notBeforeMonoMs` 而不改变纯函数选槽结果 |
| D10 | 缓存中伊莉丝有 `11550`（1 星）、`21550`（2 星，`sellPrice=3`）、`31550`（3 星，`sellPrice=9`）、`41550`（4 星，`sellPrice=27`），另有 `11565` 等同名不同 `mapID` 行；推荐阵容 `hero_id` 全部使用 `1xxxx` 的 1 星 ID（97 个不同值均以 `1` 开头）。若把 475 行都写进 `champions.txt` 并各配一份 `pool`，初始池被放大最多 4 倍；若只放 11550，而内存读到 21550，则 `find(21550)==nullptr` | 卡池容量乘星数倍或场上高星单位被当成未知卡漏算 | 静态目录拆成 `UnitDefinition{definitionId, baseHeroId/poolKey, star, costTier, shopCost, traits, ...}` 与 `PoolEntry{poolKey, shopEligible, initialCopies, ...}`。`UnitRef` 同时保留 `definitionId` 与规范化后的 `poolKey`；`PoolKey` 映射必须由真机内存 ID 样本核验，不靠十进制字符串截首位猜 |
| D11 | 反例 A：牌表只含已知 1 费 A（池 10），`ownBoard` 放一个未知 1 费 ID `999`，则 `seen_[999]=1` 而 `tierSeen_[1]=0`，`tierRemaining(1)` 仍为 10，A 在 1 费内占比被高估。反例 B：棋盘上放置召唤物“雕纹魔像”（缓存 `price=0, heroType=1`）或技能复制体，若其 ID 命中某英雄或映射表配置不当，`recount` 会扣共享池。反例 C：可见单位等效数超过表配 `pool`（如初始池数据填错），`remaining` 直接 `max(0,…)` 掩盖不一致 | 同费用概率分母错误；非池单位吞池；数据错误无告警 | `UnitInstance` 携带 `occupancyKind ∈ {PoolChampion, ShopOffering, Summon, Clone, CarouselUnit, UnknownKind}` 与规则给出的 `poolCopiesOut`（非池实体为 0）；`recount` 对未知 `PoolKey` 记入 `unattributedOutCopies[tier?]` 并降低估计置信度，不悄悄忽略。剩余区间计算前校验 `0<=knownOut<=poolUpper` 等一致性，不满足则 `estimateValid=false` 并冻结自动决策 |
| D12 | 同一对手连续侦查两次被调用方追加进 `others`，或对手已淘汰但 UI/内存列表仍保留旧棋盘指针；`UnitRef` 无 `instanceUid`，无法发现重复。站位模块若读取同一扁平 `others` 也无法知道对面是谁、是不是 30 秒前画面 | 对手单位被扣两次池；已淘汰对手迟迟不回流或回流后又重复加回；拿过期站位驱动换位 | 以 `map<PlayerId, PlayerBoardSnapshot>` 保存对手状态，每个单位带 `instanceUid` 和容器槽位键用于去重；剩余池从**当前有效持有状态**重算，淘汰时 `alive=false` 的对手不再计入当前场上持有集合（即其牌自然回流一次），在淘汰未确认前给出 `[未回流, 已回流]` 两情形区间，绝不额外“手工加回流数”造成二次加池 |
| D13 | 当前 `ownShop` 的未买卡也被计入 `ownShop` 来源扣池。若客户端刷新规则是“先把未买商店牌退回共享池，再抽新 5 槽”，则当前商店里的目标牌在刷新后仍可能出现，而 `recount` 把它扣掉会低估下一次刷新概率 | 刷新场景概率口径混淆 | 核验当前客户端商店抽牌/退池时序；建模时把 `knownOwnedOutOfPool`（棋盘/备战席）与 `shopReservation`（商店占位，刷新时如何处理由 `ShopRule` 决定）分开。`PoolEstimate` 同时提供“包含当前商店占位”和“刷新退回后”两种明确标签的估计，UI 只用与所问问题一致的那个 |
| D14 | `setChampions({{0,1,22,"zero"}})` 返回 `true`，但 `recount` 遇到 `championId==0` 直接跳过、`Picker` 也跳过 0；`loadTable` 对 `champ -5 1 10 x` 不拒绝；`odds 5 100 0 0 0 0 extra` 忽略 `extra`；空文件得到 0 英雄并返回 `true` | 合法表状态与业务哨兵冲突，坏表静默加载 | `id>0` 强制校验、`champions` 非空、name 非空、`odds` 解析后检查 EOF 无多余 token、`pool` 限制在合理上限（如 `<=100000` 且累加用 `uint64_t` 检查溢出）。赛季文件采用 JSON 或带 header 的格式，显式声明 `schema/setId/mode/version/sourceHash/rulesVersion` |
| D15 | 内存层某次 `read` 失败但调用方使用 `readOr(addr, 0)` 得到 `gold=0` 或 `championId=0`，拼入快照；同时 `docs/00` 的 `GameState.ownShop` 是 `ShopSlot`，而 `Pool`/`Picker` 吃的是另一套 `counter::Snapshot`，没有规定转换层做什么过滤 | 读失败被伪装成“商店空槽/金币为 0”，进而误判买不起或卖空/漏计 | 规定必需字段一律 `read` 失败即整轮快照失败；`readOr` 仅限可选装饰字段。新增唯一适配函数 `toCounterView(const GameSnapshot&) -> Expected<CounterView, CounterViewError>`，只投影有效、去重、在 TTL 内的数据，并将 `PoolEstimate` 而非裸 `Pool` 返回给策略层 |

### 1.2 规格与文档一致性问题（非纯代码 bug）

1. **商店锁语义冲突**：`docs/04-features.md:36`（锁店只读）与 `:44`（过滤锁定槽）混用了“商店锁定（禁止刷新）”和“槽位锁定/已售”。数据模型应把 `shopLocked`（店级）与 `ShopSlot.availability`（槽位售出/可用）分开，锁定槽位本身并不是不可购买的理由。
2. **配置职责错位**：`reactionDelayMs`、节流、内核输入轨迹属于执行层约束；`Picker::decide` 是纯决策函数，只负责选出目标与给出期望等待约束，不应把随机延迟做成策略内部不可复现的 `rand()`。随机种子必须由 `DecisionContext` 显式传入以便回放。
3. **离线测试现状掩盖缺陷**：`tests/countertest.cpp:95-96` 断言“未定义等级回退到较低等级”，`:146` 断言“最左愿望槽被拿取”。修代码时必须同步改这两处预期，否则会误以为新实现破坏了测试契约。当前 42 项断言未覆盖 `setChampions` 后旧 `odds` 残留、失败 `loadTable` 的部分写入、负/NaN 概率、等级 12、非标准价格、对手 TTL 等。
4. **`mem::Mem` 写接口与正式边界**：`src/mem/mem.h:53-55` 暴露通用 `write/writeRaw`，虽然 `drv_sdk` 实现了 SDK 能力，但按 ADR-001 正式版禁止写目标游戏内存。建议架构上将生产 `GameReader` 依赖收窄为只读接口 `IReadBackend`（ADR-007 命名，仅 `open/attach/moduleBase/read` 等必需只读操作），并在链接期用 `/MAP` 文件审计确认 B1 候选构建（`JCC_WITH_SDK=OFF`）不把注入/EPT/BYOVD 相关 `.obj` 拉进生产包。
5. **不虚构游戏侧 `root generation`（对齐 ADR-015）**：`docs/00:73` 假设每次变化可读的根代际尚未被证实存在。本地采集器维护单调递增的 `snapshotSeq`，在场景/对局标识变化、根对象重建、进程重启时递增 `sceneEpoch`；一致性靠“读取一轮关键区 → 短间隔复读 → 关键字段 `semanticHash` 一致且 `sceneEpoch` 不变”确认。商店动作绑定 `offerToken`（由刷新计数/阶段/槽位与语义内容共同构造）。执行时序采用 `Prepare → LastCheck → Dispatch → AwaitPostcondition`：最后一次确认后立即派发输入，承认网络延迟与乐观 UI 下无法做到严格事务原子性，靠后置条件兜底而非盲重试。
6. **`docs/03` 与新版 `docs/05` 的 G 实验编号冲突**：`docs/03:66-86` 旧表中 `G2=attach 不读`、`G3=定点读`、`G4=overlay`、`G5=单次输入`；而重评后的 `docs/05` 中 `G1a/G1b` 是不 attach 的驱动装卸/驻留、`G2=游戏运行但只加载驱动不 attach 保持 20 分钟`、`G3=绑定并定点读`、`G4=Overlay`、`G5=单次动作`。两份文档并存时只写“通过 G2/G3”会产生歧义（到底是读游戏还是没读游戏）。建议执行日志和门禁统一写成 **`L0/L1/L2/L3 执行级别 + 语义实验名`**（如 `L1-DriverResidency-G1b`、`L2-ShopSlotRead-G3`），并在主文档合并时只保留一套 G 编号。
7. **SDK Overlay 与输入的实现事实已更新（对齐 ADR-005/006）**：
   - `CvmDrawInit` 的“无游戏进程内 Present hook”不等于“系统零 hook”：ADR-006 静态证据显示它操作 `dwm.exe`（交换链/COM vtable、module stomping、EPT cloak）并对 `dxgi.dll` 挂钩与恢复。Overlay 评估应同时比较两个 `OverlayBackend`：普通用户态透明置顶窗口（驻留/窗口枚举面不同，但文本与图片显示自由、点击穿透语义标准）与 SDK DWM 后端（改动在 `dwm.exe`、无图片图元、每帧上限 3072/直推 640，只能画文字、矩形色块、圆点等），不默认哪条更安全；防截图开关默认关闭单独验收。
   - 输入侧 SDK 的 `CvmInputMouseMoveSmooth` 等高层函数在库内部含 `GetCursorPos`、计时与用户态多次插值；按 ADR-005 应定义窄接口 `InputBackend`（相对/绝对移动、按下、抬起、拖拽、按键单击），由项目自己实现**可回放、可中断**的分段轨迹，不把闭源高层“平滑”函数当成黑盒依赖。

## 2. 完整功能矩阵

### 2.0 优先级定义与总体原则

- **MVP**：形成“准确只读快照 + 可信静态数据 + 可解释建议”的最小闭环（对应新路线图 M0–M2）。MVP 阶段一律 **human-in-loop 建议优先**，不追求自动执行数量。
- **核心增强**：显著提升经济/阵容/对手建模质量与单动作执行安全（M2 后期–M4）。
- **高阶**：多步规划、站位/装备/选秀自动化与模式特化策略（M4–M5 及以后），必须各自独立授权、独立验收。

跨矩阵硬性原则：
1. **观察与策略分离**：`source=memory/vision/inferred` 只描述证据来源，不自动代表正确；`inferred`（如推算连胜、推算场上强度）不能覆盖直接观测值。
2. **未知不等于零**：未侦查对手的备战席、未核验的价格、未定义的等级概率都用 `Unknown` 或区间表达，禁止补 0 后当作精确事实。
3. **默认保守权限**：出售英雄、重铸/拆解装备、使用消耗品、穿戴装备到棋子、合成装备、选海克斯默认仅建议，或要求独立于“自动拿牌”之外的显式授权开关。

### 2.1 回合与阶段生命周期（含利息与胜负/连胜连败可观测性）

| 功能项 | 优先级 | 数据需求 | 算法 / 规则 | 风险 | 验收标准 |
| --- | --- | --- | --- | --- | --- |
| 阶段与回合状态机：`Prep / Combat / Carousel / PvE / AugmentSelect / Transition / PostGame / Unknown` | MVP | 客户端阶段枚举/倒计时、stage、round、场景 ID、对局 ID；`capturedAtMs` 用单调时钟 | 根代际前后两遍读取一致后发布 `MatchContext`；以状态机迁移表过滤非法跳变；所有动作只绑定自己的合法 phase 白名单 | 内存字段是客户端预测阶段，可能先于/后于 UI 弹窗与服务器结算；过渡动画期间读数跳动 | 连续 5 局覆盖准备、战斗、选秀、野怪、强化选择、结算；阶段切换 100% 不错发跨阶段动作；未知阶段值进入 `Unknown` 并停自动 |
| 回合边界与商店代际 `shopEpoch` / `offerToken` | MVP | 各槽 `offerToken`（刷新计数/阶段/槽位/语义摘要）、5 槽内容哈希、刷新计数（若有）、阶段序号、`capturedAtMs` | 当本地观测到 `(roundIndex, shopEpoch, shopContentsHash, lockState)` 变化时递增本地 `shopEpoch` 并重建 `offerToken`；D 牌/买牌以“旧 `offerToken` 已失效”为响应信号，不以固定 sleep 判完成 | 刷新后同槽又出同英雄 ID 时，纯内容 hash 可能相同，因此 `offerToken` 必须混入刷新计数或本地观测到的刷新序号 | 连续刷新 100 次无漏识别/重复识别商店代际；买后只认对应槽 `Sold` 且金币按 `shopCost` 变化 |
| 利息与金币窗口 | MVP | 当前 `gold`（memory）、模式利息规则（每 10 金利息比例、利息上限及海克斯/羁绊修正） | 在核验规则表后计算 `interest(gold, modifiers) = min(interestCap, floor(gold/10)*rate)`（参数来自规则表，不硬编码上限 5）；UI 同时展示“下一档利息还差几金”和“保留本档利息可花金额” | 经济海克斯、连败补偿、特殊模式利息上限不同；只看 `goldFloor` 会悄悄损失利息 | 对规则表内所有整数 `gold∈[0,200]` 与全部已选经济修正跑纯函数测试；真机抽检回合结算金币 = 上回合剩余 + 基础收入 + 观测利息 + 其他来源 |
| 胜负、连胜/连败可观测性 | MVP（观测）/ 核心增强（建模） | 玩家 `streakType/streakCount` 字段（若存在）、上回合结算结果、HP 变化、阶段/回合号 | 优先读直接观测连胜计数字段（`source=memory`）；没有直接字段时由相邻回合结果事件推导并标 `source=inferred`；战斗失败掉血与模式自伤/扣血事件分开归因 | 中途观战切对手、断线重进、跳过战斗回放会漏回合；把 HP 下降单独当“输给当前侦查对手”会误判 | 注入漏读一回合、重复读同一回合、投降、断线重连回放：不重复累计连败；无直接证据时显示 `streak=Unknown` |
| 选秀 `Carousel` | MVP（识别/冻结）/ 核心增强（建议）/ 高阶（移动） | 阶段标记、选秀桌面单位/装备快照、单位是否带装备/组合、玩家小小英雄位置、剩余时间 | MVP 进入选秀立即清空非选秀动作队列并标记商店/棋盘状态为过渡态；核心增强仅给目标优先级与落点建议；高阶移动见 2.6 | 镜头切换、单位拥挤、碰撞体积与接触即拾取导致不可控；选秀快照很快过期 | 选秀期间普通买牌/D 牌意图 100% 被策略门禁拦截；建议层目标 ID 与画面抽检一致率 ≥99% |
| 野怪 PvE 与掉落 | MVP（识别）/ 核心增强（掉落提示） | `PvE` 阶段标记、野怪波次、场上掉落物/战利品球列表、回合结束掉落归属 | 野怪回合使用野怪波次静态配置而非 PvP 对手站位威胁；战利品只提示，不将地面未拾取散件当作背包已有散件 | 掉落物与实际结算延迟、地面球体坐标内存结构不稳定 | PvE 回合棋子模型与装备背包不混淆；掉落未拾取与已入账在回放中可区分 |
| 海克斯/强化符文选择与特殊模式 | MVP（模式与报价识别）/ 核心增强（建议） | `ModeProfile`（`modeId`、棋盘尺寸、备战席容量、最大人口、等级上限、星级上限、特殊规则开关）、当前 `AugmentOffer` 列表与选择截止时间 | 未知 `modeId` 加载 `ModeProfile::Unknown`：只读可用，一切自动执行关闭。特殊模式（如本机缓存 `mode=19`“棱彩音乐盛典”）使用独立 `rulesVersion` 与池/星级规则，不复用普通排位常量 | 同赛季不同 `mode` 的规则、卡池、4 星、商店槽数可能不同；把普通规则硬套到娱乐模式 | 模式 ID 不匹配时自动关闭；每种支持模式都有独立规则夹具和阶段迁移回放 |

### 2.2 完整棋子模型（身份、星级、装备、羁绊、战斗属性、坐标与归属）

当前 `counter::UnitRef{championId, star}` 只有两个字段，无法支撑完整产品。建议 `UnitInstance` 覆盖以下子领域（契约代码见第 3 节）：

| 子领域 | 优先级 | 数据需求与字段 | 算法 / 去重 / 规则 | 风险与验收 |
| --- | --- | --- | --- | --- |
| 实例身份与定义身份分离 | MVP | `instanceUid`（运行时实体稳定 ID，或对象地址+创建代际兜底）、`definitionId`（如缓存行 `11550`/`21550`）、`poolKey`（共享卡池键）、`baseHeroKey`（跨形态英雄族） | **绝不**用 `(championId, star)` 去重——两个独立 1 星同名棋子完全合法。优先用运行时实体 UID；没有 UID 时用 `(ownerPlayerId, locationContainer, slotIndex)` 在一轮冻结内定位；跨轮追踪用槽位/空间匹配并标低置信度 | 指针复用导致旧 UID 撞新单位：结合根场景代际与创建序号。验收：同英雄 3 个 1 星在场上计数为 3 个独立实例，合并后变为 1 个 2 星实例 |
| 星级与合成规则 | MVP | `star`（从内存权威字段读，**不从 ID 首位猜**）、`ModeProfile.starRule`（`mergeArity`、最大星级、特殊升星路径） | `star` 必须在 `1..ModeProfile.maxStar`；规则表显式列出每个星级/来源的池消耗规则。缓存已证明 4 星定义行真实存在，4 星合成与池消耗须真机核验 | 非法 `star=0/5/99` 触发快照校验失败而非折算 1；4 星夹具明确写出池消耗预期 |
| 装备分类与持有位置 | MVP | `ItemInstance{instanceUid, itemId, kind, location, slotIndex}`；`kind ∈ Basic, Completed, Radiant, Artifact, Emblem, Support, Special, Consumable, Unknown` | 静态装备目录与运行时 `itemId` 映射；棋子装备数组上限、装备栏容量来自 `ModeProfile`；消耗品单独存 `PlayerInventory.consumables` | 缓存 `type` 为中文标签且含 22 个 `"-1"`，不能用单一标签硬编码业务枚举；验收：172 个装备/道具 ID 全部归类或计入明确 `Unknown` 报告 |
| 散件/成装/神器/光明/转职/辅助/特殊装备差异 | 核心增强 | 装备效果标签、是否唯一装备、可否重复穿戴、纹章授予的 `checkId`（`equip.js` 中 21 个 `fetterID` 均匹配 `trait.checkId`） | 穿戴合法性检查：装备槽上限、唯一装备限制（若规则存在）、纹章叠加规则、重铸/拆卸可用性；纹章羁绊加到单位羁绊集合后再做全场计数 | 未核验唯一装备规则时仅警告不自动连穿。验收：合成对表覆盖全部 55 个双散件配方（39 成装+16 纹章），其余 5 个转职纹章标为不可由基础散件合成 |
| 消耗品与生成物（复制器、锻造器等） | MVP（识别）/ 核心增强（使用决策） | 缓存 `type="-1"` 的 22 项已实测为消耗品：英雄复制器 `3001`、装备重铸器 `3002`、拆卸器 `3003`、灌铅骰子 `3004`、纹章之书 `3005`、锻造器 `3007–3009`、次级复制器 `3010`、商店回溯器 `3014` 等 | 消耗品库存独立于装备背包；使用产生的新单位按 `originKind` 判定池消耗：**技能召唤物/临时镜像通常 `poolContribution=0`，而英雄复制器产生的持久单位可能真实抽取共享池**，必须按规则逐项核验，不可一刀切为 0 | 默认所有消耗品使用均为 `AdviceOnly`；验收：复制器使用前后的共享池估计与后续商店观察一致（样本核验） |
| 羁绊与档位 | MVP | 单位静态 `species`/`class`（可含多值管道符与哨兵）、纹章授予、强化/模式额外羁绊；`trait.js` 的 `checkId, level, num, numList, values` | 先规范化羁绊列表（见 2.9），再按规则决定计数单位：通常同名英雄多只同时上场只计 1 个羁绊单位（以当前模式规则核验）；装备纹章额外贡献；在阈值序列中取不超过当前计数的最高档，给出到下一档还差几人 | 羁绊行 `id`（如 `84670101`）与 `checkId`（如 `513`）混淆是高频 bug。验收：以 `checkId` 聚合 49 个羁绊，多羁绊拆分后有效 token 全部在 `checkId` 中找到 |
| 血量、护盾、蓝量 | MVP（战前基准）/ 核心增强（战中） | `hp, maxHp, shield, mana, initMana, maxMana`；静态目录 `initHP, initMP, maxMP` 仅作基准，不代替运行时当前值 | 策略主力评估使用准备阶段战前基准属性，避免战斗残血导致判断抖动；蓝条技能频率结合 `attackSpeed` 与审定技能模型（核心增强） | 战斗中内存数组重排快，两次读取不一致整轮丢弃。验收：战前快照字段与画面血条/蓝条抽检误差在显示舍入范围内 |
| 攻击射程与棋盘坐标 | MVP | `attackRange`（静态距离单位，需核验格距度量）、`BoardPos{row,col}`、棋盘行列数（由 `ModeProfile` 提供，不硬编码 4×7）、屏幕六边形/方格多边形映射 | 逻辑位置只用整数网格 `(row,col)`；屏幕像素坐标只在 `LayoutResolver` 中由 `(windowClientOrigin, DPI, gridGeometry)` 推导；距离函数 `gridDistance(a,b)` 集中定义 | 镜像棋盘（对手视角翻转）坐标映射错误：显式存 `boardPerspective`。验收：4 个角落与中心格在 1080p/1440p/4K 与 100%/150% DPI 下投影中心误差 ≤3px |
| 人口上限与备战席容量 | MVP | 玩家 `level`、`populationCap`（若可直接读）、场上占人口单位数、`benchCapacity`、备战席占用槽数 | `fieldedUnits` 只统计占人口的棋子（召唤物/魔像是否占人口按 `ModeProfile`）；`benchFree = benchCapacity - occupiedBenchSlots`，而非单个 `benchFull` 布尔值 | 强化符文加人口上限使 `populationCap != level`：独立存字段。验收：加人口强化、召唤物、满席连锁合成三类夹具通过 |
| 召唤物、复制体与归属去重 | MVP | `ownerPlayerId`、`originKind ∈ ShopBought, Summon, SkillClone, ItemClone, Carousel, Unknown`、`poolContribution`（由规则函数求值） | 战斗临时召唤物生命周期绑定所属玩家与战斗场次，回合结束统一清理；不进入“对手已购买共享池”集合，除非规则明确其消耗池 | 把临时召唤物写进长期卡池账本会永久污染计数；验收：召唤物生成/消失 20 次循环后共享池估计与基线一致 |

### 2.3 阵容、羁绊、装备合成、转型与强化符文选择

| 功能项 | 优先级 | 数据需求 | 算法 | 风险 | 验收 |
| --- | --- | --- | --- | --- | --- |
| 羁绊面板与激活档位 | MVP | 当前上场单位规范化羁绊集合、纹章羁绊、强化修正、`trait.js` 档位表 | 唯一计数/实例计数按规则配置 → 得 `traitCount[checkId]` → 查最大满足阈值 `num`，同时计算 `nextThreshold - count` | 同名多星、召唤物与特殊形态是否计羁绊规则不一 | 手工构造棋盘的激活羁绊、当前档位、下一档缺口 100% 符合规则表；缺 `num` 数据时只显示计数不猜档位 |
| 装备合成图与散件分配 | MVP（查询）/ 核心增强（优化） | 55 个基础散件配方（`synthesis1/synthesis2` 非 `"0"`）、目标成装/纹章优先级、当前散件位置、棋子装备槽占用 | 建二分分配/最小费用最大流：散件为供给侧、目标装备为需求侧，边权为“牺牲核心成装优先级的机会成本”；已锁定核心装组件设为高占用成本 | 贪心先合两件非核心成装会吃掉核心配方散件；纹章需特定基础装对 | 全部无序散件组合可查到对应产物；分配器结果满足每个散件实例最多用一次 |
| 阵容模板库 | MVP | 静态 `jcc/raw-list`（本机 43 条，全部 `simulator_edition=19.19.3`）经清洗后的版本化模板：前中后期阵容（`levelMap` 等）、站位（`hero_location`）、装备序（`equipment_order`）、替代卡（`hero_replace`）、海克斯标签（`hex_info`） | 导入器把 CSV（如 `"1002,1007"`）和 `"row,col"` 解析成强类型 ID 与坐标，并校验 `hero_id` 映射到 `PoolKey`；模板带 `sourceHash, version, author, quality, tags` 元数据 | 推荐阵容是攻略先验，存在作者主观性、过时版本与幸存者偏差；`hero_location` 坐标视角需核验 | 导入 43 条模板零悬空 `hero_id`/装备 ID（或报告明确丢弃原因）；任何模板不直接改写对局快照事实 |
| 来牌评估与转型（Pivot） | 核心增强 | 当前棋盘/备战席星级与羁绊、已持装备、已选强化、`PoolEstimate` 区间、对手目标卡竞争度、候选模板库 | 模板匹配 `Fit(T) = w_u*unitOverlap + w_s*starProgress + w_i*itemFit + w_a*augmentFit + w_p*traitBreakpointGain - w_c*switchGoldCost - w_r*contestedRisk`；输出 Top-K 候选与“继续当前阵容”基线；切换成本含卖牌折价、利息损失和暂时掉羁绊战力真空 | 看到两张临时牌就频繁转型；把对手已持大量目标牌的高竞争阵容排第一 | 回放注入连续不来核心牌场景，输出可解释转型候选与切换成本；引入滞回阈值 `switchMargin` 防止同回合反复横跳 |
| 核心装备优先级与穿戴目标 | 核心增强 | 模板主坦/主 C/副 C 装备优先级、替代装树、当前散件与成装、强化符文对装备的替换关系 | 为每个 `PoolKey` 计算装备适配向量 `itemFit[unit, item]`；按“成装完成度 + 是否占核心配方散件 + 穿戴不可逆成本”排序建议 | 缓存只有文字 `desc` 与 `equipment_order`，缺乏数值化装备强度曲线 | 对标准三件、替代装和冲突散件场景输出稳定优先级，不建议把核心散件浪费在低适配单位上 |
| 强化符文（海克斯）选择 | MVP（只读展示）/ 核心增强（建议）/ 高阶（自动） | `hex.js` 364 行（`id,name,level,is_legend,hero_enhancement_type,fetterId,fetterType,desc`）+ 人工审定效果标签表（经济/战力/装备/羁绊/人口/刷新） | 离线将 364 个 ID 映射到结构化效果标签与参数（运行时不用正则临时猜描述）；打分 `U(hex) = synergy(阵容/装备/经济/血量) + timingFit(阶段) - uncertaintyPenalty(未建模效果)`；未建模标签显示“未建模，需人工判断” | `hex.js` 字段类型不一致（`is_legend` 为数字而其他多为字符串）；同名不同等级效果不同，按名称合并会出错 | 364 个 ID 唯一；`fetterId` 非空时正确关联 `checkId`；回放与专家标注一致性达标后才开放单动作自动选 |

### 2.4 经济与 D 牌决策（建议层 human-in-loop 先行）

| 功能项 | 优先级 | 数据需求 | 算法与决策规则 | 风险 | 验收 |
| --- | --- | --- | --- | --- | --- |
| 利息窗口与每刷真实成本 | MVP | `gold`、`refreshCost`（从快照读，不硬编码为 2）、`goldFloor`、当前利息函数 | 展示“保留当前利息档安全刷新次数”：`floor((gold - interestBandFloor)/refreshCost)`。每刷真实成本 = `refreshCost + 损失的当前利息 + 未来回合利息折现` | 只设固定 `goldFloor` 看不到跨 10 金档位损失的利息 | 在 `gold=29,30,39,40,49,50,51` 边界测试利息档提示完全正确 |
| 等级与经验窗口 | MVP | `level, exp`（或当前经验进度）、升级经验表 `xpToNext[level]`、`xpCost/xpGain` | 计算 `xpNeeded`、`goldToNextLevel = ceil(xpNeeded/xpGain)*xpCost`；只有等级真实到达 `L` 才应用 `odds[L]`；联动展示“先升到 X 级再 D”的目标费用权重增益 | XP 表随模式变化；把经验条动画中间值当真实经验 | 经验差 1 点升级、跨多级金币计算等边界有单测；未知等级表时拒绝给升级后概率 |
| 目标剩余量与期望刷新成本 | MVP（区间概率）/ 核心增强（预算 DP） | `PoolEstimate[i]`（`[L_i,U_i]`）、持有星级分布、目标星级/张数、有效商店槽数 `shopSlots`（按快照） | 用第 4 节无放回模型得单次商店 `P(≥1)` 与 `P(≥k)`；做有限预算吸收 DP：状态 `(goldRemaining, targetProgress)`，动作 `{Refresh, BuyVisibleTargets, Stop}`，最大化终端达成概率减成本惩罚；报告期望金币区间及“预算 B 内达成概率” | `1/p` 在多次刷新买牌改变池子后失真；区间过宽时给点估计误导用户 | 与固定 seed 大规模蒙特卡洛对照误差在置信区间内；`budget=0` 时只考虑当前可见目标、不花刷新钱 |
| 血量容错与剩余容错轮次 | 核心增强 | 当前 `hp`、阶段伤害规则表、近期对手阵容强度区间、连败扣血记录 | 估算单次失败损失分布与保守分位数 `d_p90`：保守可承受失败轮次 `roundsBuffer = floor((hp - minHpFloor)/max(1, d_p90))`；PvE/选秀阶段按规则处理是否掉血 | 用平均掉血估剩余命数会高估容错导致梭哈暴毙；对手未侦查使 `d_hi` 很宽 | 1 HP、刚好等于保守预估伤害、连胜转连败测试不输出负轮次；全部标 `source=inferred` |
| 场上强度代理 | 核心增强 | 星级与静态攻防属性、装备适配、羁绊激活档位、前后排结构、强化战力标签 | 用离线回放战斗结果拟合可解释的 `PowerScore(board)`（或单调特征加权），输出分数与置信区间；不声称精确预测每场胜负 | 切后、控制、重伤等克制关系非线性，纯属性加权会高估单卡质量 | 在录制战前快照上评估与实际胜负的相关性/AUC；未达基线前只展示、不自动门控 D 牌 |
| 动态风险预算 | 核心增强 | HP 容错、场上强度缺口、经济窗口、`maxActionsPerStage`、阶段已刷新数、连败状态 | 每轮准备期算 `budget = min(budgetByGold, budgetByStageCap, budgetByHpRisk)`；仅当继续刷 1 次的边际效用增量 > 成本 + 风险惩罚时建议刷新；命中目标、达上限、玩家手动操作、读失败即硬停 | 阈值抖动导致刚存够利息又刷空；过期状态仍在刷 | 所有停止条件单独单测；过期状态下 100% 不产生 Refresh 意图 |
| 追三星 vs 提质量 vs 升人口 | 核心增强 | 三候选动作模拟后的星级/人口/羁绊分布、金币与利息成本、池可达概率 | 统一效用尺度（优先校准后的 `ΔE[placementValue]`，过渡期用透明的多目标分）：`U(a) = E[ΔPowerOrPlacement] - λ_gold*goldCost - λ_int*lostInterest - λ_bench*benchPressure - λ_risk*riskPenalty`，并并列展示 `Hold（存钱/保容错）` | 权重未校准前把综合分伪装成精确胜率 | 建议面板并列展示候选与 Hold 的成本、收益区间和假设；默认只推荐，不自动执行升人口或追三链 |
| 执行分层：建议层 → 受限自动 | MVP（建议层）/ 核心增强（受限执行） | M2 只输出 `Advice`；M3 单动作 `BuyShopSlot/RefreshShop` 需 `Armed`、独立子开关与授权有效期 | M2 用人工接受率与回放验证质量；M3 一次一个动作、严格前置/后置校验；M4 才开放受限多步 | 跳过建议层验证直接自动 D 牌，状态滞后会造成连刷 | M2 验收前 `input` 后端不可达；M3 单动作误点率为 0 才讨论 M4 |

### 2.5 对手信息时效与共享池区间模型

| 功能项 | 优先级 | 数据需求 | 算法 / 区间规则 | 风险与验收 |
| --- | --- | --- | --- | --- |
| 按对手维度的快照与 `lastSeenMs` | MVP | `map<PlayerId, OpponentIntel>`；每个对手含 `alive, placement(若已知), hp(若可见), level(若可见), boardUnits, benchUnits, boardObserved, benchObserved, lastSeenBoardMs, lastSeenBenchMs, source, snapshotSeq, freshnessTtlMs` | `lastSeenMs` 使用本机单调时钟；分别记录棋盘与备战席最后观察时间（侦查对手棋盘不一定能看到其备战席，未看到就不能当空） | 只用一个全局 `lastScoutTime` 会把刚看 A 玩家的时间赋给 40 秒前看的 B 玩家。验收：侦查 A 后 B 的 `lastSeenMs` 不变且年龄继续增长 |
| 棋盘快照 TTL 与过期降级 | MVP | 配置化 `boardTtlMs`（按阶段与策略用途设定：站位用途要求本轮对手或最近窗口内且年龄≤TTL；池持有估计可用更长 TTL 但仍报告年龄） | `age = nowMonoMs - lastSeenMs`；`age <= freshnessTtlMs` 为 `Fresh`，超过为 `Stale`：池区间仍可用（只是覆盖更低、区间更宽），但**站位、针对装备、实时克制推荐一律拒绝使用 Stale 对手棋盘** | 全局固定 TTL 在战斗期可能过短或过长。验收：注入年龄 `TTL-1ms / TTL+1ms` 的快照，站位自动意图边界行为精确翻转 |
| 对手淘汰与卡牌回流 | MVP | 客户端 `alive` 状态或排名/淘汰确认信号、`eliminatedAtMs`、淘汰前最后一次有效持有快照 | 池估计从“当前已知池外持有集合”重算：确认 `alive=false` 后其场上/备战席持有集合从当前占用中移除（自然回流一次）；淘汰未确认或只是“很久没见”时，输出两情形区间包络，不人为手工加两次回流 | 淘汰瞬间客户端可能先清空可见棋盘后更新 `alive`：只凭棋盘变空回流会把观战切换/空界面误判为淘汰。验收：要求淘汰证据满足才确认回流，否则保持区间不确定并标原因 |
| 未知来源消耗与剩余区间 `[lower, upper]` | MVP | 已核验初始池 `B_i`、去重后当前已知池外占用 `V_i`（不含非池召唤物）、未充分侦查对手及其每人物理持有上界 | 设未知额外消耗 `U_i ∈ [0, U_i^max]`。当 `B_i` 已核验：`remainingUpper = max(0, B_i - V_i)`，`remainingLower = max(0, B_i - V_i - U_i^max)`。`U_i^max = min(B_i - min(V_i, B_i), Σ_{未充分侦查对手 p} capPerPlayer(p, i))`，其中 `capPerPlayer` 取保守物理上界（如该对手人口上限 + 备战席容量的总等效上限，并与 `B_i` 取小）。若 `B_i` 未核验：只标“池规模未核验”，不发布伪装成已核验区间的数字 | 上述是基于当前观测与物理上界的**确定性包络区间**（前提为规则与可见占用无漏计），不是伪统计置信度。验收：枚举任意隐藏持有向量 `h`（`0≤h_p≤cap`），`B - V - Σh` 100% 落在 `[lower,upper]` 内 |
| 覆盖度与概率联动 | MVP | 每对手 `boardObserved/benchObserved`、`age`、存活人数、未知槽占比 | 计算 `coverage`（已确认新鲜棋盘且含备战席的对手比例）并传入第 4 节区间概率；当概率区间宽度过宽（如 `P(≥1)` 宽度超过配置阈值 0.10，阈值本身可配置）时 UI 显示区间色带，策略默认用保守下界或不自动 D | 只显示覆盖率数字而不影响策略，用户仍按中心值梭哈。验收：覆盖率为 0 时概率与期望成本明确显示区间/不确定标记 |
| 陈旧站位隔离 | MVP | 站位评分所需对手阵容、站位坐标、年龄、当前即将交战对手映射 | 站位调整只考虑 `Fresh` 且与交战目标一致的快照；对手未确定或全部过期时使用“无特定对手的先验稳健阵型”，并在理由注明“未使用特定对手站位” | 匹配随机时，针对单一侦查对手极端调站位可能恰好遇到另一家。验收：对手 `age>TTL` 或对手列表未知时，`PositionAdvice.targetOpponent` 为 `nullopt` |

### 2.6 站位、装备、选秀、海克斯执行与不可逆动作权限

| 功能域 | 优先级 | 前置条件（必须全部满足） | 算法 / 执行步骤 / 后置条件 | 默认可逆性与权限 | 验收要点 |
| --- | --- | --- | --- | --- | --- |
| 站位评分 | 核心增强（建议）/ 高阶（自动） | `phase==Prep`、棋盘坐标系与己方视角已校准、`ModeProfile` 人口上限已知；若按对手定制则对手快照 `Fresh` | 以当前上场集合为基础做局部搜索（单点移空格、两点互换）+ 有界束搜索；评分含前排承伤距离/朝向、后排射程匹配、防切后/范围伤害、特定站位羁绊邻接（若有且已核验）、保持人口与羁绊约束。输出预期收益区间与目标对手快照年龄 | 纯站位互换可逆；默认只输出建议 | 建议站位不越界、不重叠、不超人口；对手过期时退化为通用阵型；搜索在固定节点预算内终止且回放可复现 |
| 逐格拖拽 `MoveUnit` | 高阶（M5） | 步骤前**重新冻结**：`instanceUid` 仍在 `fromHex`、目标 `toHex` 合法（空格或交换目标格）、准备阶段、无过渡动画、窗口矩形/DPI 与校准一致、队列未抢占 | 单步计划：移到 `from` 中心（有界时长轨迹）→ 按下 → 分段移至 `to` 中心 → 松开 → 等待 ≤`timeoutMs`。后置条件：重读后该 `instanceUid` 在 `toHex`（或互换正确）且总单位数不变。失败即停后续步骤，**不自动补拖** | 可逆（可规划换回），连续错拖会乱阵 | 离线 UI 网格夹具 + DPI/分辨率矩阵落点准确；任一步后置失败清空队列并回只读 |
| 装备穿戴 `EquipItem` | 核心增强（建议）/ 高阶（受限自动） | 道具实例位置明确、目标棋子有效且装备槽未满、唯一装备/不可叠加规则通过、准备阶段、无拾取/合成动画 | 将装备拖到目标棋子装备区域；后置条件为该 `itemId` 出现在该棋子装备列表且原容器对应槽减少 | **准不可逆**：多数自走棋规则下穿上后不能无损直接取下（需卖该棋子、拆卸器或重铸器）。默认 `AdviceOnly`；自动穿戴需独立 `allowAutoEquip`、目标棋子/装备白名单与槽位保护，不捆绑在自动拿牌开关 | 注入“穿上目标 ID 不对/装备槽满”故障，立即停队列且不尝试卖棋子“撤销” |
| 装备合成 `CombineItems` | 核心增强（建议）/ 高阶（受限自动） | 两个散件实例 ID 明确、合成对表存在、预期产物明确、不超目标棋子装备槽上限或唯一规则 | 按客户端实际合成机制（散件放同一棋子身上自动合成，或背包合成）构造计划；后置条件验证**实际产物 ID == 预期配方产物 ID** | **不可逆且消耗核心组件**：错了不能用普通点击撤回。默认 `AdviceOnly`；自动合成需独立 `allowAutoCombine` 与目标装备白名单 | 全 55 配方对表校验；注入“未合成”与“产物不符”，后者立即停止告警 |
| 选秀移动 / 抢装 | 高阶（M5 实验，默认关闭） | `phase==Carousel`、镜头与选秀场地坐标映射已校准、自身小小英雄位置连续可读、目标单位/装备 ID 与附带装备明确、剩余时间充足 | 反馈闭环小步移动：每个短步后重读自身与目标位置，局部避障并受截止时间约束；后置条件为获得目标单位/装备或阶段自然结束 | 移动中可改向，但**接触即拾取并消耗选秀机会**，抢错等于选秀收益不可逆损失 | 默认只做 overlay 目标高亮与方向建议；自动移动须单独授权与专项验收，超时未到目标即放弃而非乱撞 |
| 海克斯选取 `PickAugment` | 核心增强（建议）/ 高阶（自动） | `phase==AugmentSelect`、报价槽位与 `hex.js` ID 确认（内存 + 可选图标交叉验证）、未过截止时间、未选过 | 点击目标报价卡 → 后置条件：已选强化列表含该 `augmentId` 且选择弹窗关闭。报价变化超时只重读状态，不换槽盲点 | **选定不可撤回**（刷新报价也消耗刷新次数/货币）。默认 `AdviceOnly`；自动选需 `allowAutoAugment` + 最低评分阈值或 allowlist；刷新海克斯独立授权 | 决策后报价刷新（ID 改变）时前置比对 100% 拦截点击；绝不盲点其他槽或刷新按钮 |
| 动画与界面过渡保护 | MVP（门禁） | `phase` 处于稳定动作窗口、`uiMotionState==Idle`（优先直接动画标志；否则由连续两次冻结的棋盘位置/槽位/商店哈希稳定推断）、鼠标不在拖拽态 | 买牌后等槽位清空与金币变更；升星/合成/落地动画期间标 `MotionLock`；两次连续一致冻结后解除；每步有 `notBeforeMs` 与 `deadlineMs` | 不做补偿性乱点；超时进 `Paused/ReadOnly` | 注入商店刷新动画延迟 50–600ms：要么等新状态执行一次，要么超时丢弃，绝不按旧坐标连点两次 |
| 不可逆动作总门禁 | MVP | `ActionIntent.permissionClass` 与用户当前授权令牌（按类别、对局 ID、有效期签发） | 权限类别：`ReversiblePosition`（移动站位）、`ShopEconomy`（买牌/刷新/买经验/锁店——金币与利息支出不可退回，买牌卖出也不等价全退）、`LoadoutCommit`（穿戴、合成）、`IrreversibleScarce`（卖英雄、重铸/拆解装备、用复制器/锻造器/纹章书/骰子、选海克斯）。`SellUnit` 与 `ReforgeItem` 永远默认 `AdviceOnly` | 独立开关按类别授予，恢复只读/急停全部撤销；无“一键解锁全部危险操作”默认配置 | 未授权类别在**输入后端之前**被拒绝并写审计日志；开启自动拿牌不隐式开启任何 `LoadoutCommit` 或 `IrreversibleScarce` 权限 |

### 2.7 多源状态仲裁：内存 + 可选视觉图标 / OCR

#### 2.7.1 证据模型与仲裁规则

每个需要跨源核验的逻辑字段或聚合块携带证据元数据：

```text
EvidenceMeta {
    source: Memory | VisionIcon | VisionOcr | StaticConfig | Inferred
    confidence: double          // 该提取器在此构建、分辨率下的校准可靠度，不是随口常数
    timestampMs: int64          // 单调时钟采集完成时间
    freshnessTtlMs: int64       // 该字段用途允许的最大年龄
    layoutHash: string          // 布局/偏移/资源指纹（防跨版本误信）
    evidenceId: string          // 关联只读内存块摘要或裁剪小图哈希（审计用，默认不落大图）
}
```

这里保留任务要求的三种运行时来源 `memory / vision / inferred`（分别对应 `Memory`、`VisionIcon/VisionOcr`、`Inferred`），并按当前 ADR-014 增补 `StaticConfig`：来自图鉴/静态表的基准攻击、羁绊阈值、合成配方等标为 `StaticConfig`，既不冒充本局运行时 `Memory`，也不混入推断值 `Inferred`。

仲裁优先级与降级规则：

| 场景 | 仲裁决策 | 对自动动作的影响 |
| --- | --- | --- |
| 内存结构锚点、值域、两遍代际校验全部通过；视觉抽检一致 | 采用 `memory` 值，`confidence` 保留校准值；视觉结果记 `corroborated=true` | 正常按当前 M 阶段模式放行 |
| 内存锚点/值域失败，只有视觉能读出商店或金币 | 可发布 `source=vision, validForAdviceOnly=true` 的降级只读快照供人参考 | **绝不因视觉“看起来读到了”而恢复 `Armed`**；禁止自动点击。视觉不能替代未验证内存布局的安全证明 |
| 同一时点 `memory` 与 `vision` 对关键字段（商店槽英雄 ID、金币、等级、报价海克斯 ID）不一致，且两者均未过期 | 标记 `EvidenceConflict`（记录双源值、时间戳、confidence）；关键字段标 `valid=false`，不简单用 confidence 大者覆盖 | 立即进入 `DegradedReadOnly` 并清空动作队列；连续两次双源重新一致后仍保持只读，需人工确认或重新走 `Validating` |
| `inferred`（推导连胜、推导强度）与 `memory` 冲突 | 锚点有效的 `memory` 优先，同时累计提取器不一致计数 | 暂停依赖该 `inferred` 指标的策略门控，其余直接观测字段可保留只读 |
| 次要/非关键视觉源过期 | 从交叉验证集剔除并记 `staleEvidenceDropped` | 内存新鲜且锚点正常时维持只读状态；若配置要求双源一致才执行某动作，则该动作保持锁定 |
| 跨子对象时间不一致（商店读完后金币/场景根代际变了） | 本轮冻结作废，不发布半新半旧快照 | 丢弃本轮；连续失败超阈值回 `Validating` |

置信度校准要求：不用固定 `0.99` 掩盖布局风险。`confidence` 来自离线标注集/真机抽检统计（模板匹配在该分辨率的 precision、OCR 在对应字体的准确率）；低置信度只触发“补一次观测”或降级只读，不通过加权平均把两个冲突英雄 ID 揉成答案。

#### 2.7.2 截图 API 的检测面与性能开销（生产默认关闭）

| 方案 | 工作方式与适用场景 | 典型开销来源（需本机实测，非保证值） | 可观测性 / 检测面 | 生产定位 |
| --- | --- | --- | --- | --- |
| GDI `BitBlt` / `PrintWindow` | 抓窗口 DC 或桌面 DC 后复制到 CPU 位图；`PrintWindow` 指定后台窗口绘制 | 全屏 1080p BGRA 约 8 MB/帧，CPU-GPU 同步与内存拷贝常达数 ms～数十 ms；频繁全屏抓再缩放浪费大 | 截图/窗口捕获 API、DC/位图对象可被用户态 hook 或统计；部分渲染路径 `PrintWindow` 黑屏或抓旧帧 | 仅离线夹具或低频诊断；不进默认生产路径 |
| DXGI Desktop Duplication | 复制整个显示器桌面合成帧到 GPU 纹理，再按需拷贝裁剪区域到 staging texture | GPU 纹理复制快，跨 GPU/CPU readback 有同步延迟；典型帧级开销约数 ms 至十几 ms，受帧率与负载影响 | 创建 duplication session、桌面捕获对象与调用序列明确存在；独占全屏/显示模式兼容性受限 | 研究构建可选；只做商店图标核验时只读裁剪 ROI |
| Windows.Graphics.Capture (WGC) | 面向窗口或显示器的捕获会话，通过 DWM 表面与 `Direct3D11CaptureFramePool` 取帧 | WinRT/D3D 互操作、帧池管理与纹理 readback；窗口遮挡/最小化影响帧到达；开销与帧池帧率设置相关 | 捕获会话、帧池、显示亲和性相关状态可被观察；与 SDK “无窗口 DWM 绘制/反截图”是否互相遮挡需实测 | 研究构建可选；实测游戏画面、自家 overlay 与反截图组合下可见性 |

工程结论：
- **事件驱动而非视频流**：只在 `shopEpoch` 变化且稳定后抽检一次，裁 5 个商店头像小矩形做模板特征/哈希匹配；等级与金币只在变化或策略请求前核验。相比 30 fps 全屏 OCR，开销可下降两个数量级；建议目标为单次抽检端到端 `p95 ≤ 20 ms`、平均 CPU `<3%`（本机实测后定基线）。
- **截图排除的双向影响**：自家 overlay 反截图开启可避免自家 UI 被视觉读进去；若抓整桌面，仍需保证 overlay 不遮商店 ROI。验收覆盖 overlay 开/关两组。
- **构建隔离**：视觉采集放独立可选模块/研究 target，正式生产默认 `visionEnabled=false`；默认不落完整截图，只留匹配分数与摘要。截图 API 并非天然“不可被观察”，须按 `docs/03` 的 G 组思路单变量对照验证。
- **视觉与 Overlay 后端相互独立**：按修订后的 ADR-006，SDK DWM 后端主要画文字与几何原语，不依赖屏幕图像图元；因此视觉核验是否读到了自家 overlay，要分别在两套候选 `OverlayBackend`（普通透明置顶窗口 vs SDK DWM）下实测，不能互相外推。

### 2.8 Overlay 与交互细节

| 主题 | 设计要点 | 风险与对策 | 验收 / 性能预算 |
| --- | --- | --- | --- |
| Overlay 后端选择（对齐 ADR-006） | 抽象两个独立 `OverlayBackend`：(A) 普通用户态透明置顶窗口（可点击穿透）；(B) SDK `CvmDraw*` DWM 绘制。用同一组只读建议 UI 分别跑 G4 对照 | (A) 驻留是常规窗口与绘制对象，窗口枚举/截图可见性面不同；(B) 直接改动 `dwm.exe` 的 vtable/模块/EPT 并 hook `dxgi.dll`，退出必须验证 `CvmDrawShutdown` 恢复。两者不预设谁更安全 | 防截屏开关默认关闭单独测；G4 检查桌面/DWM 稳定、退出后 hook/vtable/EPT 恢复、用户真实截图与直播捕获是否受影响。若用 (B)，只用文字+费用色块+星级圆点/角标（图元 ≤3072/直推 ≤640），不承诺画英雄头像图片 |
| 鼠标点击穿透切换 | 默认 overlay 全区域点击穿透（`WS_EX_TRANSPARENT` 或 SDK 对应语义）。仅配置面板打开时把面板矩形设为可命中测试，其余区域仍穿透；关面板或 `Stopping` 立即恢复全穿透 | 切换瞬间点击漏到游戏按钮：打开配置面板时先 `Paused` 清动作队列；面板关闭不触发任何遗留点击 | 穿透开启时 overlay 区域点击 100% 到达测试窗口；关面板后穿透状态恢复 |
| DPI 与多显示器 | 进程声明 Per-Monitor V2；区分屏幕物理像素与客户区逻辑坐标；转换使用实时 DPI + 客户区屏幕原点（若受“不枚举窗口”约束，用单一目标 HWND 查询或标定接口，并同步修订 ADR） | 副屏负坐标、跨屏 DPI 变化使旧坐标失效：每次动作前核对布局指纹（分辨率、客户区原点、DPI、窗口模式） | 100%/125%/150%/200%、负坐标副屏、拖动跨屏后商店与棋盘中心误差 ≤3px |
| 无边框与独占全屏 | 无论选哪个 `OverlayBackend` 都依赖窗口模式与桌面合成/焦点兼容；独占全屏下置顶或 DWM 叠加可能不可见 | 自动执行（M3 起的 Assist/Auto）仅在已验证可见的窗口化/无边框模式开放；独占全屏下 overlay 不可见则停自动（用户失去视觉接管提示） | 窗口↔无边框↔分辨率切换 20 次无残留绘制、无错位点击 |
| Tooltip 与遮挡 | 执行动作时详情浮窗折叠到固定安全边栏，不在商店 5 槽、棋盘落点、海克斯卡上画 tooltip/进度条；空闲鼠标停在安全停靠点，避免触发游戏原生大 tooltip 遮相邻槽 | 自家 UI 污染视觉 ROI；游戏原生 tooltip 挡住待点槽。视觉核验前先将光标移安全位再抓帧 | overlay 开关对比商店 ROI 只存在预期高亮边框差异；执行中目标槽中心无覆盖 |
| 热键冲突与急停 | 热键可配置，启动时报告冲突；规划保留 `F8` 只读/暂停、`Shift+F8` 全停、`F9` 显隐前**必须核对游戏默认键位**（TFT 类游戏中 F 键常绑定刷新/买经验等高频操作，单 F 键极易冲突），另提供不易误触的全局急停组合；急停独立线程/原子标志 | 焦点切换漏热键、游戏内功能键冲突 | 定默认键前完成键位占用核对；模拟绘制线程卡死时急停仍 ≤50 ms 清空动作队列并关自动 |
| 回放与审计 | 环形缓冲保存脱敏 `GameSnapshot`（不含账号标识/完整内存）、`PoolEstimate` 摘要、`Advice` 理由与分数、`ActionPlan` 步骤前置/后置结果、接管事件；带 `schemaVersion` 与 `seed` | 旧 schema 回放不兼容、磁盘无限增长 | 同一录制 + 配置 + seed 重放 10 次，决策与计划哈希 100% 一致；日志滚动上限默认 ≤100 MB |
| 性能预算（建议目标） | 内存周期读沿用 150–300 ms 自适应间隔，相邻字段合并块读；UI 用 `shared_ptr<const GameSnapshot>` 读不可变快照，绘制回调绝不读游戏；策略放工作线程且带时间预算，急停不依赖工作线程响应 | 读频率过高扩大检测面与延迟；站位搜索阻塞 UI | 单轮冻结 `p95 ≤ 40 ms`（不含调度间隔）；普通建议 `p95 ≤ 10 ms`；站位重型搜索异步软预算 `≤50 ms` 且执行前重核 `snapshotSeq`；overlay 30–60 fps（走 SDK DWM 时每帧图元数 ≤3072/直推 ≤640）；工作集增量 `<150 MB` |

### 2.9 静态数据工程：本机缓存实测、字段陷阱与版本绑定

#### 2.9.1 路径与包装格式实测

- 实际缓存目录是 **安装根下**的 `D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\jkchess_hd_Data\Cache\*.json`。`...\x64\package\jkchess_hd_Data\Cache` **不存在**，而 `x64\package\` 下另有 `Cache\` 目录。修订后的 `docs/05` 第 1 节已明确 Unity 数据目录在 `<安装根>\jkchess_hd_Data`（不在 `x64\package` 下），与本实测一致；导入器仍必须显式配置绝对路径并校验文件身份。
- 单文件外层包装统一为 `{ "v": 1, "k": "<来源键/URL>", "t": <毫秒时间戳>, "d": <载荷> }`：
  - `chess.js / trait.js / equip.js / hex.js / mission.js / goop.js / card.js / version-config` 的 `d` 是**需二次 `json.loads` 的字符串**；解出后为 `{version, season, setId, time, data}`（`version-config` 解出为数组）。
  - `jcc/raw-list/mode19s20` 的 `d` **已经是对象** `{time, list}`，不能再次当字符串解析。导入器必须按 `type(d)` 分支并做 schema 校验。
- `jcc-store-index.json` 为 `{v, e}`，`e` 是“缓存文件名 → 毫秒时间戳”的映射，不是内容哈希表。外层 `t`（本批约为 2026-12-20 22:35:34 本地时间）与内层业务时间（静态表多为 `2026-12-17 10:25:51`，`chess.js` 为 `14:57:45`，推荐阵容为 `2026-12-20 15:42:30`）语义不同，二者都要存。

#### 2.9.2 文件、字段与实测数据质量

下表 SHA-256 均为本次对**整个外层缓存文件字节**实测（展示前 16 位，manifest 须记录完整 64 位 hex）：

| 文件（缓存目录内，部分前缀缩写） | 来源键 / 字节数 | SHA-256（前 16 位） | 实测规模与字段 | 导入陷阱与结论 |
| --- | --- | --- | --- | --- |
| `jcc-store-http_file_images_lol_act_jkzlk_js__19_19-xa099f.json` | `.../19.19.3-S20/chess.js` / 639,040 | `53c57ffd9a08ae5b` | `version=19.19.3, season=S20, setId=19, time=2026-12-17 14:57:45`；`data` 475 条（dict key == `id` 字符串），31 个固定字段：`id,name,price,buyPrice,sellPrice,species,class,attackRange,initHP,initMP,maxMP,initAttackDamage,armor,magicResist,attackSpeed,criticalStrikeChance,skillName,skillDesc,skillBriefValue,skillValueDesc,heroPaint,heroType,showHeroTag,picture,picture_little,skillIcon,tftHeroId,mapID,setid` | 含 1～4 星四套 ID（`11550/21550/31550/41550` HP=700/1260/2268/3276、sellPrice=1/3/9/27 强烈支持首位为星级），行数按首位分布 `119/119/119/118`；`price` 全表分布 `{0:15,1:84,2:88,3:68,4:96,5:124}`，1 星行分布 `{0:4,1:21,2:22,3:17,4:24,5:31}`（115 个非 0 费 + 4 个 0 费召唤物定义）。**没有 `pool` 或等级 `odds` 字段，`buyPrice` 全为 `"0"`** |
| `...-8w3z1t.json`（`trait.js`） | `.../19.19.3-S20/trait.js` / 154,327 | `6a6931707db07a5c` | 108 行（key == 行 `id`），19 字段：`id,checkId,name,type,color,level,maxLevel,num,numList,values,picture,icon_dark,prefix,desc,desc2,realDesc,setid,mapID` | 只有 **49 个唯一 `checkId`、49 个唯一名称**：一行是一个档位。`numList` 如 `"2\|4"`，已核对全部 108 行的 `num` 都在自身 `numList` 中（0 不一致）。聚合按 `checkId` 而非行 `id` |
| `...-bm3gpd.json`（`equip.js`） | `.../19.19.3-S20/equip.js` / 109,717 | `e8bc1b3571f3ac3c` | 172 行（key == `id`），17 字段：`EffectType,basicDesc,desc,fetterID,icon,id,mapID,name,picture,picture_little,planID,setID,sort,synthesis1,synthesis2,tftEquipId,type` | `type`：成型装备 39、光明武器 36、神器装备 31、`-1` 22、转职纹章 21、基础装备 10、特殊装备 9、辅助装备 4。55 行 `synthesis1/2` 非 `"0"`，全是基础散件对，产物 **39 成装 + 16 转职纹章**（另 5 个纹章不在这 55 配方内）。22 个 `type="-1"` 是消耗品。`"0"` 为字符串真值，必须判 `!= "0"` |
| `...-y05tbm.json`（`hex.js`） | `.../19.19.3-S20/hex.js` / 176,242 | `4f6d594cceb126f3` | 364 行，10 字段：`id,desc,icon,picture_little,name,level,is_legend,hero_enhancement_type,fetterId,fetterType` | `is_legend` 是 JSON number（如 `0`），`id/level/fetterType` 等多为字符串——解析器需显式类型规则。`desc` 为描述文本，效果强度需离线审定标签 |
| `jcc-store-http_version-config-j6g319.json` | `http/version-config` / 179,951 | `18e3679b6c57d8ba` | `d` 解析后 215 个版本项；`season=="S20"` 共 3 项：`19.19.1`(2026-12-03)、`19.19.2`(2026-12-09)、`19.19.3`(2026-12-16，`is_newest_version=1`，`name="棱彩音乐盛典"`, `mode="19"`) | 引用 `raceurl/joburl/configurl/monsterurl/legendurl/godurl` 等路径，但本地 Cache **未缓存**这些文件；`card.js` 与 `goop.js` 的 `data` 均为 `[]`，不能当卡池表 |
| `jcc-store-jcc_raw-list_mode19s20-oqogui.json` | `jcc/raw-list/mode19s20` / 334,033 | `86753176b8be9784` | 内层 `{time:"2026-12-20 15:42:30", list:[43 条]}`；43 条均 `simulator_edition="19.19.3", simulator_season="S20", mode="19"`；`detail` 含 `levelMap, hero_location, equipment_order, equipment_info, carry_hero_equip_replace, hero_replace, hex_info, early_info, y21_early_heros, y21_metaphase_heros` 等 | 含 CSV 字符串：`equipment_order="1002,1007,..."`、`equipment_id="2028,2025,2034"`、`location="1,2"`；`levelMap` 中 97 个唯一 `hero_id` 全以 `1` 开头（1 星定义 ID）。它只是攻略先验，**不是运行时对局事实** |

#### 2.9.3 本次静态核对新发现的四个关键数据陷阱

1. **`species` 与 `class` 是多值字符串，含分隔符与哨兵**：
   - `species` 有 `"509|511"` 等 7 种管道组合，以及 `"-1"`（15 行）；拆出有效单值后 36 个不同 token。
   - `class` 有 `"352|357"` 等管道组合，以及 `""`（1 行）、`"-1"`（32 行）和 `"0"`（42 行，如 `22567` 萨勒芬妮）。`"-1"/"0"/""` 都不是 `trait.checkId`，确切业务含义须由运行时或官方规则确认。导入器输出 `{traitCheckIds, rawTraitTags, sentinelFlags}` 并保留原值。
   - 装备 `fetterID` 非空 21 个值全部命中 `trait.checkId`；上面缺失于 `checkId` 的 `species/class` 集合恰好只由哨兵 `""/-1/0` 和未拆分的管道串组成，拆管滤哨兵后外键可闭合。
2. **`id`、`mapID`、`setid`、`mode`、`tftHeroId` 不可混用**：
   - `version-config.mode` 与静态表 `setId` 为 `"19"`（配置代号），`season` 为 `"S20"`；而 `chess.js` 行内 `mapID` 是 `1..462` 范围的行变体 ID（同行还有 `setid="19"`），`tftHeroId` 与 `id` 相同且随星级变化。`mapID` 不是玩法 `modeId`，`id` 不是 `PoolKey`。
3. **同名行与形态变体不能按名称合并**：
   - 475 行只有 **96 个唯一 `name`**（本报告脚本对全部 475 个 `v['name']` 去重实测；排除 `price=='0'` 或 `heroType!='0'` 后均为 94 个——并行修订的 ADR-016 正文写了 95 个，与这两种口径都差 1，建议主文档顺手核对修正）。`11550` 与 `11565`（伊莉丝）除 `id/mapID/tftHeroId/showHeroTag` 外属性完全相同，`萨勒芬妮` 有 24 行（多形态 × 多星级）。`showHeroTag=0` 共 84 行，既不能盲删也不能全算独立卡池；同名不同形态（以及名称已区分的 `阿卡丽(K/DA)` 与 `阿卡丽(真实伤害)`）不默认合并池计数，必须用真机商店观察建立“实际商店 `definitionId`（ADR-016 称 `UnitTemplateId`）→ `PoolKey`（ADR-016 称 `ChampionKey`）”映射。
4. **初始卡池数与真实等级概率仍未解决**：
   - 已核对 `chess.js` 全部 31 个字段、`card.js`/`goop.js` 空 `data` 和缓存清单：没有任何字段给出共享池初始张数或各等级费用概率。用真机商店抽样只能做统计一致性检验，不能在小样本下反推出确定卡池数当权威值。
   - 候选本地规则来源（`docs/05` 与 ADR-011 指出，**尚未解析验证其中确有池/概率字段**）：`<安装根>\x64\package\gamefiles\COSAB2022\Windows\...` 下带 `FBAU` 头的 `.cos/.def` 自定义资源包，以及 `<安装根>\x64\package\yxzg\...` 下的 LMDB 形态 `data.mdb`。分析时只复制只读副本到工作区处理，绝不直接运行或修改游戏目录文件；也可对照客户端内配置或官方规则公告。在池数与概率真正解析并交叉核验前，对应条目 `verificationStatus` 必须为 `Unverified`，`Pool` 不得作为实战精确计数放行。

#### 2.9.4 缓存绑定与导入契约

每次导入生成不可变 `StaticDataBundle`，manifest 至少包含：

```json
{
  "schemaVersion": 1,
  "season": "S20",
  "setId": "19",
  "mode": "19",
  "clientDataVersion": "19.19.3",
  "modeName": "棱彩音乐盛典",
  "rulesVersion": "pinned-rules-id-or-unverified",
  "sources": [
    {
      "logicalName": "chess.js",
      "sourceKey": "http/file/.../19.19.3-S20/chess.js",
      "fileSha256": "<64hex>",
      "innerPayloadSha256": "<64hex>",
      "cacheWriteT": 1797777334890,
      "innerTime": "2026-12-17 14:57:45"
    }
  ],
  "coverage": {
    "poolSizesVerified": false,
    "levelOddsVerified": false,
    "runtimeIdMappingVerified": false
  },
  "importerVersion": "<semver-or-git-commit>"
}
```

绑定规则：
1. 加载时核对本机客户端版本（`GameAssembly.dll` 哈希 + 资源/规则版本指纹；热更可能只改 JSON 不改 DLL）与 bundle 适用版本，不匹配则只读停用。
2. 任一源文件哈希、内层 `version/season/setId` 或 `time` 与 manifest 不符，**整包拒绝加载**，不拼接不同版本或不同来源哈希的表。
3. `jcc_raw-list` 推荐阵容单独建 manifest 与更新时间；允许同版本独立刷新模板，但更新后必须重跑外键校验与策略回放，永不写入运行时对局事实。

## 3. 领域模型与模块契约

### 3.1 设计原则：为什么不再用一个扁平 `GameState` / `counter::Snapshot`

1. **消除重复持有与扁平列表歧义**：`docs/00` 的 `ownBoard/ownBench/visibleOthers` 与 `counter::Snapshot` 把同一枚棋子对象复制进多个向量，既没有对手归属，也无法表达“同一实例同时出现在两个索引里”。`GameSnapshot` 顶层按 ID 规范化存放 `units`、`items`，`players` 只保存归属与槽位索引（或按 `ownerId/location` 查询），引用完整性由快照发布前验证器统一检查。
2. **身份三层分离**：`UnitInstanceId`（这一只棋子）→ `DefinitionId`（某一星/形态配置行，如 `21550`）→ `PoolKey`（共享卡池扣除单位）。任何跨层转换都必须查经核验的目录，不做字符串截断或数值除以 10000 猜星级。
3. **按内聚聚合而非逐字段模板泛滥**：`EvidenceMeta` 挂在有共同来源/时序的子结构上（如整个商店快照、单个玩家棋盘观察、单个单位读取批次），跨源易冲突的关键字段（商店槽 ID、金币、海克斯报价）单独携带 `Evidenced<T>`；避免每个 `int` 都包成臃肿模板导致策略代码不可读。
4. **快照不可变、自包含可回放**：发布后 `GameSnapshot` 不修改；记录 `staticBundleId` 与 `rulesVersion`，使半年后的回放仍能加载同一静态目录重现同一概率。
5. **时钟分离**：`timestampMs / lastSeenMs / notBeforeMs` 全部使用本机**单调时钟**（防系统校时/改时导致 TTL 错乱）；墙上时间仅放审计日志单独字段 `wallClockIso`。

### 3.2 核心类型契约（C++20 示意，非修改现有代码）

以下代码表达模块接口边界与字段语义，重点是类型形状而非直接替换文件：

```cpp
namespace jcc::domain {

using PoolKeyId = uint32_t;        // 已核验的共享卡池英雄/形态键，>0
using DefinitionId = uint32_t;     // 具体单位定义行（可能随星级变化），>0
using ItemId = uint32_t;
using TraitCheckId = int32_t;      // 对应 trait.js 的 checkId（不是行 id）
using PlayerId = int64_t;          // 对局内稳定玩家编号（不使用本机昵称作主键）
using UnitInstanceId = uint64_t;   // 对局内实例编号（运行时实体UID映射，不是数组下标）
using ItemInstanceId = uint64_t;

enum class EvidenceSource { Memory, VisionIcon, VisionOcr, Inferred };

struct EvidenceMeta {
    EvidenceSource source = EvidenceSource::Memory;
    double confidence = 0.0;
    int64_t timestampMs = 0;        // 单调时钟
    int64_t freshnessTtlMs = 0;
    std::string evidenceId;         // 关联审计摘要，不是内存指针本身
};

template <class T>
struct Evidenced {
    T value{};
    EvidenceMeta evidence{};
};

// ---------- 静态目录（只读、按版本冻结） ----------

struct UnitDefinition {
    DefinitionId definitionId = 0;
    std::optional<PoolKeyId> poolKey;      // 非共享池或未映射为 nullopt；有效 PoolKeyId 恒 >0
    int star = 1;
    int costTier = 0;                      // 费用档（可扩展，不仅 1..5）
    std::optional<int> shopPrice;          // 购买价：未核验为 nullopt，不能拿 costTier 代替
    std::optional<int> sellPrice;          // 出售所得金：仅展示/卖出预期用
    bool poolEligible = false;             // 是否参与共享卡池抽取（召唤物等为 false）
    std::vector<TraitCheckId> traits;      // 已从 species/class 拆管去哨兵规范化
    double attackRange = 0.0;
};

struct PoolRuleEntry {
    PoolKeyId poolKey = 0;
    int costTier = 0;
    std::optional<int64_t> initialCopies;  // 未权威核验时为 nullopt，严禁填猜的值
    bool verified = false;                 // 是否经权威来源核验
};

struct OddsRow {
    int level = 0;
    std::vector<double> tierProbabilities; // 与 ModeRules.costTiers 对齐，非负、有限、总和≈1
    bool verified = false;
};

struct StarRule {
    int star = 1;
    int mergeArity = 3;                    // 几个同级合成 1 个下一星，按模式核验
    int64_t poolCopiesOut = 0;             // 该星级单位在共享池中占用张数，按规则显式给出
};

struct ModeProfile {
    std::string modeKey;                   // mode + 规则子变体键
    std::string rulesVersion;
    int boardRows = 0, boardCols = 0;
    int benchCapacity = 0;
    int maxLevel = 0;
    int maxStar = 0;
    int maxPopulation = 0;
    int refreshCost = 0;                   // 由快照可覆盖确认
    bool renormalizeEmptyCostBands = true; // 抽空费用档后的规则，需按当前模式核验
    std::vector<int> costTiers;            // 数据驱动费用档，不写死 1..5
    std::map<int, OddsRow> oddsByLevel;    // 动态等级键，不写死 1..11
    std::map<int, StarRule> starRules;
    std::map<PoolKeyId, PoolRuleEntry> poolRules;
};

// ---------- 运行时不可变快照 ----------

enum class PhaseKind {
    Prep, Combat, Carousel, PvE, AugmentSelect, Transition, PostGame, Unknown
};

struct SnapshotHeader {
    int schemaVersion = 1;
    uint64_t snapshotSeq = 0;              // 本地采集器每次成功发布递增（不是游戏内根计数器）
    uint64_t sceneEpoch = 0;               // 本地场景/对局代际：对局标识变化、根对象重建、重启时递增
    uint64_t semanticHash = 0;             // 本轮关键区语义摘要（用于两次短间隔读取一致性核对）
    std::string matchId;
    uint64_t staticBundleId = 0;           // 绑定静态目录与 manifest 哈希
    std::string rulesVersion;
    std::string clientBuildSha256;
    std::string layoutFingerprint;         // 分辨率/DPI/窗口模式/坐标映射版本
    int64_t capturedAtMs = 0;
    bool consistent = false;               // 首尾根代际与引用完整性检查通过
};

struct MatchState {
    std::string modeKey;
    std::string seasonId;
    std::string setId;
    std::string gameModeVariant;           // 特殊模式细分（未知不硬猜）
};

enum class StreakKind { Win, Loss, None, Unknown };
enum class RoundOutcome { Unknown, Win, Loss, PvE, Carousel, Skipped };

struct RoundState {
    int stage = 0;
    int roundInStage = 0;
    uint64_t roundEpoch = 0;               // 客户端逻辑回合序号/代际
    Evidenced<StreakKind> streakKind{StreakKind::Unknown, {}};
    Evidenced<int> streakCount{0, {}};
    RoundOutcome lastOutcome = RoundOutcome::Unknown;
};

struct PhaseState {
    PhaseKind kind = PhaseKind::Unknown;
    int rawClientPhaseCode = 0;            // 原枚举保留用于诊断与版本漂移追踪
    std::optional<int64_t> endsAtMonoMs;
    bool uiMotionActive = true;            // 默认保守：未证明静止前视为有动画
    EvidenceMeta evidence{};
};

enum class SlotAvailability { Available, Sold, Empty, Unknown };

struct ShopSlot {
    int slotIndex = 0;
    SlotAvailability availability = SlotAvailability::Unknown;
    std::optional<DefinitionId> definitionId;
    std::optional<PoolKeyId> poolKey;
    std::optional<int> shopCost;           // 实际购买价，未知为 nullopt
    uint64_t offerToken = 0;               // 由刷新计数/阶段/槽位/语义内容生成，防新旧同名牌混淆
    Evidenced<bool> iconCrossChecked{false, {}};
};

struct ShopState {
    bool locked = false;
    int configuredSlotCount = 0;
    std::optional<int> refreshCost;
    std::optional<int64_t> refreshCounter; // 客户端刷新计数（若存在，可读字段经核验）
    uint64_t shopEpoch = 0;                // 本地商店语义代际：刷新计数或关键语义摘要变化时递增
    std::vector<ShopSlot> slots;
    EvidenceMeta evidence{};
};

struct GridPos {
    int row = 0, col = 0;
    bool operator==(const GridPos&) const = default;
};

enum class UnitOrigin {
    ShopBought, CarouselUnit, Summon, SkillClone, ItemClone, Unknown
};

enum class UnitContainer { Board, Bench, CarouselBoard, Other };

struct UnitLocation {
    UnitContainer container = UnitContainer::Other;
    std::optional<GridPos> boardPos;       // container==Board 时有值
    std::optional<int> benchSlot;          // container==Bench 时有值
};

enum class ItemKind {
    Basic, Completed, Radiant, Artifact, Emblem,
    Support, Special, Consumable, Unknown
};

struct ItemInstance {
    ItemInstanceId id = 0;
    ItemId itemId = 0;
    ItemKind kind = ItemKind::Unknown;
    PlayerId ownerId = 0;
    std::optional<UnitInstanceId> equippedOn; // 空表示在背包/地面/选秀，而非某棋子身上
    std::optional<int> inventorySlot;
    EvidenceMeta evidence{};
};

struct UnitInstance {
    UnitInstanceId id = 0;                 // 规范化实例键（同轮去重+跨轮追踪结果）
    std::optional<uint64_t> runtimeEntityUid;
    DefinitionId definitionId = 0;
    std::optional<PoolKeyId> poolKey;      // 静态目录已核验映射才有值
    int star = 1;
    UnitOrigin origin = UnitOrigin::Unknown;
    PlayerId ownerId = 0;                  // 归属玩家；中立选秀/野怪使用保留 PlayerId
    UnitLocation location{};
    std::vector<ItemInstanceId> equippedItemIds; // 指向顶层 items，不内嵌复制
    std::optional<double> hp, maxHp, shield;
    std::optional<double> mana, maxMana;
    bool occupiesPopulation = true;        // 召唤物/特殊实体由规则决定
    EvidenceMeta evidence{};
    // 池消耗张数不直接信原始内存：由 PoolRules::copiesOut(poolKey, star, origin) 计算
};

enum class PlacementIntelSource { NotObserved, Observed, EliminatedConfirmed };

struct PlayerState {
    PlayerId playerId = 0;
    bool isLocalPlayer = false;
    bool alive = true;
    PlacementIntelSource placementState = PlacementIntelSource::NotObserved;
    int placement = 0;                     // 仅 placementState==Observed 有效
    std::optional<int> hp;
    std::optional<int> level;
    std::optional<int> gold;               // 对手金币通常不可见：保持 nullopt
    std::optional<int> exp;
    std::optional<int> populationCap;      // 与 level 分离，支持加人口强化
    int benchCapacity = 0;
    std::vector<UnitInstanceId> boardUnitIds;
    std::vector<UnitInstanceId> benchUnitIds;
    // 对手专属时效（本机玩家字段忽略这些年龄限制但仍受单轮一致性约束）
    bool boardObserved = false;
    bool benchObserved = false;
    int64_t lastSeenBoardMs = 0;
    int64_t lastSeenBenchMs = 0;
    int64_t boardFreshnessTtlMs = 0;
    int64_t benchFreshnessTtlMs = 0;
    std::optional<int64_t> eliminatedAtMonoMs;
};

struct AugmentOffer {
    int slotIndex = 0;
    std::optional<uint32_t> augmentId;         // 对应 hex.js 的 id
    Evidenced<bool> iconCrossChecked{false, {}};
};

struct AugmentState {
    std::vector<uint32_t> selectedAugmentIds;
    std::vector<AugmentOffer> currentOffers;
    uint64_t offerEpoch = 0;                   // 本地报价代际（强化报价语义变化时递增）
    std::optional<int64_t> choiceDeadlineMonoMs;
    std::optional<int> remainingOfferRerolls;
    EvidenceMeta evidence{};
};

struct TraitSummary {
    TraitCheckId checkId = 0;
    int effectiveCount = 0;
    std::optional<int> activeThreshold;
    std::optional<int> nextThreshold;
    int activeLevelIndex = 0;              // 0 表示未激活
};

struct EvidenceBundle {
    std::vector<EvidenceMeta> sources;
    std::vector<std::string> conflicts;    // 字段路径 + 冲突说明，空表示无已知冲突
    std::vector<std::string> droppedStale; // 因 TTL 过期被排除的次要证据
};

struct GameSnapshot {
    SnapshotHeader header{};
    MatchState match{};
    RoundState round{};
    PhaseState phase{};
    ShopState shop{};
    std::map<PlayerId, PlayerState> players{};             // 含本机玩家（isLocalPlayer=true）
    std::map<UnitInstanceId, UnitInstance> units{};        // 规范化实体表
    std::map<ItemInstanceId, ItemInstance> items{};
    AugmentState augments{};
    std::vector<TraitSummary> traits;                      // 本机上场单位羁绊汇总（字段路径由静态表可溯）
    EvidenceBundle evidence{};
    bool isFreshForAction(int64_t nowMonoMs) const;        // 检查整体年龄与各必需字段 TTL
};

// ---------- 卡池区间估计（替换伪精确 remaining(id)） ----------

enum class EstimateStatus {
    Ok, PoolSizeUnverified, OddsUnavailable, PartialCoverage, Inconsistent, UnsupportedMode
};

struct IntInterval {
    int64_t lower = 0;
    int64_t upper = 0;
};

struct ProbabilityInterval {
    double lower = 0.0;
    double upper = 0.0;
};

struct ChampionPoolEstimate {
    PoolKeyId poolKey = 0;
    EstimateStatus status = EstimateStatus::PoolSizeUnverified;
    std::optional<int64_t> initialCopies;
    int64_t visibleOutCopies = 0;          // 当前已知有效持有（去重后）占用的一星等效池张数
    int64_t unknownOutUpper = 0;           // 未侦查对手等来源可能额外占用的上界
    IntInterval remainingCopies{0, 0};     // 服务器剩余确定性包络区间
    std::optional<ProbabilityInterval> singleSlotChance;       // odds 未定义时 nullopt
    std::optional<ProbabilityInterval> shopAtLeastOneChance;   // 默认 slots 取快照有效槽数
};

struct PoolEstimate {
    uint64_t sourceSnapshotSeq = 0;
    int64_t generatedAtMonoMs = 0;
    int playerLevel = 0;
    EstimateStatus oddsStatus = EstimateStatus::OddsUnavailable;
    std::vector<double> effectiveTierOdds; // 仅在 oddsStatus 可用时有意义（展示用）
    std::map<PoolKeyId, ChampionPoolEstimate> byChampion;
    std::map<int, IntInterval> remainingByCostTier;
    double opponentBoardCoverage = 0.0;    // 新鲜且含备战席确认的对手比例
    int freshScoutedOpponents = 0;
    int aliveOpponents = 0;
    std::vector<std::string> modelAssumptions; // 如档内均匀无放回、空档重归一化规则等
};

// 概率引擎纯函数：n>=1, shopSlots>=1；概率/池数据不可用时返回 nullopt 而非伪造 0 概率
std::optional<ProbabilityInterval> computeShopHitChance(
    const PoolEstimate& pool, PoolKeyId key, int n, int shopSlots);

} // namespace jcc::domain
```

概率计算由无状态纯函数 `computeShopHitChance` 承担（声明紧随 `PoolEstimate` 结构体），值类型 `PoolEstimate` 只保存已计算的展示快照或按需查询结果，避免数据结构与概率规则互相持有引用。

#### `DecisionContext`、`Advice` 与授权上下文

```cpp
namespace jcc::strategy {

struct LineupPlanState {
    std::string activeTemplateId;
    std::vector<std::string> candidateTemplateIds; // Top-K 候选转型模板
    std::vector<PoolKeyId> coreCarryKeys;
    std::map<PoolKeyId, int> desiredStarByKey;
    std::vector<ItemId> coreItemPriority;          // 有序核心成装优先级
    std::map<ItemId, double> itemFitScore;         // 离线/配置给出的适配权重
    int hysteresisSwitchMarginBp = 0;              // 转型滞回阈值（万分比/模型分）
};

struct EconomyModelView {
    std::function<int(int gold, const GameSnapshot&)> interestFor; // 纯函数，来自 ModeRules
    std::map<int, int> xpNeededByLevel;
    std::optional<int> xpCostGold;
    std::optional<int> xpGainAmount;
    std::optional<int> p90DamageNextLoss;        // source=inferred 的保守估计
    int minHpFloor = 1;
};

struct AutoPickConfig {
    bool enabled = false;
    std::vector<PoolKeyId> wishlist;             // 有序，下标即优先级
    std::map<PoolKeyId, int> targetStarByKey;    // 支持 2 星停、3 星停，替代硬编码 9
    int goldFloor = 0;
    bool allowTwoStarMerge = true;
    bool allowChainMergeForBench = true;
    enum class ShopLockPolicy { AllowBuyDoNotAutoUnlock, BlockWhileLocked } shopLockPolicy =
        ShopLockPolicy::AllowBuyDoNotAutoUnlock;
    std::optional<int> maxActionsPerStage;       // nullopt=未启用；有值时必须 >=1，消除“0 是无限还是禁止”歧义
};

struct RollConfig {
    bool enabled = false;
    std::vector<PoolKeyId> targetKeys;
    int goldFloor = 0;
    std::optional<int> maxRefreshesPerStage;     // 同上：启用自动刷新时必须有 >=1 的有限上限
    std::vector<int> allowedStages;
    std::vector<int> allowedLevels;
    int64_t refreshCooldownMinMs = 0;
    int64_t refreshCooldownMaxMs = 0;
    double minHitProbabilityLower = 0.0;
};

enum class PermissionClass {
    ReversiblePosition,
    ShopEconomy,
    LoadoutCommit,
    IrreversibleScarce
};

struct ActionGrant {
    PermissionClass permissionClass = PermissionClass::IrreversibleScarce;
    bool enabled = false;
    std::string matchId;                         // 只对签发时的对局有效
    int64_t expiresAtMonoMs = 0;                 // 到期自动失效
    int maxActionsPerStage = 0;
};

struct RiskBudget {
    int maxGoldSpendThisStage = 0;
    int remainingActionsThisStage = 0;
    int minGoldAfterAction = 0;
    int minHpFloor = 1;
};

struct DecisionContext {
    std::shared_ptr<const domain::GameSnapshot> snapshot;
    std::shared_ptr<const domain::ModeProfile> rules;       // 与 snapshot.header 绑定同一版本
    domain::PoolEstimate pool;
    LineupPlanState lineup;
    EconomyModelView economy;
    AutoPickConfig autoPick;
    RollConfig roll;
    RiskBudget riskBudget;
    std::vector<ActionGrant> grants;
    int actionsAlreadyDoneThisStage = 0;
    int64_t nowMonoMs = 0;
    uint64_t randomSeed = 0;                     // 显式种子，保证策略纯函数可回放
};

enum class AdviceKind {
    BuyShopSlot, RefreshShop, HoldForInterest, BuyXp, LockShop,
    PositionAdjustment, EquipItem, CombineItems, PickCarouselTarget,
    PickAugment, PivotComposition, SellUnitSuggestion, ReforgeItemSuggestion
};

enum class ReasonCode {
    WishlistPriority, CompletesStarMerge, FreesBenchSlot, TargetStarReached,
    BelowGoldFloor, BenchWouldOverflow, ContestedByOpponents, OddsUnavailable,
    PoolIntervalTooWide, OpponentSnapshotStale, EconomyInterestBreakpoint,
    StageBudgetReached, HpRiskTooHigh, TemplateFitImproved, EvidenceConflict
};

struct UtilityInterval {
    double lower = 0.0, upper = 0.0;
};

struct Advice {
    std::string adviceId;
    AdviceKind kind = AdviceKind::HoldForInterest;
    uint64_t basedOnSnapshotSeq = 0;
    int64_t createdAtMonoMs = 0;
    int64_t expiresAtMonoMs = 0;
    // 类型化建议目标：槽位 / 单位 / 装备 / 站位移动等，不塞进无类型的 map<string,string>
    std::variant<
        std::monostate,
        int,                                     // shop slotIndex 或 augment offer slot（由 kind 区分并校验范围）
        domain::UnitInstanceId,
        std::pair<domain::UnitInstanceId, domain::GridPos>,
        std::pair<domain::ItemInstanceId, domain::UnitInstanceId>,
        domain::PoolKeyId
    > target;
    UtilityInterval expectedUtility;
    int estimatedGoldCost = 0;
    double confidence = 0.0;
    domain::ProbabilityInterval supportingProbability{0.0, 0.0};
    std::vector<ReasonCode> reasonCodes;         // 机器可读，测试可精确断言
    std::string explanationZh;                   // 人类可读理由（UI 直接展示）
    domain::PermissionClass requiredPermission = domain::PermissionClass::ShopEconomy;
    std::vector<std::string> blockers;           // 非空表示当前不可自动执行，仅作展示建议
};

} // namespace jcc::strategy
```

注意：`EconomyModelView` 中的 `std::function` 只适合运行时内存内调用；写回放文件时存 `rulesVersion` 与规则参数表，不序列化 lambda。所有“上限/底线”字段在 schema 校验阶段统一检查非负与有限上限，拒绝负数配置静默通过。

#### `ActionIntent`、`ActionPlan` 与 `executeStep` 契约

```cpp
namespace jcc::execution {

using domain::UnitInstanceId;
using domain::ItemInstanceId;
using domain::GridPos;

// ---- 类型化动作载荷：不接收裸屏幕坐标作为领域意图 ----
struct BuyShopSlot {
    int slotIndex = 0;
    std::optional<domain::PoolKeyId> expectedPoolKey;
    std::optional<domain::DefinitionId> expectedDefinitionId;
    uint64_t expectedShopEpoch = 0;
    uint64_t expectedOfferToken = 0;     // 防刷新后同槽同名牌误买
    int maxShopPrice = 0;              // 防价格字段突变导致超预算购买
    int minGoldAfter = 0;
};

struct RefreshShop {
    uint64_t expectedShopEpoch = 0;
    int maxRefreshCost = 0;
    int minGoldAfter = 0;
    bool allowedWhileShopLocked = false; // 默认 false：锁店时绝不自动解锁/刷新
};

struct ToggleShopLock {
    bool desiredLocked = false;
    uint64_t expectedShopEpoch = 0;
};

struct BuyXp {
    int expectedCurrentLevel = 0;
    int maxGoldCost = 0;
    int minGoldAfter = 0;
    uint64_t expectedShopEpoch = 0;
};

struct MoveUnit {                      // 也支持 to 为已占格时交换，precondition 显式写明
    UnitInstanceId unitId = 0;
    GridPos expectedFrom;
    GridPos to;
    bool allowSwapWithOccupant = false;
};

struct EquipItem {
    ItemInstanceId itemId = 0;
    UnitInstanceId targetUnitId = 0;
    int expectedResultItemCountOnUnit = 0;
};

struct CombineItems {
    ItemInstanceId firstItemId = 0;
    ItemInstanceId secondItemId = 0;
    domain::ItemId expectedResultItemId = 0;
};

struct PickCarouselTarget {
    std::optional<domain::DefinitionId> targetUnitDefinitionId;
    std::optional<domain::ItemId> requiredAttachedItemId;
    int64_t latestContactMonoMs = 0;     // 超过该时刻必须停止追逐
};

struct PickAugment {
    int offerSlotIndex = 0;
    uint32_t expectedAugmentId = 0;
    uint64_t expectedOfferEpoch = 0;
};

struct RerollAugmentOffers {
    uint64_t expectedOfferEpoch = 0;
    int maxCost = 0;
};

struct SellUnit {                      // IrreversibleScarce，默认策略层根本不生成
    UnitInstanceId unitId = 0;
    std::optional<domain::PoolKeyId> expectedPoolKey;
    int expectedStar = 1;
    int expectedSellGold = 0;
};

struct ReforgeItem {
    ItemInstanceId itemId = 0;
    std::optional<domain::ItemId> expectedItemId;
};

struct UseConsumable {
    ItemInstanceId consumableInstanceId = 0;
    std::optional<UnitInstanceId> targetUnitId; // 如复制器指定目标；锻造器类无单位目标
    domain::ItemId expectedConsumableItemId = 0;
};

using ActionPayload = std::variant<
    BuyShopSlot, RefreshShop, ToggleShopLock, BuyXp,
    MoveUnit, EquipItem, CombineItems, PickCarouselTarget,
    PickAugment, RerollAugmentOffers, SellUnit, ReforgeItem, UseConsumable
>;

struct ActionIntent {
    std::string intentId;
    ActionPayload payload;
    uint64_t expectedSceneEpoch = 0;
    uint64_t expectedSnapshotSeq = 0;    // 生成意图时的本地快照发布序号
    int64_t notBeforeMonoMs = 0;         // 反应延迟/冷却/动画稳定窗口之后
    int64_t deadlineMonoMs = 0;          // 最晚执行时刻，过期直接丢弃不重排
    domain::PermissionClass permissionClass = domain::PermissionClass::IrreversibleScarce;
};

// ---- 可序列化的前置/后置谓词（不用无法审计的 lambda） ----
enum class ConditionKind {
    SnapshotFresh, SceneMatches, PhaseIn, ShopEpochMatches, OfferTokenMatches, OfferEpochMatches,
    LastCheckSemanticHashMatches, SlotStillMatchesExpected, SlotAvailabilityIs, GoldAtLeastAfter, UnitAtBoardPos,
    UnitHasItemId, UnitEquipSlotFree, ItemsStillAtLocations, AugmentSelectedAndModalClosed,
    ItemRecipeResultMatches, NoUserInputSincePlanStart, LayoutFingerprintMatches
};

struct Condition {
    ConditionKind kind;
    // 按 kind 解释的类型化参数（整数、字符串、坐标、ID 集合等）
    std::variant<int64_t, std::string, GridPos, std::pair<int, int>, std::vector<int64_t>> arg;
};

struct TrajectoryOptions {
    int minDurationMs = 120, maxDurationMs = 240;
    int endpointJitterPxMax = 1;         // 只在命中框内部小范围扰动，禁止偏出目标按钮
    uint64_t seed = 0;
};

struct ExecuteStepSpec {
    enum class Backend { KernelInputBackend }; // 正式版唯一后端；纯建议不创建 ActionPlan 执行实例
    Backend backend = Backend::KernelInputBackend;
    // 屏幕坐标不写死在计划里：由 LayoutResolver 在执行瞬间从逻辑目标解算并做安全框校验
    std::vector<std::string> orderedSubActions;  // 如 MoveToTarget / LeftDown / MovePath / LeftUp
    TrajectoryOptions trajectory;
    bool abortIfCursorMovedByUser = true;
};

enum class CompensationKind { None, RestoreCursorPositionOnly, SwapBackIfStillSamePositions };
// 说明：不把“卖掉刚买的棋子”做成通用自动补偿——卖棋子同样触发权限、返还金按 sellPrice、
// 且可能失败或改变阵容。只有明确授权且低风险的场景才声明有限补偿。

struct CompensationSpec {
    CompensationKind kind = CompensationKind::None;
    std::string explanation;
    bool requiresHumanApproval = true;
};

struct ActionStep {
    std::string stepId;
    ActionIntent intent;
    std::vector<Condition> preconditions;  // 执行输入前，基于最新冻结状态逐条求值
    ExecuteStepSpec executeStep;           // 如何执行（输入后端、子动作、轨迹参数）
    std::vector<Condition> postcondition;  // 执行后重新冻结必须满足的状态谓词
    int timeoutMs = 1500;                  // 等待后置条件成立的最长时间，超时禁止补点
    std::optional<CompensationSpec> compensation;
    domain::PermissionClass permissionClass = domain::PermissionClass::IrreversibleScarce;
    int maxAttempts = 1;                   // 非幂等动作硬编码策略只允许 1，UI 不提供改成连点的配置
};

struct ActionPlan {
    std::string planId;
    uint64_t basedOnSnapshotSeq = 0;
    uint64_t sceneEpoch = 0;
    int64_t createdAtMonoMs = 0;
    int64_t validUntilMonoMs = 0;          // 计划整体最短保鲜期（不跨准备/战斗阶段存活）
    std::vector<ActionStep> steps;         // 严格串行执行；任一步失败默认中止整个计划
    bool abortRemainingOnStepFailure = true;
    bool requireFreshSnapshotPerStep = true;
};

} // namespace jcc::execution
```

**权限不可自报原则**：`ActionIntent.permissionClass` 与 `ActionStep.permissionClass` 不能信任策略调用方填写，必须在 `PolicyGate` 内通过 `permissionFor(ActionPayload)` 中心函数根据 `variant` 的具体类型强制推导（例如 `SellUnit/ReforgeItem/UseConsumable` 永远映射 `IrreversibleScarce`）。执行器在调用任何输入接口前再次独立核对 `PolicyGate` 签发的有效 `ActionGrant`（对局 ID、有效期、每阶段剩余次数），形成纵深防御。

### 3.3 模块契约与调用边界

| 模块（建议落地目录） | 输入 | 输出 | 失败 / 并发 / 时序契约 |
| --- | --- | --- | --- |
| `data::StaticCatalog`（`src/data`） | `StaticDataBundle` 目录路径、期望 `clientBuild` | 只读 `UnitDefinition / ItemDefinition / TraitDef / RecipeGraph / ModeProfile` | 哈希或 schema 校验失败抛加载错误并拒绝激活；不在运行时读取网页缓存拼表；对外只暴露规范化映射，不暴露原始中文 type 字符串判断 |
| `game::SnapshotReader`（内存读取器，只依赖 ADR-007 的 `IReadBackend`） | 只读后端、已验证 `offsets.json`、本地 `sceneEpoch` 与上轮关键字段 `semanticHash` | `std::expected<RawSnapshotDraft, ReadError>` | 任一必需字段读失败整轮失败（禁用 `readOr` 补 0）；按 ADR-015 在准备期做“读一轮 → 短间隔复读关键区 → `semanticHash` 一致且场景/PID/CR3 未变才发布”，丢弃突变半帧；只产 `source=memory` 原始观测，不做策略 |
| `vision::Probe`（可选研究模块） | 触发原因（商店代际变化/抽检请求）、ROI 布局描述 | 带 `source=vision` 的局部观测（5 槽 ID 候选与置信度、金币/等级 OCR 候选） | 独立线程、事件驱动限频；失败只记 `ProbeUnavailable` 不阻塞主只读循环；默认生产不加载 |
| `game::StateArbiter` | 同一时刻窗口内的内存草稿、可选视觉证据、上一份已发布快照（仅用于追踪实例连续性，**不沿用旧值填当前空位**） | `PublishedState{shared_ptr<const GameSnapshot>, StateHealth}`；`StateHealth ∈ Healthy, DegradedReadOnly, Invalid` | 双源关键字段冲突或一致性检查失败 → `DegradedReadOnly` 并通知取消所有在途 `ActionPlan`；实例跨轮匹配使用运行时 UID 或明确槽位规则，不用模糊同名合并不同实例 |
| `counter::PoolEstimator`（替代/包裹旧 `Pool`） | `GameSnapshot` 或投影视图、`ModeProfile`、概率引擎 | `PoolEstimate` | 纯函数；输入含 `Unverified` 池数或缺该等级 odds 时如实返回对应 `EstimateStatus`；永不返回负区间或 `lower>upper`（触发断言与测试） |
| `strategy::Advisor`（含经济、阵容、装备、站位模块） | `DecisionContext` | `std::vector<Advice>`（含 `Hold` 基线与理由码） | 无副作用纯函数（随机只来自 `randomSeed`）；同输入+同 seed 输出字节级确定；不访问驱动、不访问时钟全局单例（时间从 context 来） |
| `policy::PolicyGate` | `Advice` / 提议 `ActionPlan`、当前授权令牌、本阶段执行账本、当前最新快照 | `ApprovedPlan` 或 `Denial{reasonCodes}` | 强制把 `Advice` 转为类型化 `ActionIntent` 并绑定最新代际；推导权限类、校验 TTL/对局/阶段预算/白名单；`SellUnit/ReforgeItem` 无独立显式授权直接拒绝 |
| `execution::PlanExecutor` | `ApprovedPlan`、最新快照订阅、急停原子标志、用户输入事件源 | 异步 `StepExecutionEvent` 流（Started/PreconditionFailed/InputDispatched/PostconditionMet/Timeout/Aborted） | 单线程串行队列；按 ADR-015 走 `Prepare → LastCheck → Dispatch → AwaitPostcondition`：每步基于最新冻结求值 `preconditions`，`LastCheck` 核对 `offerToken`、语义摘要与布局指纹后**立即**调用 `executeStep`，随后在 `timeoutMs` 内等 `postcondition`；失败清空剩余队列回只读，承认网络/乐观 UI 延迟下无绝对事务原子性，绝不盲重试；急停立即停止后续输入 |
| `ui::OverlayPresenter` / `app::Controller` | 不可变快照、`PoolEstimate`、`Advice`、运行状态、审计摘要 | 绘制帧、用户配置命令、授权开关命令 | 绘制回调只读快照不读游戏；配置非法拒绝加载并指出字段；所有状态迁移写本地审计 |
| `audit::ReplayStore` | 脱敏快照、配置版本、随机种子、建议与步骤事件 | 可检索回放文件、确定性重放结果 | 默认关原始截图与大块内存转储；带 `schemaVersion` 迁移与文件大小配额 |

### 3.4 应用状态机与多源降级衔接（细化 `docs/00` 第 6 节）

现有线性状态 `Detached → Validating → ReadOnly → Armed → Paused → Stopping` 不够用，因为“多源证据冲突”与“某一项自动化权限开启”不是简单的暂停。建议保留顶层生命周期，但把 `Armed` 改为**按能力细分的授权集合**，并显式加入 `DegradedReadOnly`：

能力标签统一对齐 ADR-013 的四层演进语言：`Observe`（只读展示）与 `Advise`（建议层）对应本报告 M2；`Assist`（用户按热键或确认按钮，由工具执行**当前这一条**建议）是 M2→M3 的过渡形态；`Auto`（单独验证过的子模块在硬上限内自动跑）对应 M3 的单动作自动开关与 M4 多步受限循环。四者授权互不捆绑。

```text
Detached
  → Validating               校验驱动、只读接口、客户端/资源版本、静态 bundle 哈希、布局指纹
  → ReadOnly                 发布 GameSnapshot + PoolEstimate + Advice（M2 产品的长期默认形态）
      ↔ DegradedReadOnly     双源冲突 / 部分 TTL 过期 / 非致命一致性异常：清空动作队列，继续有限只读
  → ActionCapable            仅当用户显式开启某一项能力授权（如单动作买牌）且全部前置检查通过
      ↔ Paused               焦点离开、动画过渡、窗口/DPI 变化、用户鼠标键盘活动、读失败未达阈值
      → ReadOnly             用户撤销授权、计划后置失败、过期动作丢弃后清理完成
  → Stopping                 清空队列、撤销全部 grant、停止绘制、关闭输入与驱动会话
```

转换不变量：
- 从 `DegradedReadOnly` 或 `Paused` 恢复动作能力，**不直接跳回原 Armed 状态**；必须经过完整重新冻结、连续一致检查与用户配置中的恢复策略（建议默认人工恢复）。
- `panic`（急停）是一条从任意状态出发的异步边：设置原子停止位 → 递增队列 epoch 使排队意图全部失效 → 关闭各功能 grant → 回到只读/停止流程；不依赖驱动读成功或策略线程响应。
- 两套状态分开展示：UI 顶部同时显示“数据健康度（Healthy/Degraded/Stale）”与“自动化权限（SuggestOnly/单买已授权/D牌未授权/站位未授权）”，避免用户看到绿色 Ready 就以为所有动作都已解锁。

### 3.5 从旧 `counter::Pool` / `pick::Picker` 的迁移适配

在 M0/M1 过渡期间，可暂时保留旧类供离线回归，但生产路径通过唯一适配层隔离：

```text
GameSnapshot (不可变, 含对手归属/TTL)
    │  toCounterProjection(snapshot, rules, nowMonoMs) —— 过滤非池实体、淘汰者、过期无效项并去重
    ▼
CounterProjection { shopView, ownedByPoolKeyWithStarVector, opponentCoverage, poolKeyRemainingIntervals, oddsRow }
    │  新 PoolEstimator / PickEvaluator（纯函数）
    ▼
PoolEstimate + vector<Advice>
```

旧 `Pool::recount(const Snapshot&)` 在适配完成前标记为“仅限离线兼容测试”，不再由主控制器直接调用；`pick::Picker::decide` 同样只在新 `PickEvaluator` 外包一层兼容壳，避免两套决策逻辑同时存活产生分歧。

## 4. 概率模型修正与单元测试清单

### 4.1 先区分四种完全不同的“查不到”状态

现有代码用 `slotChance==0`、`refreshesToHit==inf` 混杂表达多种语义，策略无法区分“这张卡池里真没了”与“我根本没有当前等级概率”。新接口必须返回显式状态：

| 状态 | 触发条件 | 概率字段 | 对决策的含义 |
| --- | --- | --- | --- |
| `OddsUnavailable` | 当前精确 `level` 在 `oddsByLevel` 中不存在、未通过核验或概率和非法 | `nullopt` | 禁止给搜卡期望值与自动 D 牌建议；UI 显示“该等级概率未配置/未核验”，**不回退其他等级** |
| `TargetOutOfPool` | 概率已知，但该 `PoolKey` 的可用剩余上界为 0（或点估计模型中 `R_i=0`） | `0.0` | 在当前静态池快照下刷不出；提示“当前已知池占用下不可达，卖出/淘汰回流后可能改变”，而不是绝对“永远刷不到” |
| `UnreachableAtThisLevel` | 当前等级该费用档概率为 0（如 1 级刷 5 费档），且剩余 `R_i>0` | `0.0` | 当前等级该档权重为 0；若升级可解锁该档，给出“升到的等级后概率变为多少”（前提升级后等级行已核验） |
| `PoolDrained` / `InvalidPool` | 所有可达费用档库存 `T_t` 都为 0（或观测库存大于初始池违反不变量） | 全空池时按模型为 `0.0` 并带状态；库存矛盾时 `nullopt` + `Inconsistent` | 全空池防止分母为 0；库存矛盾触发只读降级，不能用 `max(0,…)` 掩盖 |

### 4.2 动态费用档与精确等级概率表

- 费用档数量 `m = ModeProfile.costTiers.size()`，用 `std::vector<double>` 表示概率，**不写死 `kMaxTier=5`**，也不写死 1..11 级（本机娱乐模式存在 4 星单位，未来模式也可能调整等级/费用结构）。
- 等级概率表用 `std::map<int, OddsRow>`（或哈希表）精确查找 `level`：
  - 校验 `level >= 1`（具体有效范围由规则表声明），`odds` 长度为 `m`，每个元素 `std::isfinite(p) && p >= 0`，`abs(sum - 1.0) <= eps`（如配置百分比则先统一转小数并规定 `eps=1e-6` 或明确的舍入规则）。
  - 只有 `verified=true` 且哈希绑定的行可用于自动策略；未定义等级返回 `OddsUnavailable`。
- 单槽边际概率（在给定费用档抽取规则下）：
  - 设当前等级已核验原始档位概率为 `w_t`，剩余库存 `T_t`（当前费用档非空总张数）、目标英雄剩余 `R_i`（且属于档 `t`）。
  - 若已核验规则为“抽空费用档后按剩余非空档重归一化”，令可达档集合 `A = {t : T_t > 0, w_t > 0}`，`W = Σ_{t∈A} w_t`；当 `W>0` 时有效档位概率 `w'_t = w_t / W`（`t∈A`，其余为 0）。
  - 档内默认均匀抽取（若某类卡有额外抽取权重 `a_j`，则分母改为 `Σ_{j∈t} a_j R_j`，分子用 `a_i R_i`）：
    `p_slot(i) = w'_t · R_i / T_t`。
  - `renormalizeEmptyCostBands` 是 `ModeProfile` 的显式规则字段，在真机/权威规则确认前作为 `modelAssumptions` 展示，不宣称对所有赛季通用。

### 4.3 多槽无放回精确模型（给 `≥1` 也给 `≥n`）

商店 `S` 个有效槽（`S` 来自快照/模式配置，不恒等于 5）若满足两个明确假设：
- **A1（档位选择假设）**：每个槽独立按 `w'` 抽取费用档；
- **A2（档内抽取假设）**：同一费用档内的多张卡在多个槽之间**无放回均匀抽取**（同一商店内其他特殊去重/保底规则若存在，则需扩展转移模型，不隐瞒假设）。

记 `k = (k_1,...,k_m)` 为 5（或 `S`）个槽中落入各费用档的次数向量，则：

1. **档次数向量的概率**（多项分布）：

   `P(K = k) = (S! / ∏_{t=1}^m k_t!) · ∏_{t=1}^m (w'_t)^{k_t}`

2. **给定 `k` 时，目标英雄共出现 `x` 张的条件分布**：

   因为各费用档是不同的实体卡集合，给定 `k` 后各档抽取互相独立。档 `t` 中抽出 `x_t` 张目标的概率是超几何分布：

   `h(x_t ; T_t, R_i, k_t) = C(R_i, x_t) · C(T_t - R_i, k_t - x_t) / C(T_t, k_t)`

   （按组合数约定，当 `x_t<0`、`x_t>R_i` 或 `k_t-x_t > T_t-R_i` 时该项为 0。）

   因此 `P(X = x | K = k) = Σ_{x_1+...+x_m = x} ∏_{t=1}^m h(x_t ; T_t, R_i, k_t)`。

3. **边际总分布与至少 `n` 张概率**：

   `P(X = x) = Σ_{k : Σ k_t = S, 0 ≤ k_t ≤ S} P(K = k) · P(X = x | K = k)`，

   `P(X ≥ n) = Σ_{x=n}^{S} P(X = x)`（当 `n > min(R_i, S)` 时直接返回精确 `0.0`）。

**计算复杂度**：当 `S=5, m=5` 时，满足 `Σk_t=5` 的非负整数向量 `k` 只有 `C(5+5-1, 5-1) = C(8,4) = 70` 个！对每一个 `k`，`x_t` 的取值至多 `0..min(k_t,R_i)`，且总和不超过 `S=5`，合法 `x` 组合也很少。组合数用 `long double` 预算帕斯卡表（或对更大池用对数域 `lgamma` 并交叉验证）计算。整个计算无需蒙特卡洛即得机器精度结果，桌面端耗时可忽略。

**已经用独立暴力枚举脚本验证过的三组精确数值（可直接写入单测）**：

| 场景参数 | 精确理论值（分数 / 小数） | 旧独立公式结果 | 差异说明 |
| --- | --- | --- | --- |
| 单档 `w=100%`，`T=10, R=1`，`S=5` | `P(X=0)=1/2`，`P(X=1)=1/2`，`P(X≥1)=1/2 = 0.5` | `1-(1-0.1)^5 = 0.40951` | 单档无放回下精确命中严格更高：由于 `C(T-R,S)/C(T,S) ≤ ((T-R)/T)^S`，旧公式低估达一张概率 9.049 个百分点 |
| 两档 `w=(0.5,0.5)`，`T=(10,10)`，目标在两档剩余 `(R_1,R_2)=(2,1)`，`S=2` | `P(X=0)=161/225`，`P(X=1)=121/450`，`P(X=2)=7/450`；`P(X≥1)=64/225 ≈ 0.2844444444` | 单槽边际 `p=0.15`，`1-0.85^2 = 0.2775` | 已用 10×10 标号卡牌暴力枚举核对三个概率逐项一致；分布总和恰为 1 |
| 单档 `w=100%`，`T=20, R=6`，`S=5`（求“一店出 3 张”） | `P(X≥3)=509/3876 ≈ 0.1313209494`（其中 `P0=1001/7752, P1=1001/2584, P2=455/1292`） | 二项独立近似 `P_binom(X≥3)=0.16308` | 凑 2 星/3 星不能只看“出 1 张概率”，无放回下多张同出的分布与二项分布显著不同 |

补充数学不变量（非常适合做性质测试）：
- 无论是否放回，`E[X] = Σ_{s=1}^S P(第 s 槽是目标)`（期望线性性不需要独立性）。当前 `Pool` 的 `slotChance` 在边际近似正确时，旧 `shopChance` 错的是**分布形状与至少一张概率**，不是简单均值——测试必须分别断言 `E[X]` 与 `P(X≥1)`。
- 当 `R_i=1` 且单档 `w=100%` 时，精确 `P(X≥1) = min(S, T)/T`（`S=5,T=100` 时恰为 `0.05`，而独立式为 `1-0.99^5≈0.04901`）。

### 4.4 对手未知池区间如何传入概率（避免伪精确）

1. 点概率引擎输入为确定整数 `(R_i, T_t)`；当只有区间时，构造不确定参数集 `Ω`：
   - 目标剩余张数 `R_i ∈ [L_i, U_i]`（整数）；
   - 各费用档总剩余张数 `T_t ∈ [Tlo_t, Thi_t]`，满足同档内个体区间一致性约束（如 `Tlo_t ≥ Σ_{j∈t} L_j`、`Thi_t ≥ U_i` 及 `T_t ≥ R_i`）。
2. 对命中概率这类对 `R_i` 单调不减、对同档其他牌竞争库存单调不增的量，分别计算保守下界（取 `R_i=L_i`、同档总库存上界 `Thi_t`）与上界（取 `R_i=U_i`、同档总库存下界 `Tlo_t`），并对边界情形做数值/随机内点验证。
3. **重要陷阱——区间跨 0 时的空档归一化不连续**：若某费用档 `T_s` 区间是 `[0, 10]`，则“真实 `T_s=0`（该档已抽空、概率重归一化到其他档）”与“真实 `T_s>0`（该档仍占原权重）”的概率公式不同，单纯代四个角点可能漏掉中间权重组合。正确做法是对所有 `0 ∈ (Tlo_s, Thi_s]` 且 `w_s>0` 的档位枚举有限个“是否已抽空”布尔场景 `e_s ∈ {0,1}`（通常只有极少数档跨 0），在每个场景内固定 `w'` 计算区间，再对全部场景结果取 `min/max`。
4. 区间结果是**对参数不确定集的包络**，不是统计置信区间；UI 文案必须写“剩余区间/概率区间”，并同时显示 `opponentBoardCoverage` 与模型假设。区间宽度大时策略层降低置信度或拒绝自动 D 牌。

### 4.5 期望刷新成本、预算与购买后合并概率

1. **区分三个不同问题**：
   -  stationary（池不变、商店独立刷新）几何分布均值 `E[N] = 1/P_shop(≥1)`：只作理论参考，必须标“静态池假设”。
   - 有限预算内达成概率：给定刷新预算 `R_max` 与金币预算 `G_max`，求 `P(在用完预算前买到并凑齐目标 | 策略 π)`。即使单次刷新间近似独立，花掉预算前成功的概率也是 `1 - (1-P_shop)^R_max`（假设期间池近似不变），**不等于** `1` 或简单用 `R_max / E[N]`。
   - 有限预算期望净成本：在每次刷新后先执行最优买牌策略（可见目标先买），购买会减少池内目标剩余 `R_i` 与同档总库存 `T_t`（若规则为商店占位退回再抽，则相应调整）。状态空间压缩为 `(goldRemaining, targetProgressState)`，动作集合 `{Refresh, BuyAvailableTargets, Stop}` 做逆向 DP；其他玩家买牌与淘汰回流作为场景参数做高/低情景包络，不伪装成精确马尔可夫解。
2. **升星达成概率基于合并闭包，不基于等效张线性插值**：
   - 给定当前持有状态 `(counts[star], lockedByStar)`，抽取 `x` 张商店 1 星（或对应商品星级）后的结果分布，用递推/生成函数算出 `x=0..S` 的概率，再对每个 `x` 跑确定性 `mergeClosure` 得到战后最大可达星级分布 `P(finalStar ≥ targetStar)`。
   - 若购买受备战席容量或金币约束，枚举只保留满足 `canExecuteBuySequence` 的 `x` 子集（不同购买顺序结果不同时，取最优合法购买顺序或策略指定顺序，并写明规则）。
3. **买牌停止条件**：D 牌循环在“商店出现目标”后应当先触发 `Buy` 评估（受 `goldFloor` 与目标剩余缺口约束），买后重新冻结并确认目标确实到手，再判断 `targetStarReached` / `wishlistComplete`；绝不把“本轮商店出现过目标”当成“目标已进棋盘/备战席”。

### 4.6 新单元测试清单（42 个边界用例，含精确期望值与性质测试）

> 测试框架可继续使用当前轻量 `check()` 或迁移到 Catch2/doctest；性质测试和暴力枚举 oracle 放进离线测试 target，绝不依赖游戏进程。`U25–U28` 中的数值均已用独立脚本/分数运算核验。

#### A. 拿牌决策、星级合并与金币价格（U01–U12）

| 编号 | 用例名 | 输入 / 构造 | 期望断言（修正后行为） |
| --- | --- | --- | --- |
| U01 | 愿望清单顺序优先于槽位顺序 | `wishlist={201,101}`，槽0 是 101（1 费），槽3 是 201（2 费），`gold=5, goldFloor=0, benchFree=2` | 返回槽 `3`；旧代码返回 `0`，现有测试未覆盖此反转 |
| U02 | 高优先愿望因金币底线跳过，落下一愿望 | 同上布局，改 `gold=5, goldFloor=4`（买 2 费后剩 3 < 4，买 1 费后剩 4 ≥ 4） | 跳过槽3 的 201，返回槽 `0` 的 101；与 U01 配对证明排序确实按愿望优先级 |
| U03 | 同愿望多槽稳定决胜与重复 wishlist 去重 | 商店两个槽都是同一目标 101，其中一个能完成合并/腾席，另一个普通摆放；`wishlist={101,101,101}` | 优先返回有正合并收益槽；若收益相同按最小 `slotIndex` 决胜；重复 wishlist 项不改变输出 |
| U04 | 目标达成按真实 `star` 实例而非等效 9 | 场上已有 1 个 `star=3`（等效 9），策略 `targetStar=4`（4 星模式） | 返回“目标 3 星已达成”，但 `targetStar=4` 时 `TargetStarReached` 为 `false`；旧代码 `heldCopies>=9` 在两种目标下都直接停买 |
| U05 | 锁定/非自动合并下的 9 等效非 3 星实例（干净反例） | 持有 **2 个标记为锁定/不可参与合成的 2 星**（不可互合）+ **3 个未锁定 1 星**：等效总数 `2×3+3×1=9`，`mergeClosure` 只对未锁定单位合成 | 合并后未锁定 3 个 1 星变成 1 个新 2 星，最终是 `3 个 2 星实例`，**3 星实例数为 0**；断言 `hasTargetStar(3)==false`，从而直接证明旧 `heldCopies>=9` 会把无 3 星实例的 9 等效误判为已满 |
| U06 | 2 星合并闭包（补足 `merges` 只看 1 星缺陷） | 拥有 2 个同名 `star=2` X，商店槽放 `star=2` 的 X（直接构造 `UnitRef.star=2` 测纯函数），`benchFree=0`，规则允许满席即时合成 | `netFreedSlots = preCount(2) - postCount(1) = 1`（加买入瞬间 +1 后合 3 减 3，净占格相对买前减少 1 格），在允许即时合成规则下判定可买 |
| U07 | 1 星连锁合并释放净槽位 | 拥有 `1 个 2 星 + 2 个 1 星`（3 格），买 1 个 1 星；`benchFree=0` | 合并后剩 2 个 2 星（2 格），`netFreedSlots=+1`（含新买单位），`allowChainMergeForBench=true` 且客户端允许即时合并时建议购买；`allowChainMergeForBench=false` 配置下只认直接升星规则，行为差异有断言 |
| U08 | 满备战席非合并购买拒绝与两种客户端规则 | 备战席全部占满且目标不触发合并：一组配置 `FullBenchBuyRule::NeverAllow`；一组构造刚好合并但不满足前置空格（客户端要求先有空格 `RequireEmptySlotBeforeMerge`） | 两种规则下均返回 Hold 并给出 `BenchWouldOverflow` 原因码；若规则为 `AllowInstantMerge` 且净腾位>0 则允许 |
| U09 | 商店售价独立于 `tier` 与未知价格保护 | 目标 `tier=5` 但 `shopPrice=7`：`gold=6, goldFloor=0` 与 `gold=7`；另一槽 `shopPrice=nullopt` | `gold=6` 拒绝、`gold=7` 通过（满足 floor 时）；`shopPrice=nullopt` 一律拒绝并返回价格未知原因，绝不回退用 5 |
| U10 | 金币底线边界与配置负数拒绝 | `shopPrice=2`，测 `gold=2+floor`、`gold=1+floor`（floor 取 0 与 4）；配置 `goldFloor=-1` | `gold=2+floor` 可买、`1+floor` 不可买；负数 `goldFloor` 在配置加载/schema 校验直接拒绝，不进入策略 |
| U11 | 阶段动作上限、商店锁策略与反应时间字段 | `maxActionsPerStage=2` 且已完成 2 次；商店 `locked=true` 时分别测 `AllowBuyDoNotAutoUnlock` 与 `BlockWhileLocked`；`reactionDelayMs=[400,700]` | 达上限返回 `StageBudgetReached` Hold；默认策略锁店仍可买但不生成解锁意图，`BlockWhileLocked` 返回 Hold；选定结果槽不受随机延迟影响，计划 `notBeforeMonoMs ∈ [now+400, now+700]`（固定 seed 可复现） |
| U12 | 槽位可用性、过期快照与未知英雄过滤 | 槽0 `Sold`、槽1 `Empty`、槽2 `Unknown`、槽3 `Available` 但未映射 `PoolKey`、槽4 正常；另将快照年龄设为 `TTL+1ms` | 只可能返回槽4；快照超 TTL 时即使槽4 是愿望目标也返回 `StaleSnapshot` Hold，不产生任何购买意图 |

#### B. 表加载原子性、概率表与星级/池映射（U13–U24）

| 编号 | 用例名 | 输入 / 构造 | 期望断言 |
| --- | --- | --- | --- |
| U13 | `setChampions` 切赛季不残留旧 `odds` | 旧表设置 `level=9` 概率，换入新 `champions` 但不设 9 级概率，`setLevel(9)` | 新对象 `oddsStatus == OddsUnavailable`，查询概率返回 `nullopt`，不沿用旧 9 级数组 |
| U14 | `loadTable` 失败原子性（部分概率写入回滚） | 先加载合法表 A 并记录各等级概率；再加载文件 B：前 2 行合法新 `odds`，第 3 行写未知关键字或重复 `champ id` | 返回 `false`；加载前后 `champions()` 列表哈希及每一等级 `slotChance` **逐项完全相等**（当前代码会被 B 的前两行改掉） |
| U15 | 未定义等级不回退、未知与不可能严格区分 | 只定义 1 级（100% 1 费）与 5 级概率，分别 `setLevel(3)` 和只定义 5 级时 `setLevel(1)` | 两种情况都返回 `OddsUnavailable` + `nullopt`；既有 `countertest.cpp:95-96` 的回退断言被替换为“拒绝回退”断言 |
| U16 | 动态等级上限（含 12 级）与非法等级 | 为 `level=12`（以及测试自定义 `level=15`）提供合法 5 档概率并设为当前等级；另测 `level=0/-1` | 12 和 15 正常精确命中本行概率（不被 `kMaxLevel=12` 拒绝）；0 与负数在配置接口拒绝 |
| U17 | 概率元素与总和合法性 | 分别传入含负数 `{-10,50,60,0,0}`、含 `NaN`、含 `+Inf`、总和 `90%`（超容差）、全零 `{0,0,0,0,0}` 的概率数组 | 全部拒绝写入该等级（保留此前该等级已定义状态或标未定义，按接口契约统一）；绝不产生负的 `slotChance` |
| U18 | 英雄表边界校验与池容量整数安全 | `id=0`、`id=-5`、重复 `id`、空 `champions` 列表、空名称、`pool=INT_MAX` 且两同档英雄导致累加超 `int` | 全部拒绝且旧表保持不变；累计池使用 `int64_t/uint64_t` 无符号/溢出检查，不出现有符号溢出 UB |
| U19 | 赛季/版本/哈希 manifest 绑定失败拒绝 | 修改 `bundle` 中 `season`、`mode`、`clientDataVersion` 或任一源 `fileSha256` 的任一字节后加载 | 整包加载失败，不启用新表也不混用旧内存表的一部分；UI 报告具体不匹配字段名 |
| U20 | 星级池消耗显式规则与越界星级拒绝 | 标准规则夹具 `star=1,2,3` 对应池消耗 1,3,9；4 星夹具显式写 `StarRule.poolCopiesOut`；再传入 `star=0, -1, maxStar+1` | 合法星级严格返回规则表值（不由循环上界 `s<5` 推 5 星=81）；越界星级返回校验错误而非静默折算 1 |
| U21 | 星级变体 `definitionId` 正确归一到同一 `PoolKey` | 静态目录中 `11550(star=1)` 与 `21550(star=2)` 映射同一 `PoolKey`；棋盘上放 `definitionId=21550, star=2` 和 `11550, star=1` 各一只；另测误把两条定义都标 `poolEligible` 同键配池数 | 池占用按规则折算为 `3+1=4` 张（或按权威 4 星规则值），剩余只扣一次 `PoolKey`；导入器拒绝同一 `PoolKey` 配置两份冲突 `initialCopies` |
| U22 | 召唤物/临时镜像不占共享池，独立同名 1 星不误去重 | 棋盘有 2 个不同 `UnitInstanceId` 的同名 1 星（正常购买）、1 个 `origin=Summon` 的 0 费魔像、1 个 `origin=SkillClone` 的技能镜像（规则池消耗=0） | 两名正常 1 星各自计为独立实例（合计池消耗 2，不被 `(championId,star)` 去重吞掉 1 只）；魔像与技能镜像池消耗增量为 0 |
| U23 | 未知池键单位不再悄悄扭曲费用档分母 | 在 1 费档放一个目录未识别的 `definitionId`（或未知 `poolKey`）在场上 | `PoolEstimate` 标 `PartialCoverage`/区间扩大或对应档精度降级，满足隐藏牌数上下界测试 `trueRemaining ∈ [lower,upper]`；不采用旧代码“`seen_` 加了但 `tierSeen_` 不加”的不对称结果 |
| U24 | 可见占用超过初始池的不变量告警 | 某 `PoolKey` 核验 `initialCopies=10`，但当前可见单位池消耗合计 `V=13`（人为构造表错或重复读） | `ChampionPoolEstimate.status == EstimateStatus::Inconsistent`，区间/概率不标 `Ok`；自动买牌与 D 牌门控拒绝使用此估计（不靠 `max(0,…)` 装成健康抽空） |

#### C. 无放回概率精确值、暴力对照与区间包络（U25–U32）

| 编号 | 用例名 | 输入 / 构造 | 期望断言 |
| --- | --- | --- | --- |
| U25 | 单档超几何精确命中与分布（手算分数） | `m=1`，档概率 100%，`T=10, R=1`，有效槽 `S=5` | `P(X=0)=0.5, P(X=1)=0.5, P(X≥2)=0.0`，`P(≥1)=0.5`（误差 `<1e-12`），不等于旧值 `0.40951`；同时断言 `E[X]=0.5` |
| U26 | 两档混合无放回精确分布（分数断言） | `w=(0.5,0.5)`，`T=(10,10)`，目标分在两档 `R=(2,1)`，`S=2` | `P(X=0)=161/225`、`P(X=1)=121/450`、`P(X=2)=7/450`，三者之和 `=1`（`<1e-12`）；`P(≥1)=64/225≈0.2844444444`，不等于独立近似 `0.2775` |
| U27 | 凑多星的 `P(X≥n)` 与二项近似及超上限边界 | 单档 `w=100%`，`T=20, R=6`，`S=5`，分别求 `minCopies=3, 5, 6` | `n=3` 返回 `509/3876 ≈ 0.1313209494`（`<1e-12`），不等于二项近似 `0.16308`；`n=5` 返回 `C(6,5)/C(20,5) = 6/15504 = 1/2584`；`n=6`（超过 5 个槽可抽出的最大张数）精确返回 `0.0` |
| U28 | 小池标号暴力枚举 oracle 等价与排列不变性 | `T=(4,3), R=(2,1), w=(0.7,0.3), S=3`：测试内直接枚举两档所有标号卡的有序无放回抽取及档位选择权重，得精确 `P(X=k)` | 引擎输出与暴力 oracle 对 `k=0..3` 的最大绝对误差 `<1e-12`；将英雄目录/商店槽输入顺序随机打乱 10 次重算，结果完全不变 |
| U29 | 零库存、空费用档、槽数变化边界 | (a) `R=0` 但 `T_t=10`；(b) 所有档 `T_t=0`；(c) 某非目标档 `T_s=0` 且规则开/关重归一化；(d) `shopSlots=0` 与 `shopSlots=6` | (a) 概率 `0.0` 且状态为 `TargetOutOfPool`（不是 `OddsUnavailable`）；(b) `0.0` + `PoolDrained`，无 NaN；(c) 开/关重归一化数值分别符合公式；(d) `S=0` 概率 0，`S=6` 实际调用 6 槽模型而非默认 5 槽 |
| U30 | 等级费用权重为 0 与概率表缺失区分 | 1 级概率 `{100%,0,0,0,0}` 查 2 费英雄（`R>0`）；另在等级 3 无表时查同一英雄 | 前者返回精确 `0.0` + `UnreachableAtThisLevel`；后者返回 `nullopt` + `OddsUnavailable`；调用方不会把后者当“刷一万次也不出” |
| U31 | 未知池区间传播包含性与跨 0 空档场景枚举 | 给定 `R∈[2,5]`、档总库存 `T∈[20,26]`；另一构造档库存区间 `[0,8]` 跨 0 且原权重 `w>0` | 对 200 组随机内部合法整数参数 `R,T` 求点概率，全部落在引擎返回的 `[lower,upper]` 内（100% 覆盖）；跨 0 情形下区间同时包络“该档已抽空并重归一化”与“该档仍有货”两类场景的极值 |
| U32 | 有限刷新预算成功率与命中即停 | 单槽等效概率 `p=0.5`、每次刷新成本 2、预算只允许刷 2 次（假设每次刷新近似独立）；另模拟第 1 刷即出目标并成功购买 | 预算内至少命中一次概率模型值为 `1-(1-0.5)^2=0.75`（标注池静态假设），绝不用均值 `1/p=2` 宣称 100% 达成；模拟第 1 刷命中并买成功后，后续刷新意图数为 0（命中即停） |

#### D. 对手时效、区间单调性、多源仲裁与执行保护（U33–U42）

| 编号 | 用例名 | 输入 / 构造 | 期望断言 |
| --- | --- | --- | --- |
| U33 | 每对手独立 `lastSeenMs` 与站位 TTL 隔离 | `t=1000` 侦查对手 A，`t=100` 曾侦查对手 B；在 `t=1000+TTL` 求站位建议 | B 的 `lastSeenBoardMs` 仍为 100，A 也变为过期；所有对手快照过期或交战对手未知时，自动站位意图为空且 `targetOpponent=nullopt` |
| U34 | 淘汰回流只生效一次与未确认淘汰区间 | 对手 P 确认持有一张消耗 9 池张数的单位；构造 (a) 棋盘空但无淘汰确认，(b) `alive=false` 且 `eliminatedAtMonoMs` 明确确认 | (a) 区间包络“已回流/未回流”两种情形（宽度覆盖 9 张不确定性）；(b) 其 9 张占用从 `visibleOutCopies` 恰好移除一次，后续连续 5 次 `recount` 结果不再累加 |
| U35 | 未观察备战席不等于空与新侦查单调缩窄区间 | 对手棋盘可见、备战席 `benchObserved=false`：先算 `remaining` 区间；随后侦查到备战席为空并更新 | 第一步 `unknownOutUpper` 包含备战席物理上界；第二步新区间满足**信息增加单调收窄性质**：`new.lower >= old.lower && new.upper <= old.upper` |
| U36 | 战中召唤物清理后卡池无漂移 | 连续构造 20 次“战斗快照（含临时召唤物）→ 下一准备阶段快照（召唤物消失）”，场上正常购买的棋子全程不动 | 每次回到准备阶段重算出的 `visibleOutCopies` 与第 0 次战前基线严格相等（状态重算无累计漂移） |
| U37 | 内存与视觉关键字段冲突降级只读 | 内存槽 2 读到 ID 101，视觉同帧新鲜 OCR/图标识别为 201，置信度均标高；队列里已有一个待执行购买计划 | `StateArbiter` 发布 `DegradedReadOnly`、记录 `EvidenceConflict`、取消在途计划；mock 输入后端调用次数保持 `0`；内存锚点失败仅视觉可用时同样不能进 `ActionCapable` |
| U38 | 计划前置 `snapshotSeq/offerToken`/场景/布局校验先于点击 | 计划基于 `snapshotSeq=10`、槽2 `offerToken=T1` 生成；在 `LastCheck` 最新冻结变为 `snapshotSeq=11` 且槽2 已刷新（甚至又刷出**同一个英雄 ID**，但刷新计数使新 `offerToken=T2`）或 `phase=Combat` 或 `layoutFingerprint` 改变 | 在输入后端调用**之前** `OfferTokenMatches`/前置检查失败，计划中止并记录失败谓词；mock 鼠标点击次数严格为 `0`（证明不靠槽位号或同名英雄放行旧意图） |
| U39 | 后置条件超时不补点、不清空其余无关证据 | mock 执行 1 次 `BuyShopSlot`，模拟点击后商店槽未变（购买未生效），`timeoutMs=300` | 300ms 后发出 `PostconditionTimeout` 事件，整个计划剩余步骤取消，mock 点击总次数严格保持 `1`；不执行自动“再点一次” |
| U40 | 权限类型由载荷推导、不可被策略伪造 | 构造 `ActionIntent{payload=SellUnit{...}}`，故意把结构体 `permissionClass` 字段填成 `ShopEconomy` 或 `ReversiblePosition`；用户只授权了自动买牌 | `PolicyGate` 按 `variant` 重算权限为 `IrreversibleScarce` 并拒绝执行；同理 `ReforgeItem`、`UseConsumable`、`EquipItem`（未开 `allowAutoEquip`）分别拒绝且审计原因明确 |
| U41 | 人工输入抢占与急停清空队列 | 计划 `notBeforeMonoMs` 在未来 500ms；在第 100ms 注入一次真实用户鼠标左键按下；另一组在队列中有 3 步时触发急停 | 第一组在执行前检查 `NoUserInputSincePlanStart` 失败并中止，0 次自动点击；第二组急停在 ≤50ms 内使剩余 3 步全部失效且 grant 全部关闭，后续 5 秒无任何输入发出 |
| U42 | 本机缓存原始字段解析微夹具 | 构造迷你 JSON：外层 `d` 分别为字符串 JSON 与对象 JSON；装备 `synthesis1="0", synthesis2="1001"`；单位 `species="509\|511", class="0"`；`trait` `numList="2\|4"`；`hex` `is_legend=0` | 两种 `d` 编码均按规则解析；`synthesis1="0"` 视为无配方（不生成 ID 0 装备）；`species` 拆为 `{509,511}` 两个羁绊，`class="0"` 记入哨兵标记不进 `traitCheckIds`；`numList` 解析为 `[2,4]`；`is_legend` 数字按 schema 通过而错误类型字符串被拒 |

补充建议的两类自动化性质测试（不单独占编号，可挂在上述用例上循环跑 1000 组随机输入）：
1. **概率分布良定性**：任意合法输入下 `P(X=k) ≥ 0`、`Σ_{k=0}^S P(X=k) = 1 ± 1e-12`、`P(X≥n)` 对 `n` 单调不增；当 `S=1` 时，`shopHit(1)` 必须严格等于 `slotChance`（多槽引擎在 `S=1` 时退化为单槽边际，不可因走不同代码路径产生偏差）。
2. **区间良定性**：任意快照下 `0 ≤ lower ≤ upper`（数量区间均为非负整数）；增加任意一条新的可信可见侦查信息（例如把原先未观察的对手备战席变成已观察）后，新区间不得把上一轮已包含的真实剩余值排除在外（在隐藏真实值保持不变的前提下单调收窄）。

## 5. 新路线图与认知边界

### 5.1 路线图重排逻辑与旧路线图映射

原 `docs/01` 把“Overlay 与配置”（旧 M3）放在较前面、把策略放在 M5 才做，而任务要求的优先顺序是**信息准确优先：先静态配置与确定性修复 → 只读全量快照 → 建议型助手 → 单动作 → 多步受限 → 站位/装备/选秀**。建议按以下新 M0–M5 执行：

| 新里程碑 | 主题 | 默认自动化权限 | 对应旧文档内容 |
| --- | --- | --- | --- |
| M0 | 静态配置与确定性 bug 修复 | 纯离线/测试，无游戏控制 | 承接 `docs/01` 数据表准备部分 + 本报告 D01–D14 修复 |
| M1 | 只读全量对局快照 | 严格只读（驱动只读接口） | 合并旧 M1（驱动/元数据最小闭环）与旧 M2（只读记牌核心）并扩展完整领域字段 |
| M2 | 建议型助手（human-in-loop） | 仅 `Advice` 与站位/目标高亮，零游戏输入 | 吸收旧 M3 Overlay 交互并加入经济/阵容/概率/对手/装备建议 |
| M3 | 单动作受控执行 | 单步 `BuyShopSlot` 或 `RefreshShop`，分能力独立授权 | 收窄旧 M4“自动拿牌”为单动作闭环，D 牌仅允许单刷 |
| M4 | 多步受限自动化 | 准备期内有硬上限的买牌/刷新序列；海克斯等独立开关 | 吸收旧 M5“自动 D 牌”并把策略目标提前在 M2 验证 |
| M5 | 站位、装备与选秀扩展 | 拆 M5a/M5b/M5c 三个独立子门禁 | 旧路线图未覆盖的新能力；不可逆卖牌/重铸默认仍只建议 |

所有阶段的通用“一票否决”No-Go 基线（每阶段 Gate 表不再重复抄写）：
- 客户端/资源版本、静态 bundle 哈希或偏移指纹不匹配时，工具仍能发布 `consistent=true` 或执行动作。
- 发现游戏内存写入、DLL 注入、远程线程或伪造协议等违反 ADR-001 正式版边界的行为。
- 状态过期（超 TTL）、布局指纹变化或场景代际变化后仍派发输入。
- 把未核验的初始池/概率/价格以“已核验精确值”名义用于自动决策。

### 5.2 各阶段交付物、决定性验证点与 Go/No-Go 标准

> 下列数量阈值（如抽检帧数、试跑次数、时延上限）是**建议的验收门槛初值**，应在对应阶段开工前冻结写入测试计划，避免事后根据失败结果放宽标准。

#### M0：静态配置与确定性 bug 修复（纯离线）

- **核心交付**：
  1. 静态缓存导入器（只读读取本机 `Cache` 外层包装，处理 `d` 字符串/对象双形态与完整文件/内层 SHA-256）生成版本化 `StaticDataBundle` + manifest；按 `checkId` 聚合 49 个羁绊档位、按管道/哨兵规则解析 `species/class`、建立 `DefinitionId → PoolKey` 显式映射表（未真机核验的运行时映射标 `Unverified`）、导入 55 个散件配方、21 个纹章 `fetterID`、364 个海克斯 ID、43 条模板先验。
  2. 池与概率引擎重写：原子 `loadTable`（`DraftTable` 一次提交）、切表清概率、动态 `costTiers` 与 `map<int, OddsRow>` 精确等级、拒绝负/NaN/Inf/非法总和、`id>0` 与整数溢出保护；实现第 4.3 节超几何×多项式 `P(X≥n)` 与 `PoolEstimate` 区间接口。
  3. 拿牌纯策略重写：显式 `AutoPickConfig`（含 `targetStar`、合并/连锁开关、商店锁策略枚举、可空正整数阶段上限），基于合并闭包、`netFreedSlots` 和独立 `shopPrice` 选择槽位；明确 `reactionDelayMs` 只进 `ActionPlan.notBeforeMonoMs`。
  4. 修正 `tests/countertest.cpp` 中把“左槽优先”（:146）和“等级向下回退”（:95-96）当正确行为的断言；接入 U01–U32 与 U42 全部离线测试。驱动接口拆出只读 `IReadBackend`（ADR-007）供上层依赖；为 B1 常规签名只读后端候选准备 `JCC_WITH_SDK=OFF` 的纯离线完整构建配置，不强制链入 DEV_TAO_VM `.lib`（`docs/05` 第 2.1 节）。
- **决定性验证点**：所有缺陷最小反例先写失败测试（确认能抓住旧代码错误），修复后连同暴力枚举概率 oracle 一起转绿。
- **Go 标准**：
  - U01–U32、U42 100% 通过，且旧 `countertest` 更新后全套通过；每种概率结果分布和为 1、`S=1` 退化为 `slotChance`、跨 0 空档场景区间 100% 包络随机内点真值。
  - `loadTable` 失败前后旧英雄与旧概率逐字节/逐值不变；连续切换两套不同概率表 50 次无任何旧等级残留。
  - 导入本机实测缓存：475 棋子行（正确生成 1 星定义到 `PoolKey` 映射候选表，不形成 4 倍重复池）、108/49 羁绊、172 装备（含 22 个消耗品正确归类或明确报告）、55 配方、364 海克斯、43 模板全部产出导入报告，外键缺失有清单且阻断相关功能。
  - `initialCopies` 与 `levelOdds` 未取得权威数据前 manifest 明确 `false`，`PoolEstimator` 在缺少它们时返回对应 `Unverified/Unavailable` 状态而非可自动执行状态。
  - `JCC_WITH_SDK=OFF` 配置下离线测试构建通过；生产目标 `/MAP` 审计确认无写内存、注入、APC、EPT 等 `.obj` 被拉入（ADR-007）。
- **No-Go 条件**：任何 D01–D08 或表原子性缺陷仍可用旧反例触发；运行时仍靠截字符串首位判断星级；未核验池数被填成默认 22/20/17/10/9 之类的“常见值”直接上线。

#### M1：只读全量对局快照

- **核心交付**：
  1. 驱动与数据链准入前置：B1 常规签名只读驱动 vs B2 DEV_TAO_VM 按 ADR-012 分开评估；先过 `docs/05` 系统级 L1 驱动准入（无游戏 `G1a` 装卸 3 次干净、`G1b` 驻留 30–60 分钟，及 `G2` 游戏运行但只加载驱动不 attach 保持 20 分钟）后，才进入对游戏 attach 的 L2 阶段。元数据/类型布局恢复按 ADR-011 多主路推进（离线 `FBAU` 资源包/加密配置线 + 运行时元数据缓冲或已初始化 `domain→image→class→fields` 结构遍历 + 受控研究观测），不把已被 ADR-004 标记 `Superseded` 的单一静态 xref 当唯一前提。正式 reader 只依赖 `IReadBackend`。
  2. 完整 `game::SnapshotReader` 与 `StateArbiter` 输出 `GameSnapshot`：`match/round/phase/shop/players/units/items/augments/traits/evidence`；规范化 `units/items` 表与 `instanceUid` 跨轮追踪；召唤物/复制体 `originKind` 区分；每对手独立 `lastSeenBoardMs/lastSeenBenchMs`、TTL、淘汰确认状态。
  3. 运行时商店 `definitionId`（`UnitTemplateId`）与静态 `PoolKey`（`ChampionKey`）的实测映射核验表；真实 `shopPrice`、商店锁状态、本地 `shopEpoch` 与 `offerToken`、利息参数与经验表核验（卡池初始数和等级概率同步完成权威核验，关闭 M0 的 `Unverified` 标志）。每轮读取前后核对 PID `StartTime` 与 CR3 防 PID 复用，禁止默认 64KB 步长全模块 AOB 扫 282MB（约 4300 次块读调用），读失败指数退避并在 3–5 次连续失败后回 `Validating`/停止（`docs/05` G3）。
  4. 脱敏快照录制器与回放查看工具（无游戏输入能力）。视觉抽检探针只允许在独立研究构建中做交叉验证实验。
- **决定性验证点**：先打通 `docs/01` 已定的最小闭环——**单商店槽英雄 ID 与画面一致并连续通过 3 次刷新**；再扩展到 5 槽、金币、等级、棋盘/备战席星级与装备逐项一致，最后跨整局和场景切换稳定。
- **Go 标准**：
  - 同一客户端构建 3 次冷启动 attach 与硬锚点校验全部成功；非匹配构建/哈希 100% 拒绝进入有效状态。
  - 驱动准入门槛先行满足：`G1a` 连续 3 次干净装卸、`G1b` 驻留观察、不 attach 的 `G2` 均无蓝屏/Kernel-Power 41/minidump/PatchGuard `0x109`/新 CodeIntegrity 报错/ACE 异常循环/卸载残留；任一出现即停止该驱动路线而非反复重试（`docs/05` 5.2）。
  - 人工标注真机画面样本中：商店 5 槽英雄 ID 与可用状态在 ≥50 次连续刷新周期内 **100% 正确**（这是卡池计数地基，不接受 99% 蒙混）；金币、等级、商店锁、棋子 ID/星级/所在槽抽检字段准确率 ≥99.5%，且任何单轮错误由一致性校验识别或进入 `Invalid`，不带病标 `consistent=true`。
  - 至少覆盖 10 次完整对局进出、投降/结算返回大厅与进程重启回放，0 次跨局残留棋子、0 次跨局旧卡池扣减、0 次把上局对手当本局对手。
  - 注入单帧列表重建/根对象替换/半帧突变夹具与录制回放，半更新快照发布次数为 0；对手 TTL 边界测试与淘汰单次回流测试通过。
  - 对局中已出现的商店 `definitionId` 映射到静态目录成功率 ≥99.5%，未映射项显式显示 `UnknownPoolKey` 而非归入某个同名英雄。  
  - 真机图鉴 ID 到运行时 ID 映射按 `docs/05` 5.4 **人工抽查至少 20 个单位**（覆盖 1～5 费及不同形态/多形态同名卡），且离开商店或切场景后旧槽位状态正确标失效而非保留旧值。
- **No-Go 条件**：单槽三次刷新闭环未过；出现整局/跨场景陈旧计数；为“读到数”放宽锚点校验；为补数据使用 `readOr` 把读失败填成 0。

#### M2：建议型助手（human-in-loop，无任何游戏输入）

- **核心交付**：
  1. 只读 Overlay（或窗口边缘辅助面板）：显示池剩余区间 `[lower,upper]` 与对手覆盖率、目标升星缺口、利息窗口、D 牌预算区间、经济/阵容/装备合成/转型 Top-K、强化符文标签与评分理由、对手最后侦查时间新鲜度徽章。
  2. 站位建议与棋盘格高亮（只画标记不点鼠标）：对手站位 `Fresh` 时才做针对性评估，过期自动退回通用阵型并说明；选秀与海克斯阶段仅显示高亮/目标建议。
  3. 完善的点击穿透、配置面板暂停、DPI/多显示器/无边框适配、Tooltip 避让、无冲突可配置热键与独立急停；回放对比界面支持逐回合查看“当时知道什么、给出什么建议、实际发生了什么”。
  4. 建议效果标注与评估管线：记录人工是否采纳、后续 N 回合场面/血量变化与名次（仅本地脱敏统计），落实 ADR-013 的 `Advise` 层（人执行建议、工具只观察后置结果）。
- **决定性验证点**：用户仅看建议就能理解“为什么买/为什么不刷/为什么现在不建议针对某对手站位”，且面板显示的池区间与已观察事实从不矛盾。
- **Go 标准**：
  - 构建与链接审计：M2 正式 `jcc` 二进制**不链接/不加载输入后端实现**（或在链接期由编译目标排除，而不只靠运行时 `if(false)`），不存在可到达游戏的自动输入路径。
  - 性能：普通建议计算 `p95 ≤ 10 ms`，站位搜索异步软预算 `≤50 ms` 且结果应用前重核 `snapshotSeq`；UI 绘制回调 0 次游戏内存读取；单轮冻结读取 `p95 ≤ 40 ms`（在 150–300ms 周期预算内）。
  - Overlay 后端选定与 G4 验收：对普通透明置顶窗口与 SDK DWM 两套 `OverlayBackend` 分别完成单变量 G4 对照并选定主后端（记录取舍证据）；若选 SDK DWM，验证文字/色块/角标图元数不超 3072（直推 640）上限、防截屏默认关闭，退出时 `CvmDrawShutdown` 成功且 hook/vtable/EPT 恢复经检查。
  - 交互矩阵：100%/125%/150%/200% DPI、双屏负坐标、窗口/无边框切换、面板展开/收起测试后，overlay 目标格定位误差 ≤3px，穿透模式外点击 0 漏入游戏，目标槽 tooltip 遮挡 0 发生。
  - 回放确定性与逻辑门禁：≥20 局完整录制回放重放结果哈希 100% 一致；对手快照超 TTL 时针对性站位自动建议抑制率 100%。
  - 人工建议质量预注册门槛：在开工评估前冻结样本量与基线（例如 ≥20 局、≥300 个非平凡决策点，由熟悉当前赛季的玩家盲评比较“纯个人习惯”与“助手建议”的偏好率/结果代理指标），达到预注册门槛才进入 M3。
- **No-Go 条件**：UI 把区间显示成单个精确数误导用户；胜率/战力代理未经校准却标成精确胜率；热键与游戏常用操作冲突未解决；M2 构建中存在可调用的游戏输入后端。

#### M3：单动作受控执行（一次计划只做一件事）

- **核心交付**：
  1. `input` 窄接口 `InputBackend`（ADR-005：相对/绝对移动、按下、抬起、拖拽、键盘单击；轨迹由项目自己生成且可回放可中断，不把库内含 `GetCursorPos` 与内部插值的 `CvmInputMouseMoveSmooth` 当黑盒）与单线程串行 `PlanExecutor`：落实 `preconditions / executeStep / postcondition / timeoutMs / compensation`、有效期 `deadlineMonoMs`、`Prepare→LastCheck→Dispatch→AwaitPostcondition`、用户鼠标键盘输入抢占、动画稳定门禁、全局急停。
  2. 本阶段只开放两类单步计划，且各自有独立启用开关：`SingleBuyPlan`（仅 `BuyShopSlot` 一步）与 `SingleRefreshPlan`（仅 `RefreshShop` 一步）。连续买两张、买后自动刷、自动升人口均不在 M3 开放。
  3. 离线 UI 坐标夹具与受监督真机单次执行台：优先开放 ADR-013 的 `Assist` 模式（用户按热键/确认按钮执行当前这一条建议），再单独开放单买/单刷自动子模块；核对 `offerToken`、金币和商店状态（`docs/05` G5）。
  4. 严格执行审计：每次输入意图、前置快照代际、输入后端结果、后置快照差异、失败原因完整落本地摘要日志。
- **决定性验证点**：从离线网格夹具到真机“单槽购买一次 + 刷新一次”，每一步都能证明“只在正确状态、正确位置执行一次，并且确认服务器/客户端状态真的变了”。
- **Go 标准**：
  - 离线夹具：全部分辨率/DPI/窗口偏移用例目标点解算 100% 落在目标槽安全内框内；U38–U41（代际/布局/超时/权限/抢占）100% 通过，任何后置超时 mock 点击次数恒为 1。
  - 真机受监督验收（门槛开工前冻结，建议基线）：单买与单刷新各 ≥100 次有效试次，**错槽点击 0 次、重复点击导致非预期二次消费 0 次、跨阶段/过期坐标点击 0 次**；后置未达预期时 100% 停手并进入只读/暂停，无自动补点。
  - 急停在模拟 UI 绘制卡顿、策略线程忙循环、驱动读失败三种故障下均 ≤50ms 使排队动作失效并关闭 grant。
  - 完成 `docs/03` 发布检查中的构建导入/`/MAP`/字符串/文件驻留审计，并按 `docs/05` 的 **`L3` 执行级别**完成前置 L2 只读闭环与单次动作门禁记录（引用 G 编号时同时写清实验语义，消除 `docs/03` 与 `docs/05` 的 G2/G3 编号差异）；未验证项明确标“未验证”。
- **No-Go 条件**：出现 1 次错槽购买或超时连点；锁商店被意外解锁；`SellUnit/ReforgeItem/EquipItem/MoveUnit` 可绕过 `PolicyGate` 到达输入层；急停依赖策略线程响应。

#### M4：多步受限自动化（准备期有界循环与风险预算）

- **核心交付**：
  1. 有界多步计划：在单个 `Prep` 准备窗口内执行“购买合法愿望目标 → 重新冻结确认 → 若仍未达目标且未超风险预算再单刷”的受限序列。计划本身有 `validUntilMonoMs`，**绝不跨准备/战斗阶段边界存活**。
  2. 每阶段硬预算账本：`maxActionsPerStage`、最大刷新数、最大金币支出、`goldFloor`、利息档保护、血量风险预算、冷却/反应延迟区间全部在执行前与执行中双重校验；触发命中目标、池区间过宽、连败/掉血风险阈值、用户输入或读失败立即停止。
  3. 海克斯单选自动化仅作为**可选独立子开关**加入（默认关闭）：只有报价 ID 双源/高置信确认、属于 curated 标签已建模集合且评分高于配置阈值时才生成单步 `PickAugment`；报价刷新或超时未选中即放弃。卖英雄、重铸、用复制器等仍不进入默认多步循环。
  4. 补偿与恢复策略明确：刷新与买经验支出不可补偿；买牌补偿不默认自动卖棋子，只记录状态供人工处理；任何步骤后置失败默认终止整条计划。
- **决定性验证点**：在故障注入下证明“多步序列不会把一个小错误滚成一连串错误点击”，每个动作前都基于最新已确认状态重新决策。
- **Go 标准**：
  - 故障注入矩阵（刷新响应延迟 50–1000ms、商店代际跳变、金币被其他操作改变、中途升星合成、中途回合切换到战斗、窗口尺寸突变、用户鼠标介入）全部 100% 在首个异常点停止，后续未执行步骤输入数为 0。
  - 回放与受监督运行中跨阶段动作次数为 0；每阶段实际动作数超过配置上限次数为 0；预算扣减在事件乱序/重复通知回放中不重复记账也不超支（账本以已确认状态变化结算）。
  - 连续 ≥30 局受监督长测（目标模式固定）：无失控连 D（每阶段刷新数均 ≤ 配置上限）、无因 M4 逻辑导致的错误卖牌或错误穿装；每次停止都能从审计日志还原命中的停止条件。
  - 海克斯子开关单独验收：报价 ID 改变时拦截率 100%，未建模标签的报价默认建议人工选择而非自动选。
- **No-Go 条件**：无法在 100ms 级窗口内区分“刷新未响应”与“服务器已返回新商店但本地还没刷新”；多步失败后触发补偿性卖牌/补刷；风险预算只在 UI 层限制而执行器可绕过。

#### M5：站位、装备与选秀扩展（拆成三个独立子门禁，不捆绑发布）

| 子门禁 | 范围与交付 | Go 标准（建议初值，需开工前冻结） | 专属 No-Go 与默认策略 |
| --- | --- | --- | --- |
| **M5a 站位自动拖拽** | `MoveUnit` 单格移动/交换的逐格拖拽计划；前置 `unitId@from`、目标格合法、准备阶段与动画空闲；后置实例位置与总单位数核对；每阶段最大拖拽步数上限 | 离线网格+DPI/分辨率矩阵 ≥500 次拖拽落点与目标实例匹配 100%；真机受监督 ≥200 步拖拽：目标实例落点或干净中止 100% 符合预期、因拖拽导致棋子误售 0 次、跨阶段拖拽 0 次；对手过期时针对性站位自动执行 100% 抑制 | 出现棋子拖到商店出售区被卖、棋盘视角镜像错位未检出、拖拽超时后自动补拖 → 立即退回只画高亮建议。首版默认仅“用户确认本轮方案后执行”，不常驻自动摆阵 |
| **M5b 装备穿戴与合成** | `EquipItem` 与 `CombineItems` 单步计划；独立 `allowAutoEquip` / `allowAutoCombine` 授权；主 C/主坦与装备白名单；产物 ID 精确后置核对 | 离线配方与权限测试 100% 通过；真机受监督穿戴/合成各 ≥50 次：目标棋子穿戴错误 0 次、非预期合成产物 0 次、超装备槽/违反唯一规则尝试 0 次（前置拦截），后置不符立即停止且无卖棋“补偿” | **准不可逆属性**决定默认仍为建议或“单步人工确认弹窗”；未装拆卸器/重铸器时风险更高，不允许自动穿到非指定核心棋子。出现 1 次错人穿戴或非预期合成即回建议模式 |
| **M5c 选秀移动与抢装** | 选秀目标高亮增强、路径与自身小小英雄追踪、可选小步移动控制；接触即拾取风险建模与截止时间硬保护 | 仅在低压力/自定义或专项测试环境单独立项验收：自身位置追踪延迟、目标锁定准确率、阶段结束即停 100% 达标；预注册允许的非目标接触率阈值并实测达标后才讨论受监督开放 | **默认生产配置长期保持 Overlay 高亮建议**（接触即拾取使“抢错装备”后果即时且不可撤回）；若位置读数延迟大于人类可控反应时间、碰撞不可控或遮挡严重，直接永久 No-Go 自动移动，不影响其他模块 |

**跨 M5 的不可逆底线**：`SellUnit`（卖英雄）与 `ReforgeItem`（装备重铸）及消耗品使用（复制器、锻造器、纹章书等）在 M0–M5 默认路线图里始终只作为 `Advice` 出现；如未来确需自动执行，必须另立独立 ADR、独立权限类别与专项安全评审，不能因为到达 M5 就随版本默认开放。

### 5.3 “完美外挂”也无法预知 / 获取的边界

必须把三类边界讲清楚：**客户端没收到未来数据（信息论边界）**、**数据可能已在客户端但未展示（工程观测边界）**、**即便信息完美也不确定博弈与物理结果（模型与博弈边界）**。前两类决定了不存在真正意义上的“读内存预知一切”。

#### A. 服务器尚未下发 / 尚未生成的信息（即使能完美读取本机全部内存也拿不到）

1. **下一次服务器刷新的具体商店结果**：
   - 卡池概率能告诉你“刷出某英雄的概率区间”，但服务器下一次实际发给客户端的 5 个槽由服务端随机/抽池逻辑决定。在服务器执行随机抽样并把结果通过网络响应发给本机客户端之前，目标卡列表不在本机内存里。
   - 因此 `Refresh` 的本地概率模型只能指导“值不值得刷”，不能预测下一屏具体是哪 5 张。若未来实测发现客户端预取了下一轮结果并缓存在本地，那属于“读取已下发缓存”（B 类），必须逐版本验证，不能默认假设。
2. **服务器权威共享池的真实精确剩余张数**：
   - 服务器维护全桌共享池的总账。客户端能直接看到的只有自己的棋盘/备战席/商店，以及被客户端实际呈现出来的侦查对手棋盘信息。
   - 未侦查对手的棋盘与备战席、**其他玩家商店里尚未购买或正锁着的牌**（对手商店内容对本客户端不可见；商店占位如何影响可抽池又取决于具体退池规则）、其他玩家在本机两次冻结之间刚发生的购买与卖出，都会导致“服务器此刻真实剩余”与本机可见占用不同。
   - 所以池真实剩余只能由可见事实和物理上界约束在一个区间 `[lower,upper]` 内；除非服务端把完整池状态同步给客户端（通常不会），不存在从内存直接读出全局精确剩余的办法。过多陈旧的对手持有信息还会让区间宽到失去战术指导意义。
3. **未来选秀发牌、未来海克斯报价与野怪随机掉落**：
   - 下一轮强化符文刷哪三个、未来某次选秀桌面具体刷哪些英雄/装备、本次野怪波次掉落哪件随机装备，在服务端生成并下发前都不是客户端事实。能做的只是静态概率与期望收益评估。
4. **对手在最后侦查之后的实时未同步变化与匹配随机性**：
   - 对手在你 20 秒前侦查完后新买的卡、新合的 2 星、刚穿上的装备、刚换的站位，若服务器没有持续推送给你的客户端视图，本地内存与屏幕截图都不可能读到。站在自己棋盘界面时，屏幕视觉同样看不到别人家棋盘。
   - 下一轮匹配对手若尚未由服务端确定/通知本客户端，“这回合具体打谁”就仍是概率问题，不是内存里藏着的一个固定字段。
5. **对手未来的意图与未发生的操作**：
   - 对手下一秒是存钱、梭哈 D 牌、卡你的核心牌还是卖掉转型，是他尚未执行的未来行为。任何工具都不能从当前快照中确定读出他人的未来意图。

#### B. “已下发但未展示”与“未下发”必须严格区分

- 有些客户端流程会**先收到服务器响应、后播放动画/弹窗**（例如刷新响应已到达网络层并反序列化进某个列表，但 UI 还在播 5 张卡翻面动画）。如果以后通过只读内存证明该对象确实存在且语义明确，那么读到它属于**读取客户端已经持有的数据**，不是突破服务器随机性。
- 但这一事实有三个前提：(1) 该对象确实提前存在于本进程内存且偏移稳定；(2) 两遍一致性读取证明它属于当前代际而非上一条缓存消息；(3) 产品决定只利用界面已同步/已可见状态以避免不必要的风险。未经实测前，不把“提前读到动画背后的卡”写进任何阶段承诺或验收指标。

#### C. 即便信息完全准确，也无法保证完美结果的边界

1. **战斗随机与动态博弈**：暴击、控制命中、AI 索敌切换、走位路径与帧级时序让“战力评分高”只对应概率优势；站位建议对未侦查或随机匹配到的对手也只是期望收益最优而非必胜。
2. **网络延迟、UI 状态与服务器受理差异**：本地内存显示按钮可点、金币够，不代表鼠标事件到达服务器时状态仍未变化；输入执行无法强迫服务器受理。因此所有自动化都只能在“后置条件核对 + 失败即停”框架下做，不能靠“多发几次包/多点几次鼠标”保证成功。
3. **同步修改与侦查窗口的不确定性**：对手也在实时改站位和买牌；当你把针对 A 的站位拖完时，可能已经换回合或 A 也改了阵。TTL 与动画门禁只能缩短风险窗口，不能把实时对抗变成静态棋谱。
4. **历史模板与统计先验的局限**：`jcc_raw-list` 等推荐阵容反映的是过去版本和作者的平均经验，不能预测当前这一局发牌员的随机序列，也不能保证针对所有对手克制关系占优。

一句话总结本产品的正确上限：**把客户端已经拥有的真实数据读准，把看不到的数据诚实地表示成区间和时效，把共享池概率按无放回模型算对，把动作权限与风险严格关在可审计的笼子里——而不是承诺预知服务器尚未发出的随机数。**

### 5.4 本审查交付物验证状态汇总

| 交付项 | 状态 | 依据与说明 |
| --- | --- | --- |
| 指定材料完整阅读 | 已完成（已核验） | 通读 `docs/00-07`、`src/counter/pool.{h,cpp}`、`src/auto/picker.{h,cpp}`、`data/sets/README.md`、`tests/countertest.cpp`；另核对 `README.md`、`CMakeLists.txt` 与相关模块 README/头文件 |
| 现有离线测试基线 | 已运行、通过 | 直接运行 `build\jcc_selftest.exe`（17 项 PASS）与 `build\jcc_countertest.exe data\table.sample.txt`（42 项 PASS）；未重新构建（避免改动构建产物以外的源码），其中 2 项通过断言属于错误预期 |
| 缺陷清单与反例 | 静态代码核验通过 | 行号与表达式均对照当前工作区文件；`copiesForStar` 的 4 星=27、5 星及以上=81 与任务背景简述的差异已按代码实值澄清 |
| 本机静态缓存字段与统计 | 已通过只读 Python 脚本实测 | 在 `<install>\jkchess_hd_Data\Cache` 核验 JSON 包装、条数、字段集合、首末位 ID 分布、外键覆盖、配方分布与文件 SHA-256；未修改任何缓存文件 |
| 概率修正公式与数值样例 | 已用独立脚本与暴力枚举交叉核验 | 三组分数样例（`0.5`、`161/225`、`121/450`、`7/450`、`509/3876` 等）与标号卡暴力枚举结果一致；C++ 引擎本身尚未实现，属于设计契约 |
| 运行时商店价格、卡池初始张数、真实等级概率 | 未验证 | 静态缓存不含初始池/等级概率字段，`buyPrice` 全为 `"0"`；需权威规则来源与真机运行时核验，报告未编造数值 |
| `GameSnapshot` / `ActionPlan` 契约代码 | 设计示意（未编译） | 用于说明模块边界与字段语义，未写入 `src/`，落地时需按实际 C++ 工程拆头文件并补编译测试 |
| 仓库改动范围 | 已遵守只读约束 | 只新增/编辑本报告 `build/review/C-product-architecture.md`，未改动任何源码、`docs/` 主文档或 `data/` 文件 |
