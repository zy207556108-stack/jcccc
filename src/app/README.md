# app 模块（已实现：Observe / Advise 状态机与只读 CLI）

主程序状态机：`Detached -> DriverValidated -> Validating -> ReadOnly -> Advising`（另有 `Paused` / `Stopping`）。

- **正式产品只读**：本构建没有输入后端、不写游戏内存、不调用远程函数。`RuntimeController::isActionAllowed()` **恒为 `false`**；`AssistArmed` / `AutoArmed` 仅为枚举完整性保留，状态机永不进入。最高日常模式为 `Advising`（纯文字建议，标注“不自动操作”）。
- **急停与恢复**：`panic()` 只置独立原子标志并可选触发 Win32 事件句柄，不等待游戏读取互斥锁，立即令 `panicActive()=true`、`isActionAllowed()=false`。暂停期间不执行 `poll()`；`resumeFromPause()` 必须重新经过 `Validating` 落回 `ReadOnly`/`Advising`，绝不直接回到 Armed。
- **锁外 IO 与租约监控**：`poll`/`bind`/`leaseStatus` 均在状态锁外执行；监控驱动连接与租约剩余秒数（低于 `leaseWarnSeconds` 告警，低于 `leaseStopSeconds` 或断连进入 `Paused`）。连续失败按指数退避（上限 5000ms）。
- **回放确定性**：`replayAdvice` 使用快照自带 `capturedAtMs` 作为 `nowMonoMs` 基准，保证同一离线快照序列多次回放结果逐字节一致。

## 文件组成

- `runtime_controller.h` / `runtime_controller.cpp`：`RuntimeController` 状态机、`makePickContext`（`GameSnapshot -> pick::PickContext`）与 `replayAdvice`。
- `cli_main.cpp`：正式可执行程序 `jcc.exe`（`asInvoker` + `PerMonitorV2` 清单，只链 `KERNEL32.dll`）。通过 `HostClientReadBackend` 经已提权常驻宿主的文件队列做只读访问，自身不加载驱动 SDK、不需要管理员权限。
- `client.manifest`：`jcc.exe` / `jcc_probe.exe` 共用清单（`asInvoker` + PerMonitorV2 DPI 感知）。

## `jcc` 命令行用法

运行 `jcc --help` 可查看内置完整说明。所有模式互斥（每次只能指定 `--self-check` / `--once` / `--watch` / `--replay` / `--observe-buy` 之一）。

### 1. 离线自检与回放（不需要宿主、不需要游戏运行）

```bat
D:\jcc\build\jcc.exe --self-check
D:\jcc\build\jcc.exe --replay D:\jcc\data\replays\S20-19.19.3\prep_window_a_b.json
D:\jcc\build\jcc.exe --replay D:\jcc\data\replays\S20-19.19.3\prep_window_a_b.json --wishlist 12557 --json D:\jcc\build\replay_out.json
```

- `--self-check`：校验规则集 bundle（`pool=30/25/18/10/9`、L1–L10 权重、`Pool`/`Picker` 基本行为）。
- `--replay FILE`：支持 JSON 数组、单个快照对象、`{"snapshots":[...]}` 或 JSONL；完全离线运行 `Pool`/`Picker` 建议并执行两次回放做 `deterministic` 自检。未指定 `--wishlist` 时自动取首张有效快照首个 `poolKey>0` 槽位作演示。

### 2. 真机只读快照与金币屏幕目测闭环（用户进入对局后）

```bat
:: 先看完整报告（解密金币、镜像、UI Il2CppString、5 槽与 UI 文本、镜像玩家隔离、池 m_iCount 等）
D:\jcc\build\jcc.exe --once --json D:\jcc\build\once_live.json

:: 用户目测屏幕金币后做硬闭环（逻辑==N、镜像==N、余数==0，UI 金币可用时也要求==N）
D:\jcc\build\jcc.exe --once --expect-gold 69

:: 循环观察（默认 200ms 间隔；不带 --count/--duration-sec 时默认最多 20 轮防挂死）
D:\jcc\build\jcc.exe --watch --interval-ms 200 --count 30
```

可选参数：`--pid PID` 或 `--name IMAGE`（默认 `jkchess_hd.exe`）、`--ruleset-dir DIR`、`--wishlist k1,k2`（`poolKey` 优先级）、`--gold-floor N`、`--target-star S`。

### 3. 手动买 1 张牌的只读联动核验

```bat
:: 在备战环节（turnState=3）运行，按提示手动只买 1 张商店牌（不刷新、不买经验）
D:\jcc\build\jcc.exe --observe-buy --timeout-sec 180
```

工具全程只读，自动核对：同 `sceneEpoch`、池节点 `m_iCount` 扣减、金币扣减且与 `m_iFakeMoney` 镜像一致、商店 offer 变化（UI 金币可用时同步一致），并把 `before.json` / `after.json` / `summary.json` / `sha256_manifest.json` 写入 `--out-dir`（默认 `data/dumps/live/buy-observe-<YYYYMMDD-HHMMSS>`，自动建目录）。可选 `--expect-gold N` 先复核基线金币。

## 退出码约定

| 退出码 | 含义 |
| --- | --- |
| `0` | 成功闭环 / 正常完成（`--help`、`--self-check`、`--replay` 确定性通过、`--once` 校验通过、`--observe-buy` 闭环 `ok`） |
| `1` | 校验失败 / 快照无效或未进对局 / fail-closed 跨代际 / 证据写入失败（含 `--observe-buy` 基线或 `sceneEpoch` 失败） |
| `2` | 参数错误、宿主后端 `open` 失败、目标进程未找到（`--replay` 文件解析失败或 0 个快照也返回 `2`） |
| `3` | `--observe-buy` 观察超时（预算内未捕获干净单次买牌，工具不做自动重试或点击） |

## 权限模型：普通终端直接运行 `jcc`

- `jcc.exe` / `jcc_probe.exe` 内嵌 `asInvoker` 清单：用户**无需管理员终端**运行，自身不加载驱动 SDK、不打开目标进程句柄（连进程枚举都走宿主命令），只经 `HostClientReadBackend` 读写宿主工作目录下的命令/结果文件。
- 已提权常驻宿主 `jcc_drv_host.exe` 内嵌 `requireAdministrator` 清单：`serve`/`send`/`python tools/start_driver_host.py` 都必须在**管理员终端**执行（当前常驻宿主已启动并驻留）。
- 中等完整性级别（Medium IL，`Administrators` 组 deny-only 的模拟 UAC 非提升令牌）实测：`inbox`/`work` 写删正常，`Local\JccDrvHostInboxEvent` 可 `OpenEventW` 并 `SetEvent` 即时唤醒宿主（`canSignalHostWakeEvent=true`），`HostClientReadBackend` 往返延迟与管理员下一致（`readScatter` 约 2.3ms、`processIdentity` 约 1.4ms），`jcc_probe` 经宿主读取精确成功。详见 `docs/audits/medium-il-client-check-20261224.json` 与 `docs/09-build-audit.md`。

## 测试

`tests/app_test.cpp`（236 断言）覆盖状态迁移、锁外 panic、暂停不 poll、恢复必经 `Validating`、租约告警/暂停、失败退避、`isActionAllowed` 恒 false、回放确定性与 JSON 边界；`jcc_cli_help`、`jcc_self_check`、`jcc_replay_real_fixture` 三个 CTest 用真实二进制做离线端到端验证。包含上述测试在内的全部 **20 项 CTest** 在主 `build`（RelWithDebInfo）、`build/offline-release`（`JCC_WITH_SDK=OFF`）与 `build/debug-full`（Debug `/MT`）三套构建中均 20/20 全过。
