# 赛季与模式规则数据（schema v2 规划）

本目录保存**经来源和客户端版本绑定**的静态规则数据，用于概率计算、ID 映射和策略先验。

## 目录与文件

每个赛季/玩法配置版本一个目录（注意区分 `season` 如 `S20` 与 `mode/setId` 配置代号如 `"19"`）：

```text
<seasonOrSet>/<configVersion>/
  manifest.json    # schema、season、setId/mode、modeName、clientBuildGuid、rulesVersion、各文件 SHA-256、来源 URL/缓存路径、采集时间、verified 状态
  units.json       # 图鉴/单位定义行：definitionId, poolKey, star, costTier, shopCost(可空), sellGold, kind, poolEligible, name, speciesTags, classTags, traits[]
  pool.json        # 实际共享池条目：poolKey, initialCopies(可空), shopEligible, verified, source
  odds.json        # 精确等级 -> 费用档概率数组（档数由规则定，不写死 5；等级不写死 1..11）
  traits.json      # 按羁绊聚合的档位列表（traitKey/checkId -> name -> [{numList/阈值, 效果文本}]）
  items.json       # 装备：id, name, type, synthesis1, synthesis2（"0" 表无配方）、emblemTraitId（纹章 fetterID）、icon
  augments.json    # 强化符文：id, name, level, tags, desc
  ruleset.json     # 模式规则：costTierCount、starPoolConsumption、mergeArity、interestBands/cap、xpToNext、shopSlots、refreshCost、poolExemptKinds、eliminationReturnRule
```

当前已落地并由 `src/counter/id_catalog.cpp`（`IdCatalog::loadBundleDir`）与 `GameReader::loadLayoutBaseline` 消费的 `S20/19.19.3/` bundle 由 `tools/build_ruleset_bundle.py` 确定性生成，包含 6 个 JSON：`manifest.json`（`schema/season/mode/setId/clientDataVersion/rulesVersion`、5 个数据文件 SHA-256、`bundleFingerprint`、来源缓存与基线哈希）、`units.json`（含 `shopPrice`，来自 `chess.js price` 并与真机 `TAC_BuyHero._iCostMoney` 交叉核对）、`pool.json`、`odds.json`、`ruleset.json`、`layout_baseline.json`（供 `LayoutOffsetsConfig` 加载的十进制偏移与 GA RVA）。

另已落地 `traits/items/augments` 三张静态表（由 `tools/build_static_tables.py` 确定性生成，2026-12-24）：
- `traits.json`：`trait.js` 108 行按 `checkId` 聚合为 **49** 个羁绊实体（`species` 35 + `class` 14，`type` 0↔`species`、1↔`class` 已与 `chess.js` 集合精确相等核验），每项含 `checkId/name/type/kind/maxLevel/thresholds`（由 `numList` 解析并与各级 `num` 交叉一致）和各级 `{level,num,desc}`。
- `items.json`：172 件装备（`id/name/rawType/kind/components/emblemTraitId`），8 种 `rawType` 显式映射 `kind`；`components` 为 `[]`（`synthesis1/2` 均为 `"0"` 无配方，共 117 件）或两个非零且在装备表内闭合的材料 ID（55 件），**绝不生成组件 `0`**；21 个纹章 `emblemTraitId` 均命中 `traits.json` `checkId`。
- `augments.json`：364 个强化符文（`id/name/level/isLegend/heroEnhancementType/desc/icon`），`level` 从字符串解析为 1..3 整数，`isLegend` 从整数 `is_legend`（当前全为 0）转为 JSON 布尔。
- `static_tables_manifest.json`：独立 sidecar manifest（不改动主 `manifest.json`），记录三张源缓存路径/SHA-256/`time`、`files` SHA-256 与 `bindingFingerprint`（与主 bundle 同 canonical 公式），其 `season/mode/clientDataVersion/rulesVersion` 与主 bundle 完全一致；由 `src/counter/static_tables.cpp`（`StaticTables`）加载校验，并通过 `validateAgainstCatalog(cat)` 与主 `IdCatalog` 做版本身份和英雄 traits 闭合交叉校验（`static_tables_test` 4605 断言通过；缓存版本绑定为已核验，**运行时对象关联未验证**标记 `runtimeLinkageVerified:false`）。

## 硬性规则（来自本机 S20 缓存实测陷阱）

1. **图鉴行 `id` 不等于 `poolKey`**：已核验 S20 19.19.3 缓存 `chess.js` 的 487 个键均为 5 位数且首位为 `1..4`（1..4 星行编码），共有 **103 个唯一 `name`**（剔除 `price="0"` 或 `heroType!="0"` 后 93 个），按 `id % 10000` 分为 128 个形态后缀组（119 组 4 行、1 组 3 行、8 组 1 行），组内 `name` 与 `price` 一致。还存在 `11565` 这类与 `11550` 同名的不同后缀形态组（二者 `poolKey` 分别为 `11565` 与 `11550`，不合并）、`mapID` 行变体 ID（非连续编号）以及名称区分形态（如 `阿卡丽(K/DA)` 与 `阿卡丽(真实伤害)`）。当前 bundle 预计算 `definitionId -> poolKey`（同组 1/2/3/4 星行共享该组首位为 `'1'` 的 1 星组根作为 `poolKey`，非池行 `poolKey=0`），运行时再与 live `CTAC_HeroKuGroup.m_mapQualityHeroKu` 键集交叉门控，不得把 487 行当成 487 个独立池英雄。
2. `mapID` 是行变体标识，不是 `version-config` 的玩法 `mode`；`setid`/`planID`/`setID` 字符串与数字类型混用，导入时规范化。
3. 字段里的 `buyPrice` 在当前缓存全为字符串 `"0"`，**不能当购买价**；费用档读 `price`（绝不能按 `id` 数字位猜费用，如 `13567` 悠米 `price="4"` 是 4 费）。`shopPrice` 取 `chess.js price`（1..5），已与真机商店槽 `TAC_BuyHero._iCostMoney` 交叉核对一致，运行时仍以商店槽 live `_iCostMoney` 为准；`price="0"` 的非池行 `shopPrice` 为 `null`。`sellPrice` 是出售价格（不可出售召唤行含 `-1` 哨兵，转为 `sellGold=null`），不能用来推卡池张数。
4. `species`/`class` 含 `|` 多值（如 `"509|511"`）和哨兵 `""`、`"0"`、`"-1"`；拆开后过滤哨兵（哨兵保留在 `sentinelFlags` 供审计）再匹配 `traits.json` 的 `checkId`。当前缓存中装备 `fetterID` 非空值全部命中 `checkId`；`species/class` 过滤哨兵后也能闭合。
5. 羁绊表 `trait.js` 的 108 行是**多个羁绊 × 多个档位**（同一羁绊不同 `level`/`num`/`numList`），必须按羁绊实体聚合档位数组，不能当成 108 个独立羁绊。
6. 装备 `synthesis1`/`synthesis2` 的 `"0"` 表示无合成材料，不生成 ID 0 装备；装备分类字符串（基础装备/成型装备/光明武器/神器装备/转职纹章/辅助装备/特殊装备/`-1`）映射为明确枚举，消耗品和特殊装备单独标注。
7. 外层缓存 JSON 的 `d` 字段有的是字符串形式的 JSON、有的已是对象，解析器两种都处理并做类型校验；缓存文件 mtime/`t` 与 JSON 内 `version/time` 分开记录。
8. **已核验与未核验边界（2026-12-24 真机核验后更新）**：初始池每费张数 `poolInitCountByCost = {1:30, 2:25, 3:18, 4:10, 5:9}` 与 L1–L10 等级费用权重 `levelWeightsPercent`（每行 sum=100）已于 2026-12-24 通过真机 `CTAC_HeroPool`（`m_iInitCount` 全链表遍历统计 `poolSummaryByQuality` 满足 `sumInit == kinds * initPerCost`、`m_mapLevelWeigth` 实测）核验，并落入 `S20/19.19.3/` bundle；双来源证据为 `data/dumps/baseline/jkchess_hd-2022.3.54f1/live_offsets_verified.json` 与 `data/dumps/live/prep-verified-20261224-032342/verified_state.json`（另附 `build/pool_nodes_live.json` 63 节点子集与 `poolSummaryByQualityObserved` 原始实测快照）。1–3 星池消耗按标准 3 合一取 `poolCopiesOut = 1/3/9`（`mergeArity=3`，`verified:true`）。**仍未核验**的项保持 `verified:false`（对应字段为 `null` 或仅作展示候选）或由运行时读取：利息上限/利息档位生效值（`interestBandsCandidate=[10,20,30,50]` 仅候选展示）、XP 表（`xpToNext={}`）、刷新费静态值（`refreshCost=null`，运行时读 `CPlayer.refreshCost (CostData*) -> CostValue`）、4 星池消耗（`poolCopiesOut=null`，`poolCopiesConsumed(4)` 返回 `nullopt` 失败关闭）、空费用档重归一化与商店退池时序、淘汰回流区间（`eliminationReturnRule="unverified_interval_envelope"`），以及 L11 及以上等级权重（`odds.json` 不写 L11，`levelWeightsPercent(11)` 返回 `nullopt`）。策略层对未核验项继续使用 `OddsUnavailable`/`PoolEstimate` 失败关闭语义，禁止拿样例表做实战计数。

## 文件格式入库约束

- 可以入库：工具脚本、schema 文档、小尺寸且来源明确的示例数据或经核验的小配置片段（遵守大小与版权边界）。
- 不入库：完整运行时 dump、解密后的 `global-metadata.dat`、`script.json`、`dump.cs`、游戏完整 AssetBundle/`.cos` 包、卡密和账号相关数据。
