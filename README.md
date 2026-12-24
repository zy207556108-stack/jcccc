# jcc

《金铲铲之战》PC 版外部辅助：记牌器、建议型策略助手（Advise）以及后续受控的自动拿牌/自动 D 牌。当前仓库已实现窄只读后端 `IReadBackend`、运行时只读 `Il2CppRuntime`（`FieldInfo` 布局与容器解析）、外部算法解密与 `GameReader` 对局绑定、规则集 bundle/`IdCatalog`、修正后的 `Pool`/`Picker` 精确概率与买牌模型、`Observe/Advise` 状态机与 `jcc` CLI、只读探针 `jcc_probe`、常驻驱动宿主 `jcc_drv_host`（含按 PID 隔离的 `pinfo`/`rscatter` 命令），以及**已验证的离线元数据解密工具**。默认产品边界为外部只读 + Advise（建议层），不写游戏内存、不注入、不开放自动输入。

## 当前实时会话状态（新对话请先读）

**驱动通过 SDK 云下发方式加载并常驻内核（服务 `zqlpyxjggh` 当前 `Running`），用户态常驻宿主当前 PID `19760`（2026-12-24 05:19:40 最后一次热切换后的最终构建：`requireAdministrator` + `PerMonitorV2` 清单，含 `scatter`/`pinfo`/`rscatter`/`rscatter_hex` 只读命令、`rscatterHex=1` 能力位、原子 `.rsp` 提交、硬件 scatter 全进程自检、命名事件唤醒与 `heartbeat.txt`/`crash_report.txt`；幂等恢复脚本 `python tools/start_driver_host.py` 需管理员终端运行）。** 当前游戏 `jkchess_hd.exe` **未运行**，宿主与驱动正常驻留、`inbox`/`work` 目录 0 残留文件，租约继续倒数（`ExpiresAtUnix=1798134271`，本地 `2026-12-25 01:44:31` 到期，`Deducted=0`、`BalancePoints=6`）；下局游戏启动后由客户端按新游戏 PID 自动绑定与定位对局根。

已完成两局真机**外部只读**核验（零写入、零注入、零远程调用）：运行时 `FieldInfo` 偏移与 `dump.cs` 全部对上；商店主平面 `CSoGame._vecBuyHero`、玩家主表 `m_vecPlayer`（排除 `m_mirroPlayer` 与 `_mySeatId` 本地座位匹配）、共享牌库 `m_iCount`/`m_iInitCount` 与等级概率表均已在线读取实证；金币/等级/经验/血量的线性包装加密已在外部算法重放解密（`M/X` 每局动态变化、整除与镜像双校验，解密等级两次与画面小小英雄角标一致）。

**2026-12-24 C++ 工程化全量落地与验证（P0/P1/P2 代码均完成）：**
- **P0 只读后端、IL2CPP 与正式对局绑定**：窄 `IReadBackend`（`src/drv/read_backend.h`）只暴露只读方法；正式 `HostClientReadBackend` 在进程内直连宿主文件队列（不链 SDK、不 spawn `send` 子进程、不开目标进程句柄，支持内联 `rscatter_hex` 与文件 `rscatter` 双路径、前后 CR3 校验与逐项 `ok` 严格隔离）。`GameReader`（类/`FieldInfo` 缓存、声明类 `static_fields`、闭合泛型解析、`m_vecPlayer`/`m_mirroPlayer` 隔离、动态 `M/X` 外部解密 + 余数与镜像 fail-closed、O(1) 静态快链 + 有界 BFS 兜底、`sceneEpoch` 根失效清空、UI `Il2CppString` 金币/5 槽第二平面对照）与 JSON 序列化已完成，`game_test` **613 断言全过**。真机内核驱动上对无害子进程 200KB 读取与内联部分失败隔离已实测通过。
- **P1 计数/买牌/规则集修复**：`docs/04` D01–D13 与两条错误测试断言已修；实测初始池 `30/25/18/10/9` 与 L1–L10 权重、`poolKey` 分层与 `m_iCount` 主平面落地。`countertest` 161、`counter_model_test` 227（含真实 bundle 集成非 SKIP）、`id_catalog_test` 403、`static_tables_test` 4605 断言全过；概率引擎与 Python 精确有理数对拍 **45/45**（误差 ~1e-16），规则集独立交叉核验 **98/98**；真实第 2 局回放夹具已入库 `data/replays/S20-19.19.3/` 并通过 `jcc --replay` 确定性测试。
- **P2 工程卫生与三配置构建审计**：`sdk_key.h` 已 `git rm --cached` 并移出 `src/`，源码默认不内嵌卡密，改用限权 `build/drv_host/driver_key.txt`；全配置统一 `/MT`；`probe.cpp` 三类问题修复并有 5 项 CTest；`jcc.exe` 与 `jcc_probe.exe` **仅导入 `KERNEL32.dll`**、含 `asInvoker` 清单、通过 `tools/audit_binary.py` 全部 **10 项硬检查**（`/MAP` 模块核对无 SDK/写模块）。主 `build`（RelWithDebInfo）、`build/offline-release`（`JCC_WITH_SDK=OFF`）、`build/debug-full`（Debug `/MT` 全量）**三套 CTest 均 20/20 全过**，审计工具自测 **29/29 全过**，`docs/audits` 全目录与 3 个 EXE 卡密字节扫描 **0 命中**。
- **宿主文件队列低延迟与权限实测**：消除了默认 15.625ms 计时器下 `Sleep` 量化导致的 31ms/62ms 往返（改为 `.rsp` 原子提交 + 快旋/高分辨率定时器 + 内联 `rscatter_hex` 省中转文件 + `pinfo` 模块缓存与全目标硬件 scatter）。实测单次 `readScatter` 平均 **2.25ms**、`processIdentity` 平均 **1.34ms**；模拟普通权限 Medium IL 非管理员终端下为 **2.27ms / 1.37ms** 且 `SetEvent` 唤醒与文件读写全部正常——因此**普通终端即可直接运行 `jcc`/`jcc_probe` 使用管理员宿主**。
- **仍需用户处理的卡点（醒后请看 `NEXT_SESSION.md` 顶部指南）**：(1) 原卡密在 git 初始提交 `5919a5d`（含远端跟踪引用）历史中，需在卡密供应商后台**轮换卡密**并把新卡密写入 `build/drv_host/driver_key.txt`；(2) 启动游戏进对局后做金币屏幕目测 `--once --expect-gold` 闭环、5 槽 UI 文本/目测核对，以及手动买 1 张牌的 `--observe-buy` 只读观察闭环（`GameReader` 在真实游戏进程上的端到端表现与 3 次刷新一致性也需开局实测）。

- **[D:\jcc\NEXT_SESSION.md](NEXT_SESSION.md)**（新对话与醒后操作指南，顶部为最新交接与任务状态）
- 新架构决策：`docs/06-decisions.md` ADR-019（生产经宿主文件队列访问驱动）、ADR-020（`poolKey` 与 `m_iCount` 主平面）、ADR-021（低延迟原子文件队列与内联 hex 协议）、ADR-022（O(1) 静态快链 + 严格根门）
- 构建/审计/性能/权限完整报告：`docs/09-build-audit.md`；可入库验证证据归档：`docs/audits/`；运行手册与构建门禁更新见 `docs/05-runbook.md`
- 已验证基线参数：`data/dumps/baseline/jkchess_hd-2022.3.54f1/live_offsets_verified.json`
- 单发只读快照工具：`python tools/live_snapshot_once.py`（游戏运行且在对局内时可用，结果写 `data/dumps/live/latest_snapshot.json`，校验失败拒绝输出）

离线元数据解密与 Il2CppDumper 产物已全部完成并验证；常驻驱动宿主源码为 `tools/drv_host.cpp`（target `jcc_drv_host`，当前已重新编译）。

## 当前真实结论（重评后）

- 目标进程：`jkchess_hd.exe`（受 TenProtect 壳保护的加载器），Unity 2022.3.54f1 / IL2CPP（元数据版本 31）。
- 磁盘 `global-metadata.dat` 只有 8 字节 `T_T  T_T` 是占位文件（位于安装根目录 `jkchess_hd_Data\il2cpp_data\Metadata\`）。真实元数据加密存放在 `GameAssembly.dll` 的 PE 资源 **类型 `"CFG"`、ID `130`** 中，经外层 XXTEA（`E8FF`）、头部 ChaCha 变体和字符串/字面量逐条 XOR 三层保护。
- **离线元数据已完整解密并跑通原版 Il2CppDumper v6.7.46**：`tools/decrypt_metadata.py` 端到端实测约 4.2 秒生成标准 v31 元数据（SHA-256 `e4507dd97f3dce11d8b941f62046ac2b3f380b519cb6ea56af6c0c9b75a14158`），产出 `dump.cs`、`script.json`、`il2cpp.h` 和 107 个 `DummyDll`。详见 `docs/02-data-pipeline.md`。
- **运行时类型布局优先读 `FieldInfo`**：静态代码已证实全局 assembly 向量、class cache 和 `Il2CppClass`/`FieldInfo` 偏移（见 `docs/02` 第 4 节），外部只读拿当前进程真实字段偏移与已解码的类/字段名，不远程调用 `il2cpp_*`。
- **方案边界澄清**：“不向游戏进程写内存/不注入”不等于“整机零副作用”。现有 SDK 默认兼容链含 BYOVD（`avgSP_Avar`）和临时清零 `CI!g_CiOptions` 的路径、强制 hypervisor、24h 云租约；DWM 绘制会接管 `dwm.exe`/DXGI COM 虚表且默认开启防截屏。因此**驱动准入实验排在游戏 attach 之前**，并优先评估常规签名只读后端（B1）与建议层模式（Advise）。
- **`counter::Pool`/`pick::Picker` 原确定性逻辑缺陷（`docs/04` 第 1 节）已修复并有单测覆盖**；但自动输入仍默认禁止（演进路线 `Observe → Advise → Assist → 单模块受限 Auto` 受 ADR-013 与 G4–G6 门禁独立约束，当前正式构建只实现到 Advise）。
- 详细方案重评与证据总览见 `docs/08-plan-review.md`，各子任务完整审查报告在 `docs/reviews/2026-12-24/`。

## 文档

| 文件 | 内容 |
| --- | --- |
| `docs/00-architecture.md` | 修订后分层、多平面数据模型、`IReadBackend` 契约、近似一致性与构建隔离 |
| `docs/01-roadmap.md` | 修订后 M0–M6 路线图，驱动准入 G1 门与建议层优先的 Go/No-Go 标准 |
| `docs/02-data-pipeline.md` | 已验证元数据解密算法与工具、运行时 `FieldInfo` 偏移、字段加密与真实 `dump.cs` 候选类 |
| `docs/03-detection-surface.md` | ACE 静态方案与本机基线、SDK BYOVD/DWM/输入真实驻留、分层反检测与 G0–G6 矩阵 |
| `docs/04-features.md` | 现有代码缺陷清单、完整自走棋能力矩阵、精确无放回概率与配置/权限契约 |
| `docs/05-runbook.md` | 路径、环境（HVCI 等）、离线构建、分阶段真机实验规程、急停与恢复 |
| `docs/06-decisions.md` | 更新后的 ADR（保留历史编号，标注替代与修订关系） |
| `docs/07-research-log.md` | 观察证据、哈希、VA/偏移、重评研究日志与最新未解决项表 |
| `docs/08-plan-review.md` | 本次方案是否需要修改的总评审结论、已验证与未验证清单 |
| `docs/09-build-audit.md` | 三套构建配置（含 Debug `/MT` 与 `SDK=OFF`）20/20 测试、10 项二进制门禁、真机文件队列延迟与 Medium IL 权限实测报告 |
| `docs/reviews/2026-12-24/` | 并行子审查的完整报告与 ACE 哈希/服务清单 |

## 构建、测试与离线解密

需要 VS 2022 BuildTools、CMake、Python（含 `pefile`）。SDK 静态库为 `/MT`，CMake 已统一所有配置（含 Debug）为 `MultiThreaded`（`/MT`），Debug 链 `jcc_drv_host` 实测无 `LNK2038`。生产目标 `jcc`/`jcc_probe` 不链接 SDK，SDK 只链接到常驻 `jcc_drv_host`（以及无人链接的隔离研究静态库 `jcc_sdk_research`）。

```bat
build.bat
ctest --test-dir build --output-on-failure
```

离线测试与二进制审计现已对齐正确契约：原先固化错误预期的两条断言（等级回退、槽位优先）已改为正确断言，并新增 `counter_model_test`、`id_catalog_test`、`static_tables_test`、`read_backend_test`、`il2cpp_test`、`game_test`（613 断言）、`app_test`、5 项 `probe_*` 与 3 项 `jcc` CLI 离线测试，共 **20 项 CTest** 在主 `build`（RelWithDebInfo）、`build/offline-release`（`JCC_WITH_SDK=OFF`）与 `build/debug-full`（Debug `/MT`）三套配置中全部 **20/20 通过**。`build/jcc_probe.exe` 重写后实测只导入 `KERNEL32.dll`（无 `RPM/WPM`/`DeviceIoControl`/`OpenProcess` 与 `avgSP_Avar`/`g_CiOptions` 字符串）；`jcc.exe`/`jcc_probe.exe` 由 `tools/audit_binary.py`（CTest `audit_production_binaries`）做 `/MAP`、导入表、字符串、URL 与卡密泄漏自动门禁，审计产物见 `build/audit/` 与归档的 `docs/audits/`。

另提供不加载驱动、不连宿主的离线命令：`build/jcc.exe --self-check`（规则集/`Pool`/`Picker` 自检）和 `build/jcc.exe --replay <快照JSON>`（确定性回放建议）。

从磁盘 `GameAssembly.dll` 离线解密标准 IL2CPP v31 元数据（只读文件，不启动游戏、不加载驱动）：

```powershell
$ga = 'D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)\x64\package\GameAssembly.dll'
python tools/decrypt_metadata.py `
  --game-assembly $ga `
  --out data/dumps/derived/jkchess_hd-2022.3.54f1/global-metadata.dat `
  --manifest data/dumps/derived/jkchess_hd-2022.3.54f1/metadata_manifest.json
```

`data/dumps/` 已被 `.gitignore` 忽略，dump 产物与卡密不入库。

## 目录

| 路径 | 职责与当前状态 |
| --- | --- |
| `src/drv/` | 窄只读 `IReadBackend`（`read_backend.h`）与常驻宿主文件队列客户端 `HostClientReadBackend`；无句柄进程 StartTime 查询；旧可写 `drv_sdk`/`drv_mock` 仅隔离在 `jcc_sdk_research`；`sdk_key.h` 已移出跟踪（`.example` 模板） |
| `src/mem/` | 基于 `IReadBackend` 的只读类型化读取、指针链、严格 UTF-16 `Il2CppString` 解码（`readOr` 仅限可选装饰字段；无写入与全模块扫） |
| `src/counter/`、`src/auto/` | 修复后的 `Pool`、精确无放回概率 `probability`、规则集 `IdCatalog`、买牌建议 `Picker`（D01–D13 已修，纯函数不碰驱动/OS） |
| `src/il2cpp/` | 运行时 `Il2CppRuntime`：锚点校验、classCache/类头/`FieldInfo` 缓存、闭合泛型按需解析、`List`/`LinkedHashMap` 严格 fail-closed 适配 |
| `src/game/` | `GameSnapshot` 领域模型与 JSON 回放、`GameReader` 缓存根链低频只读绑定（`m_vecPlayer` 镜像隔离、动态 M/X 解密校验、`sceneEpoch` 根失效、UI `Il2CppString` 金币/槽位第二平面）、`counter_adapter` |
| `src/app/` | `Observe/Advise` 状态机 `RuntimeController`（原子急停、退避/暂停/租约监控、确定性回放）与 `jcc` CLI（`--once`/`--watch`/`--self-check`/`--replay`/`--observe-buy`），无输入后端 |
| `src/input/`、`src/ui/` | 规划：受控输入队列与 Overlay 后端抽象（未开放，门禁未验收） |
| `tools/probe.cpp` | 重写后的只读诊断探针（宿主只读客户端默认后端 + 本进程只读 `--mock`，正确返回码与 `--key` 拒绝） |
| `tools/audit_binary.py`、`tools/build_ruleset_bundle.py`、`tools/verify_ruleset_crosscheck.py`、`tools/dev_build.ps1` | 生产二进制 `/MAP`/导入/字符串/URL/卡密门禁、规则集 bundle 生成与独立交叉核验、隔离目录构建辅助脚本 |
| `tools/decrypt_metadata.py`、`tools/xxtea_decrypt.cpp` | **已实现并验证**：PE 资源 130 → 三层解密 → 标准 v31 元数据重排 |
| `data/sets/` | 赛季/模式规则数据格式说明（`IdCatalog` 与 `poolKey` 分层、规则核验状态） |
| `data/dumps/` | 本地解密元数据、Il2CppDumper 输出与实验基线（不入库） |
| `third_party/sdk/` | DEV_TAO_VM SDK（目录名 2.4.5，闭源 `.lib` 需以 SHA-256 锁定并审计） |
