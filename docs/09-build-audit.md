# 09 构建、链接审计与真机只读性能/权限核验报告（2026-12-24）

本报告汇总 P0（C++ 正式只读绑定）、P1（记牌/概率/规则集/静态表）、P2（只读后端拆分、`/MAP` 与导入表门禁、Debug `/MT`、`probe.cpp` 修复、卡密移出跟踪）以及后续阶段（低延迟宿主文件队列、静态快链根发现、普通权限 `asInvoker` 实测）的最终验证结果。所有测试与审计均基于**最终代码**跑通。

## 1. 构建配置与目标隔离

### 1.1 三套独立构建目录全量 CTest 结果（全部 20/20 通过）

| 构建目录 | 配置 | `JCC_WITH_SDK` | 目标范围 | CTest 结果 |
| --- | --- | --- | --- | --- |
| `build/` | `RelWithDebInfo`（`/MT` `/O2`） | `ON`（只用于宿主 `jcc_drv_host` 与隔离研究库 `jcc_sdk_research`） | 全部生产 EXE、测试 EXE、宿主、研究库 | **20/20 通过**（约 15.1s） |
| `build/offline-release/` | `RelWithDebInfo`（`/MT`） | **`OFF`** | 纯离线/只读生产目标与测试（不编 SDK 目标） | **20/20 通过**（约 16.0s，含 `audit_production_binaries` 等全部 3 个脚本门禁） |
| `build/debug-full/` | **`Debug`（`/MT`）** | `ON` | 全量目标（含 Debug `jcc_drv_host` 链 SDK `.lib` 与 `jcc_sdk_research`） | **20/20 通过**（约 15.5s + 跨检，无 `LNK2038`） |

- CMake 固定 `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`，消除了 Debug `/MTd` 与 SDK `/MT` 静态库的 `LNK2038` 冲突。
- `jcc_drv_host.exe` 内嵌 `requireAdministrator` + `PerMonitorV2` 清单（`target_sources(drv_host.manifest)` + 链接选项 `/MANIFESTUAC:level='requireAdministrator' uiAccess='false'` 组合，`mt.exe` 合并无冲突）。正式 `jcc.exe` 与 `jcc_probe.exe` 内嵌 `asInvoker` + `PerMonitorV2` 清单（`src/app/client.manifest`）。

### 1.2 链接关系与 `/MAP` 拉入对象

- `jcc_core_read`：`read_backend` 宿主文件队列客户端（`host_client_read_backend.cpp`）、`process_identity_win.cpp`、只读 `mem`、`il2cpp_runtime`、`game_reader`、`snapshot_json`、`counter_adapter` —— **不链 SDK `.lib`**。
- `jcc_counter`：`pool`、`probability`、`id_catalog`、`static_tables`、`picker`（纯领域逻辑，零驱动/SDK/OS 句柄依赖）。
- `jcc_app_lib`：`runtime_controller`（`Observe/Advise` 状态机，无输入后端）。
- 正式 `jcc` 链接 `jcc_app_lib` + `jcc_core_read` + `jcc_counter`；正式 `jcc_probe` 只链宿主文件队列客户端相关对象；`tools/probe.cpp` 通过 `createHostClientReadBackend()` 工作。
- 旧可写 `drv_sdk.cpp` / `drv_mock.cpp` 只存在于 **`jcc_sdk_research`**（无任何生产或测试 EXE 链接它；`drv_host` 直接编译 `tools/drv_host.cpp` 链 SDK `.lib`）。mock 仅存在于 `tests/mock_read_backend.h`（头文件测试专用）。
- `src/` 全部生产 `.cpp` **0 处 `<filesystem>`**：根除了 MSVC `libcpmt.lib(filesystem.obj)` 传递拉入 `DeviceIoControl` 的问题。

`/MAP` 实测拉入的项目 `.obj` 列表（`audit_binary.py` 解析）：

| 二进制 | `projectObjectsInMap` | 排除项核验 |
| --- | --- | --- |
| `jcc.exe`（12 个） | `cli_main`、`counter_adapter`、`game_reader`、`host_client_read_backend`、`id_catalog`、`il2cpp_runtime`、`picker`、`pool`、`probability`、`process_identity_win`、`runtime_controller`、`snapshot_json`（均为 `.cpp.obj`） | 无 `probe`、`drv_sdk`、`drv_mock`、SDK `.lib` 或 `third_party/sdk` 路径；6 个核心 stem（`cli_main/runtime_controller/host_client_read_backend/game_reader/pool/picker`）全在图 |
| `jcc_probe.exe`（3 个） | `host_client_read_backend`、`probe`、`process_identity_win` | 无 `cli_main`、`game_reader`、`pool`/`picker` 或 SDK/研究库对象 |

## 2. 二进制硬审计（`tools/audit_binary.py`，10/10 硬检查全过）

最终产物 SHA-256 与审计结果（归档 `docs/audits/binary-audit-jcc-and-probe-20261224.json`）：

| 二进制 | SHA-256 | 导入 DLL | 10 项硬检查 |
| --- | --- | --- | --- |
| `jcc.exe` | `00d13d6c76930292ddb9ad65dca2fa8c9670c044738efdd3e58ff7fcebab816f` | **仅 `kernel32.dll`** | 全 `True`（`AUDIT OK`，rc=0） |
| `jcc_probe.exe` | `2912e51a4459529acb62a42520b4772473deca7c94cc783e36432824c415050e` | **仅 `kernel32.dll`** | 全 `True`（`AUDIT OK`，rc=0） |
| `jcc_drv_host.exe` | `05c35d235f6baac5dbbc77bc181702a377861e909815e9294d4ee764d31e6eb7` | 含 SDK 链入导入（宿主为唯一 SDK 持有者） | 卡密字节扫描 0 命中，含 `requireAdministrator` 与 `PerMonitorV2` |

10 项硬检查依次为：`noForbiddenImports`、`noSuspiciousDllPaths`、`noForbiddenStrings`、`noUrls`、`noSecretInBinary`、`mapPresentAndValid`、`mapCoreModulesLinked`、`mapNoForbiddenObjects`、`mapNoSdkLibs`、`mapHasProjectObjects`。

说明项（非缺陷，口径已核实）：
- `urlsFound` 原始字段记录到 2 个字符串：`http://schemas.microsoft.com/SMI/2005/WindowsSettings` 与 `http://schemas.microsoft.com/SMI/2016/WindowsSettings`。它们来自内嵌 DPI 感知清单的 XML 命名空间标识符 URI（不做网络请求），在 `audit_binary.py` 的 `BUILTIN_ALLOWED_XML_NAMESPACE_URLS` 精确白名单内，因此硬检查 `noUrls=True`；任何其它 URL 仍硬失败。
- `suspiciousImportsInfo`（提示性非硬失败）中每个 EXE 有 1 项 CRT 自带的 `ResumeThread`；`RPM`/`WPM`/`OpenProcess`/`DeviceIoControl`/`CvmMemWrite` 等硬禁用导入均为 **0**。
- 卡密布尔检查：用 `build/drv_host/driver_key.txt` 读取的真实卡密做 ASCII 与 UTF-16LE 字节匹配，三个 EXE 全部为 `False`（不在二进制中）。`docs/audits/` 全目录 **14 个文件**再做 ASCII/UTF-16LE 字节扫描，**命中文件数 = 0**；审计自测摘要 JSON 同时断言不含测试假 key 标记串。

### 2.1 审计工具自测

`build/work_audit_test/run_selftest.py` 覆盖：导入名归一化（`_name@N`/大小写/精确边界 `OpenProcess` vs `OpenProcessToken`）、SDK 库路径/`drv_sdk`/`drv_mock` map 拒绝、字符串 ASCII/UTF-16 覆盖层检测、URL 默认严格与白名单豁免、`DeviceIoControl` 严格与显式豁免、卡密 ASCII/UTF-16 检出且报告不回显明文、map 成对顺序与缺 map/`--map-optional` 语义、坏 PE/缺 EXE/map 数量不匹配退出码 2、真实构建与全新隔离构建 `jcc`/`jcc_probe` 审计。

最终结果：**29/29 全过（`SELFTEST ALL PASS: 29/29`）**。脱敏摘要归档 `docs/audits/audit-tool-selftest-20261224.json`（仅保留 `name/pass/expectedExitCode/actualExitCode`）。开发期三处测试脚本本身问题已修正（旧隔离目录未重编导致 map 只有旧空壳 `cli_main`、多余假设 `jcc_probe` 必须导入 `GetCurrentProcessId` 与精简链接冲突、把含白名单 URI 的原始 `urlsFound` 当成未过滤命中）。

### 2.2 源码能力边界扫描

正式生产源码目录（`src/il2cpp`、`src/game`、`src/app`、`src/counter`、`src/auto`、`src/mem` 及 `src/drv/host_client_read_backend.cpp`、`process_identity_win.cpp`）与 `tools/probe.cpp` 中无 `WriteProcessMemory`、`CvmMemWrite`、`OpenProcess`、`ReadProcessMemory`、`CreateRemoteThread` 调用；`RuntimeController::isActionAllowed()` 恒 `false`，`GameReaderConfig::enableAutoEligibility` 默认 `false`，正式产品不进入 `Assist/Auto`，无输入后端。

## 3. 测试矩阵与断言统计

主 `build` CTest 20 项全过（另 3 套构建目录也各 20/20）：

| 测试目标 | 类型 | 实测结果 |
| --- | --- | --- |
| `selftest` | 只读 `mem` 与 `MockReadBackend` | **49 断言通过** |
| `countertest` | `Pool`/`Picker` 回归（含修正后的等级查找与愿望优先两条断言） | **161 断言通过** |
| `counter_model_test` | D01–D13、精确无放回分布与暴力 oracle、区间包络、live `m_iCount` 模式、真实 bundle 集成 | **227 断言通过**（`BUNDLE_INTEGRATION: PASS` 非 SKIP） |
| `id_catalog_test` | manifest/SHA-256 绑定、U19 篡改、U21 池键/schema、U42 缓存解析 | **403 断言通过**（U19 18/18、U21 12/12、U42 30/30） |
| `static_tables_test` | `traits`/`items`/`augments` 静态表哈希绑定与跨引用闭合 | **4605 断言通过**（主 6 文件 SHA-256 不变） |
| `il2cpp_test` | `Il2CppRuntime` 类缓存、声明类 `static_fields`、泛型 `FieldInfo`、容器严格解析 | **185 断言通过** |
| `read_backend_test` | `HostClientReadBackend` 模拟宿主文件队列协议（对模拟宿主走文件版 `rscatter`） | **109 断言通过**（连续运行稳定） |
| `game_test` | `GameReader` 全合成夹具 + O(1) 静态快链专测 + JSON 无损往返 | **613 断言通过**（新增 14 项快链断言） |
| `app_test` | `RuntimeController` 状态机、锁外 panic、退避/暂停/租约、回放确定性 | **236 断言通过** |
| `probe_*`（5 项） | `probe_mock_ok`、`probe_mock_self_name_ok`、`probe_mock_bad_name_rejected`（rc=1）、`probe_mock_failed_read_nonzero`（rc=1）、`probe_cli_key_rejected`（rc=2 不回显 key） | **5/5 通过** |
| `audit_production_binaries` | `audit_binary.py` 对正式 `jcc`/`jcc_probe` 的 10 项硬门禁 | 通过（见第 2 节） |
| `ruleset_crosscheck` | Python 独立交叉核验 S20 `19.19.3` 规则集 bundle | **98/98 通过** |
| `probability_realdata_crosscheck` | Python `Fraction` 精确有理数对拍 C++ `computeShopDistribution`（真机全池 `sumCount` 与商店 `m_iCount`） | **45/45 通过**（最大 PMF 误差 `2.22e-16`） |
| `jcc_cli_help` / `jcc_self_check` / `jcc_replay_real_fixture` | 正式 `jcc.exe` 帮助、`--self-check`、真实第 2 局备战回放夹具（`deterministic` 自检） | **3/3 通过** |

C++ 核心单元断言合计 **6,588 项全过**（49+161+227+403+109+185+613+236+4605）。

额外入库/本地数据产物：
- `data/sets/S20/19.19.3/`：主 bundle 6 文件 + 静态表 4 文件（`traits` 49、`items` 172 其中 55 条双材料配方全闭合、21 纹章全中羁绊 `checkId`；`augments` 364 个）+ `static_tables_manifest.json`。初始池实测 `30/25/18/10/9`（聚合出 114 个 `poolKey`，如档 1 因 `101/102` 两个 1 费合计 60），L1–L10 实测权重，L11 与 4 星池消耗保持未核验 fail-closed。
- `data/replays/S20-19.19.3/prep_window_a_b.json` + `manifest.json`：由第 2 局 `verified_state.json` 生成（塔里克/卡尔萨斯/卡蜜尔/奎桑提/玛尔扎哈，金币 69、镜像 69、等级 4、M=37），来源 SHA-256 可溯。
- 真机 `StaticTables` 独立 Python 复核归档 `docs/audits/static-tables-indep-check-20261224.json`。

## 4. 真机内核驱动只读冒烟（对自派生无害子进程，非游戏）

`tools/verify_host_read_live.py` 自动编译 `tools/live_backend_smoke.cpp` 链接最新 `jcc_core_read.lib` 并配合正式 `jcc_probe.exe`，在当前常驻宿主 **PID `19760`** 与内核服务 `zqlpyxjggh`（`Running`，`VirtEnabled=0`）上实测全部通过（`docs/audits/host-cpp-backend-live-smoke-20261224.json`）：
- 200,000 字节单次严格读与期望缓冲逐字节一致（大于 8KB 内联阈值 → 自动走文件版 `rscatter`，仅 1 次 wire 往返）；
- 3 项小批量 `readScatter`（有效 / 未映射 `0x1` / 有效，均 ≤8KB → 走内联 `rscatter_hex` 路径）返回传输 `true` 且 `entry.ok` 精确为 `{true, false, true}`，首尾数据精确（验证内联 hex 解码、`ok` 行映射与固定步长槽位步进在部分失败时完全正确）；
- `jcc_probe --pid <pid> --read <va> 64` rc=0 且字节匹配；`--read 0x1 64` rc=1 fail-closed。

宿主 `status` 实测返回 `rscatterHex=1`，`driverInitialized=1 Connected=1 MemReady=1`，`auth.Deducted=0`、`BalancePoints=6`、`ExpiresAtUnix=1798134271`；`inbox` 与 `work` 目录在压测后均为 **0 个文件**。

## 5. 宿主文件队列低延迟改造与实测性能（ADR-021）

### 5.1 改造前实测与根因（宿主 PID `31784` 时测得）

用 `HostClientReadBackend` 对自派生子进程做 60 轮采样（预热后统计 35 轮）：

| 操作 | 改造前实测（均值 / p50） |
| --- | --- |
| `readScatter`（1 项、5 项或 23 项合批，每项 64B） | **31.14ms / 31.16ms**（与批内项数无关） |
| `processIdentity`（内部发 1 次 `pinfo`） | **61.80ms / 61.78ms** |
| 23 次串行 scatter 外推 | **~715ms**（一轮双读将超 1.4s） |

根因（用宿主内执行计时与绕过客户端 sleep 的原始自旋基准交叉定位）：
1. **Windows 默认计时器分辨率 15.625ms**：客户端收到 `.rsp` 后无条件 `Sleep(10)`（实睡 15.625ms）再比对，循环末尾再 `Sleep(2)`（又 15.625ms），合计精确落在 **31.25ms** 量化点；`pinfo` 稍慢一轮即变 `3×15.625 + 15.625 ≈ 62.5ms`，与 61.8ms 实测完全吻合。
2. 宿主 `.rsp` 用 `ofstream` **非原子直接覆盖写**，迫使客户端依赖 sleep 后二次读比对。
3. 宿主 `pinfo` 每次无条件 `CvmMemSetProcess` + `CvmModuleEnumerate` 全模块枚举 + PEB 读取（裸 `pinfo` 需 **8.5ms**）。
4. `testScatterOnce` 写死要求 `g_gaBase != 0`（非 `GameAssembly.dll` 进程永远不启用硬件 scatter），导致 `batchRead` 退化成逐项 `CvmMemReadVirtual` IOCTL（非游戏进程裸 `rscatter` 20 项需 **12ms**）。
5. `work` 目录堆积了历史 `send`/Python 客户端留下的 **14,923 个 `.rsp`/`.progress` 孤儿文件**；`send` 模式每条命令还多建 `.progress` 且不清理 `.rsp`（还遇到 `ifstream` 未关闭即删文件的共享冲突）。

### 5.2 改造措施（详见 ADR-021）

- 宿主 `.rsp`/`.bin`/`.ok` 全部 `.tmp` 写完后 `MoveFileEx` **原子提交**（`.rsp` 作为最后提交点）；`status` 新增 `rscatterHex=1` 能力位并新增 `rscatter_hex` 内联命令（配对参数直接进 `.cmd`，结果以 `'0'/'1'` ok 行 + 固定步长 hex 数据行进单个 `.rsp`，省掉 `.pairs`/`.bin`/`.ok` 三组文件）。
- 宿主 `pinfo` 模块基址按 `PID + CR3` 缓存、已同 PID 时跳过重复 `CvmMemSetProcess`，每次仍 `CvmProcGetInfo` 实时校验 CR3；硬件 scatter 自检改为对**主模块 PE 头前 0x100 字节**做 4 段 packed/strided 精确比对，使**任意目标进程**都能安全启用 `CvmMemReadVirtualScatter`；非 `snapshot` 命令不再创建 `.progress`；`send` 主动 `SetEvent`、关闭句柄后自删 `.rsp`/`.progress`。
- 客户端 `open()` 在已有 `status` 握手中解析 `rscatterHex=1`（旧宿主/模拟宿主无此标记 → 自动继续走原文件 `rscatter` 路径，`read_backend_test` 协议覆盖零干扰）；单项 ≤8KB 且按 ≤1024 项/≤32KB 分批走内联，大项走文件版 `rscatter`，保留全部 CR3 前后校验、父项 `ok` 全子片 AND 与失败关闭语义。
- 客户端 IPC 文件去掉 `FlushFileBuffers` 和 `MOVEFILE_WRITE_THROUGH`，`.rsp` 检测改为 `GetFileAttributesExW` 预检 + 即时无 sleep 复读核对 + 前 15ms `SwitchToThread()` 快旋 + `CreateWaitableTimerExW(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)` 1ms 精确定时兜底（只用 `KERNEL32.dll` 导出，不引 `winmm.dll`）。
- `processIdentity` 的 `NtQuerySystemInformation` StartTime 复查按 1 秒节流（`attach` 每次仍实时查并核对 `expectedStartTime`；每轮 `pinfo` 仍实时校验 CR3，CR3 变化立即 fail-closed）；`GameReader` 双读间隔 `stabilizeGapMs` 也改用高分辨率可等待定时器精确睡眠（不再被量化到 46.9ms）。

### 5.3 改造后实测结果（宿主 PID `19760`，60 样本/轮）

| 指标 | 管理员权限进程 | 普通权限 Medium IL 非管理员进程（Administrators 降 deny-only） |
| --- | --- | --- |
| `HostClientReadBackend.processIdentity` 平均 / p50 / p95 | **1.34ms / 1.32ms / 1.47ms** | **1.37ms / 1.34ms / 1.61ms** |
| `readScatter` 1×64B 平均 / p50 / p95 | **2.25ms / 2.19ms / 3.23ms** | **2.27ms / 2.20ms / 3.24ms** |
| `readScatter` 23×64B（一次调用）平均 / p50 / p95 | **2.35ms / 2.31ms / 2.71ms** | **2.38ms / 2.32ms / 3.36ms** |
| 调用方 `canSignalHostWakeEvent`（`OpenEventW`+`SetEvent`） | `true` | `true` |

相对改造前：`readScatter` 单次往返从 31.14ms 降到 **2.25ms（约 13.8 倍）**，`processIdentity` 从 61.80ms 降到 **1.34ms（约 46 倍）**。

权限与文件/事件 ACL 实测（`docs/audits/medium-il-client-check-20261224.json`）：用 `CreateRestrictedToken(DISABLE_MAX_PRIVILEGE)` + `Administrators` 组 `SE_GROUP_USE_FOR_DENY_ONLY` + `TokenIntegrityLevel=Medium` 构造模拟真实 UAC 非提升终端的令牌，子进程实测 `OpenEventW` 句柄非空、`SetEvent` 成功、inbox/work 写删均 `true`，`jcc_probe` 经宿主读取 rc=0，`jcc --once`（游戏未开）正常走到查询进程列表并返回“未找到目标进程” rc=2。

宿主热切换规程三次执行均 ~8–10 秒完成，**每次 `Deducted=0`、`BalancePoints=6`、`ExpiresAtUnix=1798134271` 不变**（证据 `docs/audits/host-fast-ipc-hotswitch-20261224.json`）。

`GameReader` 稳态（离线全链夹具、双读开启、`stabilizeGapMs=2ms` 测试值）实测：`tickBytesRequested=8553` 字节（约 8.35KiB）、`tickReadCalls=0`、`tickScatterCalls=23`、最大单块 `1256` 字节、夹具内耗时约 3ms。按真机文件队列单次内联 `rscatter_hex` 约 2.3ms 估算，真机稳态双读 `captureOnce` 的 IO 部分约 `23×2.3ms ≈ 53ms`，加 `processIdentity`（约 1.4ms）与默认 `stabilizeGapMs=40ms` 精确间隔合计约 **95ms/轮**，满足 200ms 轮询节奏（实际对局内耗时与 UI 平面可用性待开局实测确认）。

## 6. 对局根发现与生命周期（P0 收口）

- `GameReader`（`src/game/game_reader.cpp`）实现完整只读绑定：绑定核对 `PID/StartTime/CR3/GA`，类缓存与声明类 `FieldInfo`/`static_fields`（含泛型基类 `ms_instance`），泛型实例 `FieldInfo` 按实际 `klass` 解析；`m_vecPlayer` 主表与 `m_mirroPlayer` 镜像隔离（镜像只计数不入池/玩家统计）；外部算法 `plain = trunc((enc ^ X)/M) - 1` 每局动态读 `M/X`（`keyObj` 地址迁移有余数失败重读链机制），四字段余数为 0 与 `gold == m_iFakeMoney` 硬门 fail-closed。
- **O(1) 静态快链 + BFS 兜底（ADR-022）**：`discoverRoots` 在冷却检查之后、BFS 之前先尝试 `LockStepCoroutineAdapter.ms_instance → _World → CSoGame` 主链与 `ChessModelManager`/`TeamLeaderSoGame`/`SkillCalculator` 备用链，候选全部走与 BFS 完全相同的 `tryVerifyCandidates` 严格根门。专测证明在 `mode 3`（BFS 单独找不到根）下快链独立命中，且本次发现请求字节数 **<128KB**（未触发 BFS 固定 512KB classCache 扫描）；假目标（指针死胡同非 `CSoGame`）与断链（`_World==0`）均拒绝并正确回退 BFS fail-closed。
- 双读一致性签名只含商店语义、金币/等级与根/座位，**不含 `turnState`**；`turnState==13`（`GAME_END`）立即失效递增 `sceneEpoch` 并清空根/`keyObj`/池/UI 缓存，`12`（`TURN_USER_OUT`）按 `Settlement` 可读观察但禁 auto（另注意 `snapshot_types.h` 的 `isMatchEndTurnState` 内联 helper 把 12 也算结束，下游过滤若使用它需知悉，当前 `GameReader` 与 `counter_adapter` 链路已按各自测试语义验证）；`matchKey` 变化或根结构/座位破坏统一走 `invalidateMatchRoots`（`sceneEpoch` 恰好 +1）。
- **对真实游戏进程的 `GameReader` 端到端读取未做真机验证**（游戏未运行，且按用户睡眠约定不擅自启动游戏或登录账号），属于用户醒后开局验证项。

## 7. 工具与产物清单（新增/更新）

| 路径 | 作用 |
| --- | --- |
| `tools/audit_binary.py` | 10 项硬检查二进制门禁（内置两个 XML 命名空间 URI 白名单） |
| `tools/bench_host_rtt.cpp` | 宿主只读 RTT 基准（输出 JSON，自测 `canSignalHostWakeEvent`；编译参数见 JSON 归档） |
| `tools/verify_host_read_live.py` + `tools/live_backend_smoke.cpp` | 真机宿主 + C++ 后端对无害子进程的 200KB/部分失败隔离/`jcc_probe` 正负读冒烟 |
| `tools/build_ruleset_bundle.py`、`tools/build_static_tables.py`、`tools/verify_ruleset_crosscheck.py`、`tools/verify_probability_realdata.py`、`tools/build_replay_fixture.py` | 规则集/静态表生成与独立核验、有理数概率对拍、真实回放夹具生成 |
| `tools/dev_build.ps1` | 隔离构建目录一键配置/编译/测试脚本 |
| `docs/audits/` | 14 个归档证据 JSON（二进制审计、真机冒烟、延迟基准、快/热切换记录、中等权限核验、自测 29/29、静态表复核、概率/规则集交叉核验、CLI/回放核验） |
