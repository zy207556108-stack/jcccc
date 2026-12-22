# jcc

金铲铲 PC 辅助：记牌器（只读）+ 自动拿牌。代码分三层，上层只依赖驱动抽象接口。

## 目录

| 路径 | 内容 |
| --- | --- |
| `src/drv/drv_api.h` | 驱动契约 `jcc::drv::Driver`。上层唯一接触的接口 |
| `src/drv/drv_sdk.cpp` | DEV_TAO_VM SDK 后端（`JCC_WITH_SDK` 时链接真库） |
| `src/drv/sdk_key.h` | 卡密来源：编译期混淆的示例 key，可用环境变量 `JCC_DRIVER_KEY` 覆盖 |
| `src/drv/drv_mock.cpp` | 读本进程内存的假驱动，用于离线测试 |
| `src/mem/` | 类型化读写、指针链、IL2CPP 字符串/数组/List、AOB 扫描 |
| `src/counter/` | 卡池计数、搜卡概率（纯逻辑） |
| `src/auto/` | 买牌决策（纯逻辑） |
| `tools/probe.cpp` | 阶段 0 探针：开驱动、枚举进程、attach、模块与内存读取 |
| `third_party/sdk/dev_tao_vm_2.4.5/` | 解压的 SDK（include / lib / example） |
| `data/table.sample.txt` | 英雄表与等级概率的样例格式，数值是占位 |

## 构建与测试

```
build.bat
build\jcc_selftest.exe
build\jcc_countertest.exe data\table.sample.txt
build\jcc_probe.exe --mock --list --modules
build\jcc_probe.exe --list
build\jcc_probe.exe --name GoldenSpatula.exe --modules
```

需要 VS 2022 BuildTools（MSVC 14.44）和 Windows SDK，已在 `10.0.22621.0` / `10.0.26100.0` 上验证。
SDK 静态库是 `/MT`，工程里 `CMAKE_MSVC_RUNTIME_LIBRARY` 已统一为 `/MT`。

## 驱动后端（DEV_TAO_VM SDK 2.4.5）

`drv_sdk.cpp` 已经接好，接口映射：

| `Driver` 方法 | SDK 调用 |
| --- | --- |
| `open` | `CvmSdkInitializeAndWipeKey`（`CVM_OBF_A` 解密 key → 栈缓冲 → 初始化后擦除） |
| `close` | `CvmSdkUnloadAndCleanup`（两阶段卸载 + 清理服务/临时文件） |
| `listProcesses` / `findProcess` | `CvmProcEnumerate` |
| `attach` | `CvmMemSetProcess` |
| `moduleBase` | `CvmModuleEnumerate`（PEB → InMemoryOrderModuleList） |
| `read` / `write` | `CvmMemReadVirtual` / `CvmMemWriteVirtual`（按 8MB 切片） |
| `processDirectoryTable` | `CvmProcGetInfo` → `Cr3` |
| `readPhysical` / `writePhysical` | `CvmMemReadPhysical` / `CvmMemWritePhysical` |

规避检测相关的默认设置：
- 卡密不落盘：`CVM_OBF_A` 编译期 XOR 混淆，明文不在 exe 里；`CvmSdkInitializeAndWipeKey` 返回前 `SecureZeroMemory` 抹除栈缓冲；环境变量 `JCC_DRIVER_KEY` 可覆盖（便于换 key）。
- 不摘链：`CVM_SDK_CONFIG.Reserved = 0`，SDK 默认只清 `PiDDBCacheTable` / `CiHashBucket` / `MmUnloadedDrivers` / `WdFilter` 痕迹，不动 `PsLoadedModuleList`，避免 PatchGuard `0x109`。
- 全部内存操作走驱动注册表通道，不 `OpenProcess`、不 `ReadProcessMemory`、不枚举目标窗口。
- 场景要求：管理员权限、BIOS 开虚拟化、关闭 HVCI（当前这台机器已满足）。
- 需要 overlay 时用 SDK 的 `CvmDrawInit` / `CvmDrawBeginFrame` / `CvmDrawTextW` 等无窗口 DWM 合成绘制（`cvm_draw.h`），配合 `CvmDrawSetAntiCapture`；输入用 `CvmInputMouseClick` 走内核 `mouclass` 跳板。

## 接入游戏数据

`Il2CppDumper` 跑 `GameAssembly.dll` + `global-metadata.dat` 得到 `dump.cs`，从中取：

- 商店：5 个槽位的英雄 ID / 是否已售
- 己方棋盘与备战席：单位列表（英雄 ID、星级）
- 玩家等级与金币
- 对手棋盘（侦查后才有的数据）

把这些填进 `counter::Snapshot`，调用 `Pool::recount`，计数与概率即更新。

## 数据表

`champ <id> <cost> <pool> <name>` 和 `odds <level> <t1> <t2> <t3> <t4> <t5>`，`#` 起注释。
当前赛季的真实数值要另行填入。
