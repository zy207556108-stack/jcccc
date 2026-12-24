# 05 运行手册（重评修订版）

> 本手册区分四种执行级别：
> - **离线级 L0**：只读文件、公开静态配置、本地单元测试，不加载内核驱动。
> - **系统级 L1**：加载/初始化驱动但不绑定游戏进程（G1 实验）。
> - **真机只读级 L2**：绑定游戏进程并做定点小块读取，不注入、不写目标、不绘制、不发输入。
> - **真机执行级 L3**：启用 overlay 或输入动作，只有在前序门全部通过后单独开放。
>
> 验收进度（2026-12-24 05:20 更新）：L0（离线解密/规则集与静态表/单测/三配置构建与 10 项二进制审计/自测 29/29）已全部完成并验证；L1（驱动 SDK 常驻加载、多次热切换 `exit_keep_driver` 重连且 `Deducted=0`）已验证（规范的 3 次 G1a 卸载循环与专项 60 分钟 G1b 未单独重跑）；L2 中 Python 研究链路已完成两局真机只读核验，正式 C++ 后端与宿主文件队列（含内联 `rscatter_hex`、普通权限 Medium IL）已在真机对自派生无害子进程核验通过，而正式 `GameReader`/`jcc` 对真实游戏进程的端到端对局验收（3 次刷新一致性、`--expect-gold`、`--observe-buy`）待用户开局后执行。L3（overlay/输入）尚未验收，默认禁用并保持 Advise 路线（`isActionAllowed()` 恒 `false`）。

## 1. 客户端路径与样本身份（已纠正）

客户端安装根：

```text
D:\WeGameApps\rail_apps\金铲铲之战 PC版（BETA测试）(2002867)
```

| 项 | 正确位置 |
| --- | --- |
| 主程序 | `<安装根>\x64\package\jkchess_hd.exe`（452,728 字节，受保护壳加载器） |
| 壳/基础库 | `<安装根>\x64\package\jkchess_hdBase.dll`（38,170,512 字节） |
| IL2CPP 映像 | `<安装根>\x64\package\GameAssembly.dll`（282,307,120 字节） |
| Unity 引擎 | `<安装根>\x64\package\UnityPlayer.dll`（32,694,832 字节） |
| Unity 数据目录 | `<安装根>\jkchess_hd_Data`（**不在** `x64\package\` 下） |
| 占位元数据 | `<安装根>\jkchess_hd_Data\il2cpp_data\Metadata\global-metadata.dat`（8 字节 `T_T  T_T`） |
| 程序集清单 | `<安装根>\jkchess_hd_Data\ScriptingAssemblies.json` |
| 本地配置/百科缓存 | `<安装根>\jkchess_hd_Data\Cache\*.json` |
| 自定义资源包 | `<安装根>\x64\package\gamefiles\COSAB2022\Windows\...`（`FBAU` 头 `.cos`/`.def`） |
| 本地缓存数据库 | `<安装根>\x64\package\yxzg\<id>\...\data.mdb` 及同名子目录（LMDB 形态，需只读快照副本解析） |

不要运行或修改游戏目录中的任何文件；分析时只对只读副本或本地复制样本操作。

## 2. 环境门槛与系统前置状态

### 2.1 离线构建

- Windows x64、VS 2022 BuildTools、CMake、Ninja 或 NMake、Python（`pefile`、`lief`、`capstone` 用于离线审计）。
- SDK 静态库是 `/MT`；CMake 现在把 `CMAKE_MSVC_RUNTIME_LIBRARY` 统一固定为 `MultiThreaded`（**Debug 也为 `/MT`**，不再拼 `Debug` 后缀）。已实测 Debug 配置编译并链接 `jcc_drv_host`（链 `DEV_TAO_CLIENT_LIB.lib`）一次通过、无 `LNK2038`；并已在 `build/debug-full` 完成全量 Debug `/MT`（含 `jcc_drv_host`、`jcc_sdk_research` 与全部测试）构建和 20/20 CTest 全过。
- 构建与回放产物留在 `D:\jcc\build`；分析产物放在 `data/dumps/`（已忽略入库）或独立的本地证据目录。
- **生产与 SDK 链接隔离（已落地）**：`jcc_core_read`（窄 `IReadBackend`、宿主文件队列客户端、只读 `mem`/`il2cpp`/`game`）、`jcc_counter`（纯 `pool`/`probability`/`id_catalog`/`picker`/`counter_adapter`）、`jcc_app_lib` 均**不链接 SDK 静态库、不含 `drv_mock`/`drv_sdk`**。旧可写 `drv::Driver` 只留在隔离静态库 `jcc_sdk_research`（无任何生产/测试 EXE 链接它）。正式 `jcc.exe`、`jcc_probe.exe` 链接零 SDK 并默认开启链接 `/MAP`（生成 `build/jcc.map`、`build/jcc_probe.map`）。
- **便捷构建脚本 `tools/dev_build.ps1`**（内部调 `vcvars64.bat` 并配置+构建，适合 Bash/PowerShell 调用、支持隔离构建目录避免多任务锁冲突）：
  ```powershell
  powershell -NoProfile -ExecutionPolicy Bypass -File D:/jcc/tools/dev_build.ps1 -BuildDir D:/jcc/build -Targets "jcc,jcc_probe,jcc_drv_host"
  # 纯离线不链 SDK 构建与测试：
  powershell -NoProfile -ExecutionPolicy Bypass -File D:/jcc/tools/dev_build.ps1 -BuildDir D:/jcc/build/offline -NoSdk -Targets "jcc_selftest,jcc_countertest" -Test
  ```

### 2.2 驱动环境：区分两类后端

- **DEV_TAO_VM（B2 后端）**：SDK 文档明确要求管理员权限、BIOS 开启 VT-x/SVM、关闭 HVCI 内存完整性，并默认启用其 hypervisor/嵌套虚拟化。本机只读注册表快照显示 `HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity\Enabled = 0`（仅是本机当前状态）。
- **常规签名只读驱动（B1 候选基线）**：目标是避免 BYOVD 临时加载链、临时改 `g_CiOptions` 和强制 hypervisor 依赖；若能在 HVCI/常规签名链下工作，则可用同一套单变量实验评估它与 B2 的系统风险和兼容差异。
- B2 兼容加载链包含 `av_dse`/`avgSP_Avar` BYOVD 设备（IOCTL `0x9989C028`/`0x9989C034`）、临时清零 `CI!g_CiOptions` 再恢复的代码及临时驱动服务加载；初次验证必须在独立测试机或可完全恢复的专用系统盘进行，开启完整内核转储并事先备份 BitLocker 恢复密钥与重要数据。VM 内的反虚拟化表现与真机不同，不能作为生产安全证明。
- **启动顺序冲突风险（已证实静态字符串）**：SDK 内含“检测到保护/反作弊驱动正在内核运行……请在启动前先初始化本程序”的拒绝分支；本机 `ACE-BOOT` 是 System-start、游戏不开也已 Running。因此**绝不能用“先开游戏到大厅再加载工具”当默认规避办法**，G1 必须先验证在既有 `ACE-BOOT` 基线下的真实加载结果；若被拒绝，直接判 B2 不适合常规流程，转 B1 常规签名只读驱动或 B3 纯视觉。
- 本机 `%TEMP%` 下已存在多份随机 8 字符名的大型 `.sys` 文件及注册表中指向已不存在服务的孤儿服务键（SCM 1060），实验前必须快照这些既有项作为基线噪声，不把历史残留算到当前实验头上，也不盲目删改注册表。

## 3. 卡密、云服务与版本锁定

1. **卡密处理（源码侧已落地，服务端轮换待用户执行）**：`src/drv/sdk_key.h` 已执行 `git rm --cached` 并从 `src/` 移出（本地备份在 git 忽略的 `build/drv_host/sdk_key.h.untracked.bak`），`.gitignore` 已忽略 `src/drv/sdk_key.h` 与 `driver_key.txt`。仓库新增无密钥模板 `src/drv/sdk_key.h.example`。`drv_host.cpp`/`drv_sdk.cpp` 默认不再内嵌编译期卡密（CMake 选项 `JCC_WITH_INLINE_SDK_KEY` 默认 `OFF`），密钥读取顺序：`JCC_DRIVER_KEY` 环境变量 → `JCC_DRIVER_KEY_FILE` 指定路径或默认 `driver_key.txt`（常驻宿主读取 `build/drv_host/driver_key.txt`）→ 仅 `JCC_WITH_INLINE_SDK_KEY=ON` 时才回退内联宏。本机密钥已写入 `build/drv_host/driver_key.txt` 并用 `icacls` 限权到当前用户。已实测该二进制中不含真实 key 字节，且用 `driver_key.txt` 初始化重连成功（`Deducted=0`）。
   - **仍需用户醒后做的两件事**：(a) 卡密原值仍在初始提交 `5919a5d` 中，本地 `origin/main` 跟踪引用也指向 `5919a5d`，因此必须在**卡密供应商后台轮换卡密**（SDK 客户端没有轮换接口；本代理未擅自做破坏性 git 历史重写/强推）；轮换后把**新卡密**写入 `build/drv_host/driver_key.txt`（或设 `JCC_DRIVER_KEY`）供下次宿主启动使用（已驻留的内核会话在租约 `ExpiresAtUnix=1798134271` 到期前继续原租约运行）。(b) 若要清除远端历史中的旧卡密，先轮换使旧 key 失效，再由你确认后用 `git filter-repo` 清理并协调 `git push --force-with-lease`。
   - 任何文档、日志、dump、审计报告或 crash dump 分享包都不得打印卡密值；`tools/audit_binary.py` 对二进制的卡密检查只输出布尔结果。此外所有生产/测试目标与 `jcc_drv_host.exe`、`jcc_sdk_research.lib` 均已实测不含内联卡密字节。
2. B2 初始化必须联网向厂商授权服务器鉴权并下发驱动，运行中有 watchdog/租约机制（默认 `AutoStopOnExpiry=TRUE`，24 小时到期自动两阶段卸载）。记录 `.lib` SHA-256、SDK 版本、初始化时间、租约到期时间（若 SDK 返回）以及每次断连/卸载错误码。
3. 不要靠连续重复初始化“测试稳定性”；每次重试之间检查残留服务、驱动对象、临时服务和系统事件日志。

## 4. 离线构建与回归基线

```bat
cd /d D:\jcc
build.bat
ctest --test-dir build --output-on-failure
build\jcc_probe.exe --mock --list --modules
# 产物导入表 / /MAP / 字符串 / 卡密泄漏自动门禁（也是 CTest 的 audit_production_binaries 测试）：
python tools/audit_binary.py --build-dir D:/jcc/build --out-dir D:/jcc/build/audit --exe D:/jcc/build/jcc.exe --exe D:/jcc/build/jcc_probe.exe
```
- **新测试清单（共 20 项 CTest）**：`selftest`（49 断言，只读 `mem`）、`countertest`（161 断言，已改两条错误预期）、`counter_model_test`（227 断言，含真实 bundle 集成非 SKIP）、`id_catalog_test`（403 断言，U19/U21/U42）、`static_tables_test`（4605 断言，羁绊/装备/海克斯静态表）、`read_backend_test`（109 断言，模拟宿主文件队列客户端协议）、`il2cpp_test`（185 断言，`Il2CppRuntime` 与声明类 `static_fields`/容器/泛型 FieldInfo）、`game_test`（613 断言，`GameReader` 全合成夹具 + O(1) 静态快链专测 + JSON 往返）、`app_test`（236 断言，`Observe/Advise` 状态机与回放）、5 个 `probe_*` 命令行退出码回归、`audit_production_binaries`（10 项硬检查）、`ruleset_crosscheck`（98/98）、`probability_realdata_crosscheck`（45/45 有理数对拍）及 `jcc_cli_help`/`jcc_self_check`/`jcc_replay_real_fixture`。以上 20 项在主 `build`（RelWithDebInfo）、`build/offline-release`（`JCC_WITH_SDK=OFF`）和 `build/debug-full`（Debug `/MT`）三套构建目录中**均为 20/20 通过**。
- **`jcc_probe` 诊断探针（已重写）**：默认后端为常驻宿主只读文件队列客户端 `HostClientReadBackend`（不链 SDK、不直接加载驱动）；`--mock` 使用内置 `SelfReadBackend` 仅对本进程已提交可读页做 `VirtualQuery` 检查后 `memcpy`（**不导入也不调用 `ReadProcessMemory`/`WriteProcessMemory`**）。退出码语义已修正：`0` 成功；`1` 操作/attach/read 失败或 `--mock --name` 指定进程不存在（绝不忽略 `--name` 退回自身）；`2` 参数非法（含 `--pid`/`--read` 数值非法、`size=0` 或 `>64MB`、以及使用 `--key` 在命令行传密——`--key` 拒绝且不回显其值，请改用 `JCC_DRIVER_KEY` 环境变量或密钥文件）。

补充离线测试要求（进入开发后落地）：

- 故障注入 `Driver` decorator：模拟指定地址读失败、超时、短读、PID/CR3 变化、列表长度突变和并发指针替换。
- 内存布局夹具：canonical/非 canonical 地址、负列表长度、`size > items.max_length`、跨页字符串、字典/哈希集合、空 `Il2CppClass`、IFix 字段偏移变化。
- 领域回放：脱敏 `GameSnapshot` 序列重放概率与建议结果，固定随机种子验证同输入同决策。
- 链接产物审计：`link /MAP` 检查被拉入的 SDK `.obj` 列表，提取 EXE 导入表/字符串/URL/互斥体/窗口类名，确认生产包不含研究/EPT/注入代码路径。

## 5. 分阶段真机操作规程（前序未通过不进入下一步）

### 5.1 被动基线 G0（游戏运行，工具不加载驱动）

在游戏未启动、到大厅、进入对局三个阶段分别采集：

- `Get-CimInstance Win32_SystemDriver` 中 ACE/SGuard/DEV_TAO/未知新驱动状态。
- ACE 关键 SYS/DLL/EXE 哈希与 Authenticode 签名（只读）。
- 系统事件日志：System（BugCheck、Kernel-Power、Service Control Manager）、CodeIntegrity/Operational、Security（只记录相关事件编号与时间）。
- 虚拟化状态：CPUID hypervisor bit、Hyper-V/VBS 状态、RDTSC/QPC 延迟基线。
- 若存在，`%SystemRoot%\Minidump` 和 `C:\Windows\MEMORY.DMP` 的文件名/时间戳快照（只读记录，不把无关转储内容上传）。

### 5.2 驱动准入 G1–G2（不读游戏数据）

- **G1a**：游戏未启动，只初始化驱动并立即两阶段卸载。验证卸载返回状态与系统事件。连续 3 次干净完成才进 G1b。
- **G1b**：驱动保持加载 30–60 分钟，不 attach 任何目标。检查 watchdog 网络连接、租约状态、CPU/内存异常、内核池增长。
- **G2**：游戏在大厅和对局中，工具初始化驱动但不 `CvmMemSetProcess`/attach、不读目标内存，保持 20 分钟，再卸载（注意：若 G1 已因反作弊驻留拒绝加载，跳过 G2 并转 B1 路线，不重试冲击）。

任一阶段出现以下任一项即停止当前 SDK 路线，保存证据并回滚到干净基线：

- 蓝屏、异常重启、Kernel-Power 41、新增 minidump、PatchGuard `0x109`。
- CodeIntegrity 新报错、ACE 驱动异常加载/卸载循环、ACE 弹窗或游戏断连。
- 驱动卸载失败、服务残留无法清除、工具进程卡死无法退出。
- DWM 异常重启/桌面闪烁或图形捕获异常（若后续 G4 涉及绘制）。

### 5.3 最小只读 G3（绑定与定点读取）

使用独立 research/probe 构建，不写内存、不扫描全模块：

1. 绑定 PID 前记录 `StartTime`、可执行路径、模块 `GameAssembly.dll` 基址和 PE `SizeOfImage/TimeDateStamp`。
2. 每次循环校验 PID 创建时间（防 PID 复用）和 CR3/模块基址；进程退出或重启则销毁上下文。
3. 先读已确认来源的小块地址（模块头、已定位全局指针），单轮读取字节数和调用次数写入本地诊断摘要；禁止默认运行 `Mem::scan` 扫 282MB 模块（64KB 步长会产生约 4,300 次块读取调用）。
4. 读取失败立即指数退避；连续失败上限（建议 3–5 次）后回到 `Validating` 或完全停止，不自动切换物理读写或加大块尺寸硬冲。

### 5.4 数据闭环验收

- 静态配置表：来源 URL/本地文件路径、SHA-256、拉取时间、适用 `season/setId/mode/version` 记录齐全；图鉴 ID 到运行时 ID 映射在真机上抽查至少 20 个单位（覆盖不同费用与形态）。
- 运行时单槽：一个商店槽英雄/形态 ID 与画面一致，连续 3 次刷新一致，且退出商店/切场景后状态标为失效而不是保留旧值。
- 全量只读：商店 5 槽、锁定/售出状态、金币、等级/经验、人口、备战席与棋盘单位、装备、羁绊、当前阶段在完整对局中抽检一致；场景切换/投降/结算/重开无陈旧计数。
- `Observe -> Advise`：人按建议操作，系统观察内存后置结果并记录命中/误建议原因，此阶段不发任何游戏输入。

### 5.5 Overlay 与输入分别单开（L3）

- **G4 Overlay**：只开绘制，关闭自动输入。**SDK `CvmDrawInit` 传 `Flags=0` 时默认也会开启 anti-capture 防截屏**，实验/诊断必须显式传 `CVM_DRAW_FLAG_NO_ANTI_CAPTURE (0x40)`，并建议一并加 `CVM_DRAW_FLAG_NO_EPT_CLOAK (0x10)` 和 `CVM_DRAW_FLAG_NO_STOMP (0x20)` 减少额外隐写与载体替换（这些 flag 不会消除 DWM COM/vtable 接管本身）。检查桌面/DWM 稳定性、分辨率/DPI/无边框切换、鼠标穿透、用户真实截图与直播捕获影响；退出后确认 DWM hook/vtable/EPT 已恢复（SDK `CvmDrawShutdown` 返回值必须记录）。
- **G5 单次动作**：离线 UI 夹具先过坐标/轨迹/中断测试；先在训练/自定义模式放行“一个明确槽位、一次确认点击、买后验证”，核对 `offerToken`、金币和商店状态。同时验证自输入不会被自身输入监听误判成“用户接管”而急停；保证鼠标 Up 在超时/异常时被释放。任何连点、位置偏差、失焦/弹窗/切分辨率立即清队列并进入只读。
- **G6 长时只读**：完整记牌器 + 建议层连续运行多局，记录读取量、延迟、漏帧、崩溃、ACE 服务状态和游戏事件；仍不因此推断“机制上永不检测”。

## 6. 研究产物与证据包结构

```text
data/dumps/
  raw/<build>/<YYYYMMDD-HHMMSS>/      # 原始只读 dump 副本与 sha256 manifest
  derived/<build>/                    # dump.cs、script.json、解析中间结果
  baseline/<build>/                   # 经真机闭环验收的布局、哈希、映射与规则集
  experiments/<expId>/
    manifest.json                     # 实验组、二进制哈希、SDK 哈希、驱动基址/模块基址、起止时间、变量差异
    pre-system.json / post-system.json# 驱动/服务/回调/虚拟化/相关事件日志摘要
    io-budget.jsonl                   # 每轮读取次数、字节数、耗时、失败码
    notes.md                          # 假设、观察、推断、未解决项
```

`manifest.json` 至少记录：`processImageSha256`、`gameAssemblySha256`、`unityPlayerSha256`、`metadataSha256`（若有）、`toolBinarySha256`、`sdkLibSha256`、采集方法、操作者备注。原始文件只读，解析只写 `derived`。

## 7. 游戏更新、热更与规则变化

1. 检测到 `GameAssembly.dll` 哈希、模块大小、PE 时间戳、运行时类布局指纹、`boot.config build-guid` 或赛季/模式规则版本不符：立即把自动化降为只读/停用。
2. 本地缓存 `*.json` 的 `t`（缓存时间）与 JSON 内 `version/time` 分开记录；缓存时间新不代表客户端战斗数值包未单独热更。
3. 重新走“静态配置 diff → 元数据/类图 dump → 单槽三次刷新 → 全量只读 → 建议层抽检”，自动化各子模块分别重新验收。

## 7.1 离线解密工具与 Il2CppDumper 操作注意

- 标准离线提取命令（约 4 秒）：

  ```powershell
  python tools/decrypt_metadata.py --game-assembly $ga --out data/dumps/derived/<build>/global-metadata.dat --manifest data/dumps/derived/<build>/metadata_manifest.json
  ```

  脚本会自动在 `build/tools/` 编译 `tools/xxtea_decrypt.cpp` 加速外层 XXTEA（需要 VS 2022 BuildTools）；没有编译器时会回退到慢速纯 Python XXTEA（大文件需数分钟，可用 `--python-xxtea` 显式指定参考实现）。默认强校验已知 `GameAssembly.dll` 与输出元数据 SHA-256；新客户端构建只在研究时显式加 `--force-build` 并检查输出 manifest 的不变量与 Il2CppDumper 结果。
- Il2CppDumper v6.7.46 在输出完 `dump.cs`/`script.json`/`il2cpp.h`/`DummyDll` 后调用 `Console.ReadKey()`。在无控制台或 stdin 重定向的自动化脚本中，最后一步会抛 `InvalidOperationException: Cannot read keys...` 并以退出码 1 结束——此时检查日志是否已到 `Generate dummy dll...` 以及所有输出文件是否存在且非空；需要干净退出码 0 时在交互控制台/PTY 下运行。

## 8. 急停、异常退出与崩溃后恢复

- 急停动作与驱动读取解耦：热键监听在独立高优先级控制路径，按下即设置原子停用标志、清动作队列、取消未完成拖拽（先补释放按键/鼠标键，避免卡在按下状态）、隐藏 overlay。不要依赖一轮游戏内存读取成功才急停。
- 工具异常终止后重启：先检查系统驱动/服务列表、工具进程是否残留、DWM 是否恢复、是否存在键鼠按下状态。发现驱动仍加载时，使用同 SDK 版本的显式清理/卸载路径处理，并记录返回码；不要盲目重新叠加加载一个新实例。
- 若发生系统蓝屏/自动重启：保留 minidump/事件日志副本到工作区证据目录，标记当前 SDK/驱动后端为暂停候选；未经定位根因不做同参数复跑。


## 9. 常驻驱动宿主（`jcc_drv_host`）实测用法

为避免普通工具退出时析构自动卸载驱动，本次新增了常驻宿主 `tools/drv_host.cpp`（CMake target `jcc_drv_host`）：

- 推荐启动方式：`python tools/start_driver_host.py`（幂等：已有响应宿主则直接复用，不重复拉起；否则用 `CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP` 脱离父控制台启动，防止 shell 退出时控制台关闭事件杀掉空闲宿主）。
- 若宿主曾经退出但内核驱动仍在 Running：重跑该脚本会通过 SDK“秒连”机制接回已有驱动，实测**不重复扣点（`Deducted=0`）且不重置租约到期时间**。
- `serve` 模式在宿主进程内调用一次 `CvmSdkInitializeAndWipeKey` 加载/接回云下发驱动，保留 SDK watchdog/租约，并轮询本地目录 `build/drv_host/inbox/*.cmd` 串行执行命令。
- `send "<整条命令>" <超时秒数>` 作为客户端投递命令并打印结果。整条命令务必用引号包成一个参数（例如 `send "procs jkchess" 20`）。
- 退出码：`0` 响应以 `OK` 开头，`1` 响应以 `ERR` 开头，`3` 客户端等待超时（宿主可能仍在后台继续执行该命令，先看 `build/drv_host/work/*.progress` 和 `stdout.log`，不要急着重复投递大命令）。
- **权限与 UAC 清单（重要）**：`jcc_drv_host.exe` 内嵌 `requireAdministrator` + `PerMonitorV2` 清单，因此 **`serve`、`send` 与 `python tools/start_driver_host.py` 都必须在管理员终端运行**。正式 `jcc.exe` 与 `jcc_probe.exe` 内嵌 `asInvoker` + `PerMonitorV2`：**普通非管理员终端直接运行即可**，它们通过文件队列使用已提权宿主，不链 SDK、不弹 UAC。已用 Medium IL + `Administrators` deny-only 令牌实测：普通权限下 `OpenEventW`/`SetEvent` 唤醒、inbox/work 写删全部正常，延迟与管理员完全一致（见 `docs/09-build-audit.md` 第 5 节）。
- 常用命令：`status`（返回含 `rscatterHex=1` 能力标记）、`procs jkchess`、`attach [pid]`、`pinfo <pid>`、`rscatter` / `rscatter_hex`、`read <va> <size> <outFile>`、`scatter <pairsFile> <outBin> <okFile>`、`snapshot`（派生 CSV 仅历史研究参考）、`disconnect`、`exit_keep_driver`、`shutdown_driver`（两阶段卸载并清理）。`send` 模式入队后会主动 `SetEvent` 唤醒宿主，读到 `.rsp` 后先关句柄再自动删除本次 `.rsp`/`.progress`（实测 `work` 目录 0 残留）。
- **只读批读协议（2026-12-24 05:19 最终宿主版，均已真机验证）**：
  - `pinfo <pid>`：同 PID 已绑定时跳过重复 `CvmMemSetProcess`，每次仍用 `CvmProcGetInfo` 取实时 `cr3/peb`；模块基址（`mainBase/mainSize/gaBase/gaSize`）按 `(PID, CR3)` 缓存（CR3 变化自动重枚举，`mainBase` 优先 PEB+0x10；非 GA 目标 `gaBase=0x0` 不残留旧 GA）。返回单行 `OK pinfo pid=... cr3=0x... peb=0x... mainBase=0x... mainSize=0x... gaBase=0x... gaSize=0x...`。
  - `rscatter <pid> <expectedCr3Hex> <pairsFile> <outBin> <okFile>`：**按 PID 定向的只读批量读**，在宿主单线程队列内原子执行（其它客户端中途 `attach` 其它进程不会串目标）。每行 `<va> <size>`，`1<=size<=65536`、条数 `<=200000`、总字节 `<=64MB`；读前实时 CR3 比对、读后 CR3 复查，任一不过返回 `ERR` 且不写输出文件。`outBin` 为**固定步长布局**（失败项槽位填 `size` 个 0），`okFile` 每项 1 字节 `1/0`，解析后即删 `pairsFile`。`outBin`/`okFile` 均原子提交，再写 `.rsp` 作为最后提交点。宿主硬件 scatter（`CvmMemReadVirtualScatter`）现在通过主模块 PE 头前 256 字节自检后对**任意目标进程**启用（不再局限于 `GameAssembly.dll`），非硬件 scatter 时才走 `readExact` 兜底。
  - `rscatter_hex <pid> <expectedCr3Hex> <va1> <sz1> [<va2> <sz2> ...]`（内联小批量快路径）：把配对直接写在 `.cmd` 参数里（不创建 `.pairs` 文件），响应写入单个原子 `.rsp`：首行 `OK rscatter_hex pid=... cr3=... n=... ok=... bytes=...`，第二行 `n` 个 `'0'/'1'` 字符表示各项 `ok`，其后为与 `rscatter` 相同**固定步长** blob 的小写 hex（失败项槽位同样占位，客户端严格按 `pos += size` 步进且仅当该项 `'1'` 时拷贝）。同样做读前/读后 CR3 校验。客户端仅当 `status` 声明 `rscatterHex=1` 且所有 wire 项 `<=8192B` 时使用（按 `<=1024` 项、`<=32KB` 原始字节分批）；大项走文件版 `rscatter`。
- **C++ 客户端直连方式与延迟**：`HostClientReadBackend` 在自身进程内写 `.tmp` → 原子 rename `.cmd` 并 `SetEvent` 唤醒宿主，**不 fork `send` 子进程**；`close()` 只关本地句柄和状态，绝不向宿主发送 `disconnect`/`exit_keep_driver`/`shutdown_driver`/`init`。等待 `.rsp` 用 `GetFileAttributesExW` 预检 + 无 sleep 即时复读核对 + 前 15ms `SwitchToThread()` 快旋 + 高分辨率可等待定时器（`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`）1ms 兜底（不依赖 Windows 默认 15.625ms `Sleep` 粒度，不引 `winmm.dll`）。实测单次 `readScatter` 平均 **2.25ms**、`processIdentity` 平均 **1.34ms**（普通权限 Medium IL 下 2.27ms / 1.37ms）；详见 `docs/09-build-audit.md`。
- **唤醒与驻留可观测性**：`serve` 循环监听手动重置命名事件 `Local\JccDrvHostInboxEvent`（`WaitForSingleObject(50)` → `ResetEvent` → 扫 inbox，客户端投递后 `SetEvent` 即时唤醒；无句柄退化为 `Sleep(20)`）；每约 1 秒写 `build/drv_host/heartbeat.txt`（`tick/nowMs/lastCmd`）区分“空闲活着”与“卡死/退出”；`SetUnhandledExceptionFilter` 在异常退出前把异常码/地址写 `build/drv_host/crash_report.txt`；非 `snapshot` 命令不创建 `.progress` 文件（`.progress` 仅 `snapshot` 流式输出使用）。
- **宿主热切换规程（已在本次会话实测 4 次，均 ~8–10s 完成且 `Deducted=0`、租约不变）**：不要在宿主运行中强行覆盖链接 `build/jcc_drv_host.exe`（文件锁冲突）。按顺序：确认 `inbox` 无 `.cmd` → 管理员终端 `D:\jcc\build\jcc_drv_host.exe send "exit_keep_driver" 20` → 重编译 `jcc_drv_host`（`dev_build.ps1 -BuildDir D:/jcc/build -Targets jcc_drv_host`）→ 管理员终端 `python D:\jcc\tools\start_driver_host.py` 拉起秒连 → 查 `status` 确认 `Deducted`/`ExpiresAtUnix` 未变。**若构建失败要立即修复重编并拉起宿主，不可让宿主长时间停机。**
- 清理临时命令请避免在工具调用里直接写 PowerShell `Remove-Item`（会被本机策略拦截）；宿主临时命令文件现已自动清理，stdout/stderr 日志保留在 `build/drv_host/stdout-*.log`/`stderr-*.log`。
- 完整实时状态、当前宿主 PID 与醒后操作命令见根目录 `NEXT_SESSION.md` 顶部、`docs/09-build-audit.md` 和 `docs/07-research-log.md` 最新日志。
