# 反检测与 ACE 静态证据汇总（基于子任务 B 工作产物与主线程核验整理）

> 说明：子任务 B 在生成最终长文报告前卡在模型接口等待，已按既有分析产物收敛结束。本文汇总其已落盘的可复核结构化证据和主线程复核结果；所有内容均为静态/本机被动观察，不代表对应功能在对局中已实际执行。

## 1. 本机基线与系统状态（只读快照，时间 2026-12-24 00:00:50）

- OS：Windows 10 专业版 `10.0.19045`；`HyperVisorPresent=false`；`bcdedit` 显示 `testsigning=No`、`hypervisorlaunchtype=Off`、`vsmlaunchtype=Off`。
- VBS/HVCI：`VirtualizationBasedSecurityStatus=0`、`SecurityServicesRunning={0}`，注册表 `HKLM\...\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity\Enabled=0`。
- Secure Boot：`UEFISecureBootEnabled=0`（`secureboot_confirmed=false`）；易受攻击驱动阻止列表 `VulnerableDriverBlocklistEnable=0`。
- **ACE-BOOT 在开机后（游戏未启动）就是 `Running` / `Start=System` / `Group=System Reserved`**；`ACE-BASE`、`ACE-GAME`、`ACE-ADVT`、`ACE-SSC-DRV64` 当前 Stopped/Manual；用户态服务 `AntiCheatExpert Protection` 和 `AntiCheatExpert Service` Stopped/Manual，但 `ACE-Tray.exe` 进程在运行（PID 18140）。
- 磁盘 `C:\ProgramData\Microsoft\Windows Defender\...` 或 CI policy 目录快照中 `driversipolicy.p7b` 与 `VbsSiPolicy.p7b` 文件存在（记录 SHA-256），但当前阻止列表开关关闭。

## 2. 本机已存在的临时驱动与孤儿服务键痕迹（高优先级证据）

`orphan_service_registry_keys.json` / `local_config_snapshot.json` 显示本机注册表 `HKLM\SYSTEM\CurrentControlSet\Services` 下已有多条指向 `%TEMP%\<随机名>.sys` 的残留服务键，但 SCM 查询报 `OpenService FAILED 1060`（服务不存在），包括 `fihKjAie`、`hgrLnzNE`、`jIgcMabA`、`jqOwAIZF`、`MfCZBqUn`、`n9nb`、`QcMlLoKj`、`RomRUpip`、`wBTFpFPh` 等。

同时 `%TEMP%` 中存在多个大小均为 **22,532,336 B**、8 位随机命名的 `.sys` 文件（时间 2026-12-16），以及 `v7sign_*.sys`（97,792–108,224 B）。这与 SDK 兼容加载使用临时随机服务名、释放大型驱动到 `%TEMP%` 并清理不彻底的特征高度吻合（未逐个验签名前不把归属写成 100% 确定，但说明这台机器上已经存在此类加载痕迹，且部分文件至今未清理）。

含义：
1. “驱动落地即粉碎/零残留”在本机现状面前不成立——既有残留 `.sys` 文件，又有指向已删除服务的孤儿注册表键（SCM 状态与注册表不一致本身就是驱动加载异常审计指标）。
2. 做加载前后注册表差异审计时，必须先把这批既有残留记录为**基线噪声**，不能把它们误算成本次实验新产生的，也不能指望工具退出清理掉它们。

## 3. ACE 用户态 DLL 检测方案配置字符串（存在性证据）

`ACE-Base64.dll` 中静态存在 19 个方案路径/类别字符串，归类如下：

| 方案类别 | 子项 / 路径字符串 |
| --- | --- |
| `AntiSimulateInput` | `Keyboard`、`Mouse`、`Settings`，以及 `/EnableInputSourceCheck`、`InputSourceCheck` 类配置键引用、`GetCurrentInputMessageSource` 名称、`/PunishInputHookIntegrity` |
| `HandleProtect` | `Enable`、`Settings` |
| `AntiDbg` | `KernelDbg`、`UserDbg`，以及 `/EnableDetectServiceCallbackStack` 类配置引用 |
| `AntiVM` | `VMware` 子方案及 `threshold_score`、`punish` 设置路径 |
| `AntiDump` | `Settings`，以及 `enable_monitor_game_exe` |
| `AntiInject` | `Settings`，以及代码段保护、对象完整性检查相关配置键名（`enable_code_section_protect`、`enable_ob_integrity_check`） |

另有 SGuard `ACE-ATS64.dll` 中的 `.?AVCMemPunishWorker@@` 类名与 `ACE-Tips64.dll` 中的 `punish_duration/punish_reason/punish_type` 字符串。说明 ACE 框架内建有**模拟输入/输入来源检测、输入钩子完整性惩罚、句柄保护、内核/用户调试器检测、虚拟机评分与惩罚、内存转储防护、注入防护与惩罚计时**等方案配置。是否存在配置键只证明框架支持该方案，**不证明当前赛季当前对局一定开启**。

## 4. 驱动导入与指令/节区观察（静态存在性证据）

对 ACE 驱动 PE 的 IAT 与代码节线性扫描结果（驱动含 `.tvm0` 保护节，大量线性扫到的 `int3` 或指令字节未必都是可达代码，下列计数仅作存在性与候选定位，不当作执行频率）：

- `ACE-BOOT.sys`（SHA-256 `D844D17C...B63B`）：`PsLookupProcessByProcessId` 直接调用 3 处、`KeStackAttachProcess` 2 处、`CmRegisterCallbackEx` 1 处（RVA `0x1a2bc`）、`MmGetSystemRoutineAddress` 9 处。
- `ACE-BASE.sys`：`KeStackAttachProcess` 17 处、`PsLookupProcessByProcessId` 6 处、`PsSetCreateProcessNotifyRoutineEx` 2 处、`MmMapIoSpace` 3 处、`MmGetSystemRoutineAddress` 22 处；静态节含 `.tvm0`。
- `ACE-ADVT.sys`：`PsLookupProcessByProcessId` 9 处、`KeStackAttachProcess` 8 处、`MmMapIoSpace` 2 处；`ACE-CORE` 系列同样含 `PsLookupProcessByProcessId`、`KeStackAttachProcess`、`MmMapIoSpace` 调用点。
- `ACE-SSC-DRV64.sys`：`MmMapIoSpace` 8 处、`PsLookupProcessByProcessId` 1 处。
- `ACE-GAME.sys`（系统目录 SHA-256 `667000AB...07`）特别值得重视：
  - 静态字节中出现大量 `rdtsc`（353 次线性命中）、`rdmsr`（63）、`cpuid`（90）、以及 `vmread`（103）、`vmwrite`（139）、`vmxon`（3）、`vmxoff`（5）、`vmlaunch`（1）、`vmresume`（1）、`invept`（1）、`invvpid`（1）等虚拟化相关指令字节。
  - 可打印字符串命中 **`[AntiVMM] CheckVmxOnException __vmx_on exception`**。
  - 这证明 ACE-GAME 镜像包含 VMX/anti-VMM 相关代码与字符串资产（是否在对局启动后激活、如何与第三方 hypervisor 共存必须真机受控验证）。DEV_TAO_VM 默认强制开启嵌套虚拟化/自带 hypervisor，与 ACE 的 VMX 相关模块属于**直接同层机制风险**，绝不能用“不设置 EPT 断点就没有 hypervisor 特征”来评估。
