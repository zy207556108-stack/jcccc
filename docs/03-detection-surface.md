# 03 检测面、反检测规避与验证矩阵（重评修订版）

> 本文最重要的结论：**原方案把“外部驱动只读 + 不摘链 + DWM overlay + 内核输入”当成天然低检测组合，这个前提不成立。**
>
> 离线静态与反汇编证据表明：DEV_TAO_VM SDK 的默认初始化链包含 BYOVD 兼容加载与临时清零 `CI!g_CiOptions` 的路径、云下发未固定哈希的驱动、watchdog 与 24 小时租约、强制嵌套虚拟化、基于 Atom/EPT 传输的命令通道；DWM 绘制默认接管 `dwm.exe`/DXGI COM 虚表并默认开启防截屏；输入通道在 `mouclass/kbdclass` 注入且没有 `LLMHF_INJECTED` 标志，容易被自己的“用户接管”逻辑误判。同时现有 `build/jcc_probe.exe` 已经导出了 `ReadProcessMemory` 和 `WriteProcessMemory` 并内嵌 `avgSP_Avar`、`g_CiOptions` 字符串。
>
> 反检测的有效方向不是叠加更多内核隐匿开关，而是**缩小系统信任面、优先低风险常规驱动只读、默认不自动输入（建议层优先）、严格限额与可证明的故障清理**。没有任何设计能被证明“对 ACE 永不检测”。

## 1. 证据分级与常见逻辑谬误

- **已观察事实**：本机文件哈希/签名/节区、PE 导入表、注册表/SCM 状态、反汇编指令、字符串或实测运行结果直接支持。
- **候选机制**：在二进制或配置里看到某个方案名称、API 或 IOCTL 字符串，只能证明代码/配置框架存在；具体对局中是否启用、阈值多少，属于待动态对照验证。
- **已验证设计约束**：项目代码结构或构建产物已经通过测试/CI 强制保证（例如 `game` 模块编译单元只链接 `IReadBackend` 且链接 map 中无写接口）。不能用“代码注释说不调用”代替产物验证。

三条严禁混淆的口径：
1. “目标游戏进程没被写入内存” ≠ “机器内核没被修改”。
2. “SDK 文档说 Zero-VAD / 无痕 / 不落地” ≠ “没有跨进程对象、hook、临时文件、服务键或内存结构痕迹”。
3. “跑了很久没弹窗” ≠ “没有上报或延迟封禁”。腾讯系反作弊存在本地检测、服务器统计与延迟批次处理的可能性，验证矩阵只能记录观察窗口内的结果，不能证明负命题。

## 2. 本机真实基线与 ACE 组件证据

### 2.1 时间点系统状态（2026-12-24 只读采集，游戏未运行）

| 项 | 当前观测 | 对抗检测的含义 |
| --- | --- | --- |
| OS | Windows 10 Pro 19045 (`10.0.19045`) | 内核偏移与 PatchGuard 行为随具体 build 变化，SDK 云同步 PDB 偏移又引入额外变量 |
| `ACE-BOOT.sys` | **Running，Start=System，Group=`System Reserved`**，FileVersion `1.0.2610.17308`，WHCP 签名有效，SHA-256 `D844D17C876684401CEAF0E6D68FCE2A4FB38B4090FBBFDE12FFAF91E18CB63B` | **游戏没开 ACE 内核驱动就已驻留**，驱动加载前机器就不是无反作弊内核环境 |
| 其他 ACE 内核驱动 | `ACE-BASE`、`ACE-GAME`、`ACE-ADVT`、`ACE-SSC-DRV64` Stopped/Manual（这些在进对局后状态需重采） | “游戏到大厅/进对局”会改变加载的驱动与保护强度，不能用大厅结果代替对局内结论 |
| 用户态服务与进程 | `AntiCheatExpert Protection`、`AntiCheatExpert Service` Stopped/Manual；但 **`ACE-Tray.exe` 正在运行**（版本 `1.0.2606.17295`，签名 Valid/ACEVILLE） | 用户态工具枚举/窗口/模块扫描等本机行为在 driver attach 前就可能被观测 |
| VBS / HVCI / SecureBoot / 漏洞驱动阻止列表 | VBS=0、HVCI `Enabled=0`、SecureBoot=0、`VulnerableDriverBlocklistEnable=0` | 当前机器没开 HVCI/阻止列表；这不代表 SDK 临时改 `g_CiOptions` 就安全（PatchGuard 独立于 HVCI 运行），也不代表未来系统开启后不崩 |
| Hypervisor 基线 | `HyperVisorPresent=false`、`hypervisorlaunchtype=Off`、`vsmlaunchtype=Off` | 当前系统原本没有微软 Hyper-V 在运行。一旦 SDK 强制开启其 hypervisor，**CPUID hypervisor bit、VMX/时序状态的变化是明确可测的增量信号**，基线对照非常干净（也意味着特征非常显眼） |

### 2.2 ACE 文件版本与签名清单（避免只哈希一个文件）

B 子任务生成了 40 个 ACE 文件样本的完整版本、SHA-256 与签名表（保存在 `docs/reviews/2026-12-24/B-ace-hash-manifest-table.md`），要点：

- 核心驱动多为有效 WHCP 签名，用户态核心 DLL/EXE 多为有效 `ACEVILLE` 签名，`ACE-GAME.sys` 为有效腾讯签名。它们都是正规签名组件，加载前后行为差异比“文件在不在”更值得关注。
- 同机并存多版本：`ACE-BASE` 有 `1.0.2510.17036`（系统目录）与 `1.0.2603.17210`（安装目录且同版本号不同哈希）；`ACE-CORE` 存在 `30.0.2609.458`、`28.0.2604.391`、`1.0.2608.17520` 等多份不同文件名/变体文件。做基线必须按“服务名 + 当前加载模块路径 + 内存模块哈希”记录，不能只哈希 `C:\Windows\System32\drivers\` 下的静态文件。
- 保护节与挂钩节广泛存在：`ACE-BASE`、多数 `ACE-CORE`、`ACE-ADVT`、用户态 `ACE-Base64/ATS64/CSI64/SSC64/Safe/Trace` 带 `.tvm0` 保护节；部分 DLL 还带 `.vmp0` 或 `.detourc/.detourd`。这证明 ACE 自身大量使用虚拟化保护与内部 hook/detour 机制——**任何 hook 或 patch ACE 模块的尝试都在撞它的专业强项与自校验**。

### 2.3 ACE 驱动与 DLL 中的候选检测能力（静态存在性，不等于当次启用）

- `ACE-Base64.dll` 内的方案配置字符串明确覆盖：
  - **`AntiSimulateInput`（Keyboard/Mouse/Settings）**，并出现输入来源检查相关配置引用（`InputSourceCheck` / `EnableInputSourceCheck`）及 `GetCurrentInputMessageSource` 名称、`/PunishInputHookIntegrity`。
  - **`HandleProtect`（Enable/Settings）**、对象完整性检查配置名（`enable_ob_integrity_check`）。
  - **`AntiDbg`（KernelDbg/UserDbg）**、`enable_detect_service_callback_stack` 类配置引用（服务回调栈检测）。
  - **`AntiVM`（VMware 子方案、`threshold_score`、`punish` 评分阈值路径）**。
  - **`AntiDump`（`enable_monitor_game_exe`）**、`AntiInject` 与 `enable_code_section_protect`。
  - 另有 `CMemPunishWorker`、`punish_duration/punish_reason/punish_type` 等惩罚调度类名/字符串。
- 驱动 IAT/调用点静态结果：
  - `ACE-BOOT`：`PsLookupProcessByProcessId`、`KeStackAttachProcess` 和 `CmRegisterCallbackEx`（注册表回调，`RVA 0x1a2bc` 附近）。注册表回调意味着临时驱动服务键的创建、写入和删除**本身就能被注册表回调实时观察**，退出时删除键抹不掉回调已经记录的事件。
  - `ACE-BASE`：`KeStackAttachProcess` 17 处直接调用点、`PsSetCreateProcessNotifyRoutineEx`、`MmMapIoSpace` 与大量 `MmGetSystemRoutineAddress` 动态解析；`ACE-ADVT`/`ACE-CORE` 亦有 `KeStackAttachProcess`、`MmMapIoSpace`。`MmMapIoSpace` 是物理地址空间映射相关能力（用于内存扫描或物理页检查候选）。
  - **`ACE-GAME.sys` 含大量 VMX/hypervisor 相关指令字节与 anti-VMM 字符串**：线性扫描命中 `rdtsc`（353）、`rdmsr`（63）、`vmread`（103）、`vmwrite`（139）、`cpuid`（90）以及 `vmxon/vmxoff/vmlaunch/vmresume/invept/invvpid` 指令字节，并存在明文串 `[AntiVMM] CheckVmxOnException __vmx_on exception`。（`.tvm0`/混淆数据会影响线性计数，所以这些数字只证明代码/数据资产存在。）无论它是自身虚拟化模块还是反虚拟机检测逻辑，都说明 **hypervisor/VMX 层面是 ACE 深入涉及的领域**；SDK 默认强制开启嵌套虚拟化时，与这类模块共存或冲突的风险必须放在第一层门禁验证。
- **本机已有临时驱动残留（反检测基线重要事实）**：本机注册表存在多个随机 8 字符服务名残留键（指向 `%TEMP%\<name>.sys`，但 SCM 查询已报 1060 服务不存在），同时 `%TEMP%` 下仍存有多份约 **22.53 MB** 随机名 `.sys` 文件（如 `hgrLnzNE.sys`、`jIgcMabA.sys` 等）和 `v7sign_*.sys` 文件。
  - 这些模式与 SDK 兼容加载“临时释放驱动到 `%TEMP%`、随机服务名加载”的行为高度吻合（未逐个验签名前标记为强推断而非绝对归属）。
  - 它证明两件事：一是这台机器的内核/注册表基线已经带有此类历史痕迹，实验前后对比必须把旧残留剔除在增量之外；二是“落地即粉碎、零残留”并不总是发生，卸载失败、`MoveFileEx(DELAY_UNTIL_REBOOT)` 兜底和孤儿服务键都是真实可见的持久痕迹。

## 3. SDK 各能力的真实驻留与反检测评估（反汇编核实）

### 3.1 驱动初始化与 BYOVD 兼容加载链（P0 最高风险）

> **2026-12-24 01:44 真机加载实测更新**：用户在游戏启动前先执行了一次默认 `CvmSdkInitializeAndWipeKey`：6 秒加载成功且未被 `ACE-BOOT` 拒绝；`Connected=1 MemReady=1`，`VirtEnabled=0`（当前实例未开启 hypervisor），辅助服务已卸载；但主驱动以随机服务名 `zqlpyxjggh` 运行，`ImagePath` 指向 `%TEMP%\errhbeqx.sys`，且该 `.sys` 文件（3,840,904 B，SHA-256 `b2e57d62…db22`）**在加载后仍完整留在磁盘上**，未按宣传粉碎。游戏未 attach、游戏尚未启动，进入对局后的行为仍待验证。


反汇编 `DEV_TAO_CLIENT_LIB.lib`（SHA-256 `6E45A74E7BA0ACB0AAFE90A26D84BE866543C9F49B3401191775018B596B9E1F`）及链接进 `jcc_probe.exe` 的代码确认：

- 兼容加载使用第三方驱动设备 `\\.\avgSP_Avar`（及 `\Device\avgSP_Avar`），通过 IOCTL `0x9989C028`（读内核）和 `0x9989C034`（写内核 DWORD，请求长度 4）访问内核内存。`jcc_probe.exe` 内已找到对应 `DeviceIoControl` 立即数站点。
- DSE 绕过代码会解析 `CI!g_CiOptions` 可写位置，把值**临时从原值改为 0**，加载完再恢复，并注册 `SetConsoleCtrlHandler` 做部分退出恢复；内部明文日志格式为 `orig -> 0x0 -> restored`。
  - **PatchGuard 风险**：`g_CiOptions` 属于 PatchGuard 保护的内核安全状态类，短暂清零后恢复也不保证躲过延迟巡检（可能产生 `0x109 CRITICAL_STRUCTURE_CORRUPTION`）。
  - **强杀残留风险**：`SetConsoleCtrlHandler` 处理不了任务管理器结束、`TerminateProcess`、进程硬崩溃或掉电；若窗口内进程被杀，`g_CiOptions` 可能停在 0，降低全机驱动签名强制并触发后续蓝屏。
  - **实时可观测**：BYOVD 设备打开、危险 IOCTL、内核写 `ci.dll` 全局变量与加载回调都是内核反作弊的典型检测点；事后再清 `PiDDBCacheTable`/`CiHashBucket` 无法撤回实时回调已经发出的遥测。
- **启动顺序直接冲突**：SDK 内部有明文错误提示——检测到保护/反作弊驱动正在运行时，提示“请先退出相关游戏/程序或重启电脑，并在其启动前先初始化本程序”。而本机 `ACE-BOOT` 是 System-start、开机即运行。也就是说：
  1. 原 runbook“先启动游戏到大厅，再启动本工具”的顺序很可能直接撞上 SDK 的兼容加载拒绝分支。
  2. 所谓“让工具先于 ACE 启动”连普通用户态进程都做不到（ACE-BOOT 在系统启动阶段已加载），除非改启动项/禁用 ACE 自启——这违背项目“不修改 ACE”边界，也进一步改变系统环境。
  3. SDK 会检查已知反作弊/保护驱动（代码含 `BattlEye`、`EasyAntiCheat` 等名称及检测函数）并选择兼容策略；在已有 ACE 基线上它的行为必须先作为独立无游戏实验测清，**不能假设它能正常静默加载**。
- **临时文件与持久痕迹**：
  - SDK 声明先写 `%TEMP%` 驱动文件再加载清理；失败兜底调用 `MoveFileEx(MOVEFILE_DELAY_UNTIL_REBOOT)`，该调用本身会写 `PendingFileRenameOperations` 注册表项，留下重启前持久的重命名计划痕迹。
  - 默认清理包括 `PiDDBCacheTable`、`CiHashBucket`、`MmUnloadedDrivers`、`WdFilter` 痕迹。修改这些内核链表/哈希表本身就有结构一致性和 PatchGuard/回调核对风险，而且 Defender `WdFilter` 痕迹清理涉及第三方安全软件数据，不等于“干净”。
  - 即使模块列表不摘（`Reserved=0`），固定互斥体名（`CvmSdkInitLoadMutex`、`CvmAvDseSyncMutex`）和运行时解密字符串（`DEV_TAO_VM`、`DEV_TAO_VM_Test`）在进程对象句柄/内存里可见；`CVM_OBF_A` 只能减少静态明文搜索，不能对抗运行时内存扫描。

### 3.2 云下发、供应链与 24 小时租约（P0 生命周期风险）

- 运行时驱动字节**不在仓库里，也不随构建哈希固定**：初始化时通过 WinHTTP 向内置授权服务器（字符串解出 `https://xiaotaoapi.cn`）请求接口（`/api/v1/auth/driver-payload`、`/api/v1/auth/lease`、`/api/v1/auth/redeem`），鉴权 JSON 含 `hwid`（机器硬件标识）、`api_key`、ECDH 公钥，并从云端同步 PDB 偏移（`nt_pdb_name` 等）。
  - 后果：两次启动拉到的内核驱动可能版本不同，文件哈希 baseline 对内核映像不适用；厂商服务不可用、证书/租约异常或账号卡密被封会直接令工具不可用；机器硬件标识会发送给第三方厂商服务器（隐私与账号关联面）。
- SDK 内部启动 watchdog 线程（`CvmpAuthWatchdogProc`）并通过驱动鉴权 opcode `0x860–0x863` 做租约/命令鉴权包装，默认 `AutoStopOnExpiry=TRUE`（24 小时到期自动触发两阶段卸载）。
  - 即使把 `AutoStopOnExpiry` 设成 FALSE，内核授权状态仍可能进入 `EXPIRED` 并拒绝后续命令，不等于永久有效。
  - 若工具在运行中驱动因租约或异常被自动卸载，而 DWM 绘制 hook 或输入状态仍挂在外部结构上，会出现画面残留、桌面合成器异常或输入状态失控。

### 3.3 内存读写、命令通信与全局目标上下文（P0 数据安全与特征风险）

- **通信通道不是“注册表通道”**：`src/drv/drv_sdk.cpp` 注释说“走驱动注册表通道”不准确。SDK 用户态封装通过 `CvmSendCommandRaw` 派发 opcode，核心命令传输相关函数含 `NtQueryInformationAtom`（`CvmpDispatchEptTransportCall` 引用 `AtomTag`/`tlsCommPage`）。无论底层具体是 EPT 拦截原子表查询、SSDT/函数 hook 还是其他内核机制，它都涉及**全局内核路径或 Atom 机制**，属于比普通设备 IOCTL 更异常的通信特征（具体内核端 hook 形态因云端驱动本体未落地本地，标为待内核内存验证）。
- `CvmMemReadHidden` 不是“隐身读内存”：它在头文件中与 `CvmMemWriteHidden`/`CvmMemUnhide`/`CvmMemUnhideAll` 同组（“隐写”内存），作用是读写已做双视图隐藏/隐藏的页面，**不是让普通内存读取对 ACE 不可见的魔法接口**。生产不使用。
- `CvmMemSetProcess` 是**绑定在 `CVM_CONTEXT` 上的全局目标选择**：反汇编显示读取请求载荷主要传地址/长度，目标进程 CR3/上下文由驱动端先前绑定的状态决定。`CvmDrawInit` 初始化期间会切换到 `dwm.exe` 的 PID 读写 DWM 内存，事后再切回 `TargetPid`。
  - 风险：多线程并发用同一个 context 读游戏，或绘制线程与数据线程交叉时，可能把 `dwm.exe` 或其他进程的内存当成商店数据读回来。对策见 `docs/00`：全局上下文锁、每次读取绑定校验 PID/CR3、绘制与读取串行或独立隔离 context 实测。
- 物理读接口（`readPhysical`）绕过目标虚拟内存访问钩子，但需要可信页表转换（CR3 直读），且 SDK 不同大小走不同 opcode/分块路径，大块读取的异常 IO 延迟和系统总线开销都可能形成时序侧信道。不要遇到虚拟读失败就自动加大物理读扫全内存。
- 当前 `Mem::scan` 默认 64KB 块扫整个 `GameAssembly.dll`（约 282 MB）会产生约 **4,300 次块读取请求**。这种高频、规则步长的全模块扫描属于典型的内存扫描流量特征。正式版严禁全模块盲扫，必须走已验证全局 RVA 与定点小结构读取，合并相邻字段并设置每秒请求数/字节数上限。

### 3.4 DWM Overlay（P0 系统完整性风险，不是“无窗口就零驻留”）

`cvm_draw.h`、`cvm_draw_proto.h` 与 `CvmDrawInit`/`CvmDrawShutdown` 反汇编证实：

- `CVM_DRAW_CONTEXT` 直接包含 `DwmPid`、`RendererImageBase`、`RendererStomped`、`BootstrapRemoteVA`、`OrigVtblVA`、`ShadowVtblVA`、`CfgGfidsPageVA`、`SwappedObjs[8]` 和 `Hooks[]`（含 `PatchSize`、`OrigBytes`、`EptCloaked`）。
- `CvmDrawShutdown` 注释与代码明确写着**恢复 `dxgi.dll` 钩子与 EPT 页、等待渲染回调归零、卸载微渲染模块**。实现中包含交换链堆扫描、COM 对象 vtable 替换（shadow vtable）、CFG GFIDS 页处理、EPT 隐写和 module stomping（牺牲模块载体）。
- 默认参数 `Flags=0` 的实际含义：
  - 默认开启 EPT/NPT 隐写、防 MPO 遮挡（`CVM_DRAW_BACKEND_DWM_STEALTH`）以及 **anti-capture 内核防截屏**（`CVM_DRAW_FLAG_ANTI_CAPTURE=0x08` 状态位；必须显式传 **`CVM_DRAW_FLAG_NO_ANTI_CAPTURE=0x40`** 才能关闭，SDK 注释只提“默认传 0 开 EPT”，漏提了防截屏默认行为——子任务 D 在 `CvmDrawInit` 反汇编中确认默认开启 anti-capture）。此外还有 `CVM_DRAW_FLAG_NO_EPT_CLOAK=0x10` 与 `CVM_DRAW_FLAG_NO_STOMP=0x20` 可关闭部分隐写/载体替换，但**即使全加这些 flag，`dwm.exe` 内的 COM/vtable/交换链接管仍存在**。
- 反检测结论：
  - 不 hook **游戏进程**的 Present 只能避免游戏内渲染代码校验；`dwm.exe` 是所有桌面应用共享的合成器，ACE/EDR/系统工具检查桌面合成、DWM 模块内存完整性、COM 对象或图形捕获链时同样能发现异常。
  - 默认开启的 anti-capture 通过拦截 OutputDuplication/WGC/GDI 捕获链路工作，它自己改变了系统图形捕获行为——这既是一个可被观测的内核拦截点，又会破坏“外部视觉校验截图”和用户正常录屏/截图。
  - `CvmDrawInit` 的 `TargetProcessId` 参数只是绘制后把驱动上下文切回该 PID，**不是按窗口裁剪绘制区域**；切桌面、游戏最小化、窗口移动时若没主动隐藏，overlay 会画在错误的屏幕上。
  - 崩溃、强杀或 24 小时租约到期卸载驱动时，如果 `CvmDrawShutdown` 没正常跑完，`dwm.exe` 里的替换 vtable/EPT 页可能指向已卸载驱动内存，导致桌面黑屏、DWM 重启或严重图形故障。
- 反检测策略：
  1. **优先把“普通用户态透明置顶、可点击穿透 overlay 窗口”作为对照后端独立评估**（不碰 DWM 内部结构、无 EPT cloak 需求；代价是存在一个本工具窗口句柄/进程模块）。只有当 DWM 后端在独立对照测试中证明在稳定性与可观测面上确有净收益时才选它。
  2. 若研究/使用 SDK DWM 后端，诊断/实验阶段必须传 `0x10 | 0x20 | 0x40`（关 EPT cloak、关 module stomping、关 anti-capture），显式接受无 EPT 隐写的代价换取结构简单和可卸载性；任何崩溃/租约异常前先断开绘制或确保绘制后端与驱动生命周期解耦。
  3. 首版只用几何色块与文字（SDK 原语无图片接口），不做纹理头像；开启 `CvmDrawShutdown` 返回值与 DWM 存活状态强校验。

### 3.5 内核输入（P1 不等于“无注入特征”，且有自触发 bug）

反汇编确认（`CvmInputMouseMove` RVA `0x11300`、`CvmInputMouseClick` RVA `0x11770`、`CvmInputMouseMoveSmooth`、`CvmInputQueryStatus`）：

- 走 `mouclass/kbdclass` 加签名模块返回地址跳板（`cvm_client.h` 注释），确实避开了用户态 `SendInput` 带来的 `LLMHF_INJECTED` 低级钩子标志——这是相比 `SendInput` 的真实优点。
- 但它**不是没有来源特征**：鼠标/键盘事件经类驱动回调与 payload 分发，`CVM_INPUT_MOUSE_PAYLOAD` 中 `ExtraInformation` 由用户态填为 0，`CvmInputQueryStatus` 返回设备、回调与 trampoline 地址（只证明通道 ready，不证明不可区分物理鼠标）。ACE `ACE-Base64.dll` 内明文的 `AntiSimulateInput`、`InputSourceCheck` / `GetCurrentInputMessageSource` 与 `PunishInputHookIntegrity` 配置正说明输入来源与钩子完整性是反作弊专门对抗的方向。通过伪造 `GetCurrentInputMessageSource` 返回值或 hook 输入 API 去骗检测属于高冲突路线，本项目不做。
- `CvmInputMouseMoveAbs(x,y,TRUE)` 用户态公式：`GetSystemMetrics(SM_X/YVIRTUALSCREEN)` 和 `SM_CX/CYVIRTUALSCREEN`，把输入 `(x,y)` 当作**虚拟桌面像素坐标**映射为 `(x-originX)*65535/(virtualW-1)`，写入 `Flags=3`（`MOVE|ABSOLUTE`）。注意：
  - 入参不是 0..65535 归一化坐标（若上层先归一化会二次换算点歪）；也不是游戏客户区相对坐标。
  - `Flags=3` 不带 `MOUSEEVENTF_VIRTUALDESK (0x4000)`，按虚拟桌面归一化却可能按主屏语义分发；多显示器（尤其左侧负坐标副屏）行为必须实测，未测前只支持已验证的主屏固定无边框全屏。
  - 工具 EXE 当前无 DPI 感知清单，`GetSystemMetrics` 返回的可能是虚拟化后的逻辑像素，与物理像素不一致，导致坐标整体缩放错位。必须加 `PerMonitorV2`。
- `CvmInputMouseClick` 是用户态依次调 Button Down → `Sleep(HoldMs)` → Button Up；Down 失败直接返回（无点击），Up 失败不重试。若 Up 失败或进程被杀，上层无法确认按键已抬起。
- `CvmInputMouseMoveSmooth` 在用户态用 `GetCursorPos` + 计时 + `Sleep` 循环多次调 `CvmInputMouseMove`，并非驱动内一次原子拟人移动；路径慢且产生多次命令调用。
- **自输入触发“用户接管急停”的逻辑 bug**：内核注入的鼠标键盘事件进入同一套系统输入队列，低级钩子和状态查询同样能看到它们，而且不带 `LLMHF_INJECTED`。如果项目按原设计“检测到低级输入事件就认定是用户真实输入并立即急停”，那么工具第一次自动点击就会立刻把自己急停。必须用自己发出的动作序列/时间窗、Raw Input 设备来源和显式接管热键共同识别真人接管，并在自有测试进程挂 `WH_MOUSE_LL`、Raw Input、`GetCursorPos` 实测事件属性。

## 4. 项目自身二进制与行为驻留（评审时证据 + 2026-12-24 修复进展）

> **2026-12-24 状态更新**：下面第 134–140 行记录的是**评审时点旧构建**的实测问题，证据保留作基线对照，不代表当前修复后产物。修复进展：
> - `IReadBackend` 窄只读接口（`src/drv/read_backend.h`）已拆分；`jcc_core_read`（只读接口+宿主文件队列客户端+只读 `mem`/`il2cpp`/`game`）、`jcc_counter`、`jcc_app_lib` 均不链接 SDK 静态库，mock 只存在于 `tests/mock_read_backend.h`；旧可写 `Driver`（`drv_sdk.cpp`/`drv_mock.cpp`）隔离在 `jcc_sdk_research` 静态库，**无任何生产或测试 EXE 链接它**。
> - `jcc_probe.exe` 已重写：默认经 `HostClientReadBackend` 走常驻宿主文件队列只读（不链 SDK、不 fork `send` 子进程），`--mock` 仅对本进程 `VirtualQuery` 后 `memcpy`（无 `RPM` 调用）。2026-12-24 主 `build/jcc_probe.exe` 实测**只导入 `KERNEL32.dll`**，`RPM`/`WPM`/`DeviceIoControl`/`OpenProcess` 导入均为 0，`avgSP_Avar`/`g_CiOptions`/`Cvm*`/`DEV_TAO` 字符串均为 0，非白名单 URL 为 0（原始字符串扫描只命中内嵌 DPI 清单的 2 个微软 SMI XML 命名空间标识符 URI，已在审计白名单精确豁免，`noUrls=True`）；`tools/audit_binary.py`（CTest `audit_production_binaries`）对 `jcc.exe`/`jcc_probe.exe` 执行 10 项硬检查（导入表、`/MAP` 核心模块与排除模块、字符串、URL、卡密泄漏布尔检查），最终 `jcc.exe` 与 `jcc_probe.exe` 均已 10/10 全过（完整报告见 `docs/09-build-audit.md` 与 `docs/audits/binary-audit-jcc-and-probe-20261224.json`）。另外实测正式 `jcc.exe`/`jcc_probe.exe` 为 `asInvoker` 普通权限即可通过文件队列使用管理员宿主（Medium IL 下 `SetEvent` 唤醒与 inbox/work 读写全部正常，单次 scatter 往返约 2.3ms），普通用户运行客户端不会带来额外提权面。
> - Debug 运行库已统一固定 `MultiThreaded`（`/MT`），实测 Debug 配置编译链接 `jcc_drv_host`（链 SDK `.lib`）成功、无 `LNK2038`。
> - `--key` argv 传密已被禁止（返回退出码 2 且不回显 key 值）；`sdk_key.h` 已移出 git 索引与 `src/`，源码默认不内嵌卡密，改用环境变量或本机限权 `driver_key.txt`。**供应商后台轮换卡密与远端 git 历史清理仍需用户完成**（见 `docs/05` 第 3 节与 ADR-017/ADR-019）。
> - 注意：宿主 `jcc_drv_host.exe` 作为持有 SDK 会话的独立常驻进程仍链 SDK；正式生产进程不直接链 SDK 消除的是客户端二进制的链接与导入面，系统级 SDK/驱动驻留风险（BYOVD/租约/hypervisor 等）仍按 ADR-012 与本文 G0–G6 评估，不因链接隔离而消失。

以下为评审时点（修复前旧构建）的实测记录：

- 两者 PE 导入表都包含 **`ReadProcessMemory` 和 `WriteProcessMemory`**（SDK `.obj` 集中打包导致链接器连带拉入）；`jcc_probe.exe` 还导入 `DeviceIoControl`（该问题来自旧 `drv_sdk` 链入，2026-12-24 重写后已消除）、`VirtualProtect`、`VirtualAlloc`、`VirtualFree`、`CreateThread`、`TerminateProcess`、`SetConsoleCtrlHandler`、`MoveFileExW`、`CreateMutexW`、`IsDebuggerPresent`、全套 SCM/服务创建删除控制函数、`RegCreateKeyExW`/`RegSetValueExW`/`RegQueryValueExW` 等注册表写函数，以及 WinHTTP 和 BCrypt 函数集。
- `jcc_probe.exe` 内已存在明文字符串 `avgSP_Avar`、`g_CiOptions` 等敏感标记。原 README 宣称“不 `OpenProcess`、不 `ReadProcessMemory`”只在上层源码调用层面成立，**二进制审计直接判定当前产物不达标**。
- 其它自身痕迹面：
  - 无 `requireAdministrator` 清单（SDK 初始化驱动需要管理员权限时靠运行环境，正式构建需明确提权与审计边界）。
  - Debug 配置构建失败（`/MTd` 与 SDK `/MT` 冲突，`LNK2038` 共 20 项不匹配），说明多配置构建门禁目前缺失。
  - `tools/probe.cpp` 支持 `--key` 命令行参数直接设置环境变量——命令行参数会进入 PEB 命令行和进程审计遥测；环境变量 `JCC_DRIVER_KEY` 也留在 PEB 环境块。生产禁止 `--key` argv 传卡密；环境变量读取后应清理自身环境块，卡密文件/DPAPI 本机存储优先。
  - `src/drv/sdk_key.h` 把真实形态的 32 位字符串宏提交进了 git。若有效必须立即吊销轮换，从源码和历史中移除；本地只留未跟踪配置文件。
  - 进程文件名、路径（`D:\jcc\build\...`）、窗口标题、配置文件名、日志内容和字符串表若带直白功能名，均可能被静态磁盘扫描或进程枚举关联。正式版最小化日志落盘与明文字符串，不在游戏目录写任何文件（文件 minifilter 对游戏目录极敏感）。

## 5. 分层反检测架构：用“少做、窄做、可验证”替代“多叠隐匿层”

### 5.1 驱动后端分级与准入策略

| 后端 | 加载与机制 | 系统修改面 / 风险 | 项目定位 |
| --- | --- | --- | --- |
| **B1 常规签名驱动只读后端（首选目标基线）** | 正常签名服务加载；驱动只提供目标进程物理/虚拟只读与 scatter 读；无 BYOVD 临时改 CI、无强制 hypervisor、不清理内核缓存链 | 存在普通驱动对象、服务键与只读 IOCTL；在关闭 VBS 的机器上用正常签名无需改 `g_CiOptions`。仍需过 ACE 驱动黑名单/加载审计验证，但机制冲突面最小 | **长期正式数据读取首选**。用统一 `IReadBackend` 接口替换 SDK 后端，先做这一路线证明读数据不依赖高风险兼容链 |
| **B2 DEV_TAO_VM 外部读后端（现有 SDK）** | 云下发驱动 + 默认兼容分支可能走 `avgSP_Avar` BYOVD 和临时 `g_CiOptions` 清零；强制 hypervisor/嵌套虚拟化；Atom/EPT 传输；云 watchdog/24h 租约 | 内核安全策略修改、VMX 冲突、外网鉴权与硬件标识上报、租约到期卸载、痕迹清理写入 | **降级为高驻留备选/实验后端**，不再默认作为正式依赖。只允许在独立测试环境通过 G1 准入后做小范围只读对照，生产自动输入不依赖它的租约存活 |
| **B3 纯外部视觉 / 无驱动观测** | 不加载任何内核驱动，只读本地缓存/配置与屏幕画面 | 系统内核面接近零；主要风险是截图 API 调用与 CV 运行性能、识别错误 | **兜底与交叉验证基线**（例如无驱动校验商店 5 槽图标/金币）。能证明数据链路逻辑正确，同时给 B1/B2 一个“零内核副作用对照组” |

> 关于 B1 的诚实边界：所谓“自写/常规签名驱动”也必须考虑签名来源与驱动自身代码安全（有漏洞的只读接口同样可能被当成攻击面）。不引入来路不明的公开 EXP/BYOVD 驱动当长期生产驱动；优先选择可审计、最小接口、固定哈希、正常安装的驱动实现。即便 B1 规避了 BYOVD，也不保证绕过 ACE 对驱动对象/回调/读时序的检测——所以它同样要过 G0–G6 验证矩阵。

### 5.2 运行与功能最小化原则

1. **默认产品形态停在 `Advise`（建议层）**：不调用任何输入 API，就没有模拟输入来源、轨迹与服务器 APM 异常。仅这一点就能砍掉 `AntiSimulateInput`、行为统计、误操作与自我接管冲突三大类风险。
2. **驱动生命周期与对局解耦**：若驱动必须在游戏启动前加载才兼容，宁可采用正常签名驱动在受控时点加载一次并稳定驻留，也不要在每局游戏中反复加载/卸载临时驱动制造服务回调风暴。
3. **构建期物理剥离**：正式数据版只链接 `IReadBackend` 和选定只读驱动源文件，mock、EPT、注入、DSE/BYOVD 辅助加载代码不进正式 target。CI 用 `/MAP` 链接映射表、导入表和字符串三重门禁（见第 7 节清单），防 SDK 巨型 `.obj` 连带拉入。
4. **点读预算与局部缓存**：
   - 只读已验证的类字段/结构块，用 scatter 合并，不做全模块/全堆扫描。
   - 慢变配置（英雄静态属性、技能文本、卡池表、静态偏移映射）在开局验证后本地缓存，不每帧重读；快变字段只读当前需要的部分（如商店只在准备阶段高频读）。
   - 设置硬性 IO 预算（每秒最大读取请求次数和字节数）与超时指数退避，任何页读失败最多退避重试有限次数，禁止换物理读写硬扫。
5. **行为层反异常（针对服务器侧统计，不伪装、不改包）**：
   - 不追求“毫秒级最优反应”。反应时间由阶段、选项复杂度和预算分布采样（例如数百毫秒到数秒的重尾分布，均值与方差符合人类玩家经验区间，具体参数以人类实录基线对比校准），固定 seed 回放供测试。
   - 限制每阶段动作次数、每局总主动作数与连续刷新无停顿长度；玩家手动接管（鼠标/键盘物理输入、切窗、热键）立即让出控制权。
   - 鼠标轨迹不追求像素级直线也不追求无穷随机：平滑曲线路径加有限终点扰动，避开非目标按钮与 tooltip 区域，移动落点围绕真实有效点击区，不出现每次都落在完全同一像素的点。
   - 对局层面的风险：不做远超人类理解的信息外推（例如根据不可见对手行为表现出全知走位）、不在与账号实力极不匹配的极高强度下连续长时间满负荷运行；优先在训练/自定义模式验证功能（本客户端元数据中存在 `NoNetworkTrainModeConfig` 等训练模式配置类，离线/训练场景适合先行验证数据链和点击，注意其状态根与正式对局可能不同，需分别核对）。

### 5.3 明确不采用的高代价“反检测”手段（代价大于收益）

| 手段 | 为什么不采用 |
| --- | --- |
| 驱动摘 `PsLoadedModuleList`、DKOM 摘进程/句柄链表 | PatchGuard `0x109` 直接风险；对象/句柄表/回调之间的一致性破坏，比正常驻留更显眼 |
| Hook / patch ACE 模块、驱动或 ntdll/ETW/AMSI | ACE 有 `.tvm0`/`.vmp0` 保护、自校验与 `PunishInputHookIntegrity` 等完整性惩罚；冲突即暴露或崩溃 |
| 临时改 `g_CiOptions` 作为常驻正式方案 | 内核安全状态篡改与 BYOVD 设备是反作弊重点；强杀残留风险不可接受，应通过 B1 正常签名路线绕开“改 CI”这件事本身 |
| Hook `GetCurrentInputMessageSource`、伪造输入来源 API 返回或伪造硬件遥测 | 直接撞输入来源检查与钩子完整性检测；SDK 注入路径与用户态 API 不一定同源，伪造一处漏另一处反而构成异常不一致 |
| 清空/篡改系统日志、破坏崩溃转储、杀安全软件或拦截上报包 | 破坏系统可恢复性、触发服务回调与防护软件自保护；同时让项目失去排查蓝屏与崩溃的最基本证据 |
| 把 EPT 断点、隐藏内存 `CvmMemReadHidden` 常态化用于生产 | 需要持续运行 hypervisor/EPT 异常处理，时序与 VMX 面长期暴露；仅在独立研究环境短时定点使用 |

## 6. 修订后的实验矩阵与统计停止规则

所有实验遵循：单变量、可回放、记录构建与模块哈希、异常即退回最早分叉点。初次真机验证优先选择**独立测试机或可恢复的专用系统盘**，并开启完整内存转储与事件日志（便于查蓝屏，不把关闭防护当测试手段）。VM 适合离线静态/非 VMX 逻辑测试，但由于 ACE 有 AntiVM 方案，VM 中“没检测到”不能外推到真机。

| 组别 | 唯一新增动作 | 最小观察时长 / 样本量 | 必采指标与证据 | 立即终止条件 |
| --- | --- | --- | --- | --- |
| **G0 基线** | 工具与 SDK 均不启动（游戏分别处于未启动、大厅、训练/对局状态） | 每状态至少 3 次重复采样 | 驱动加载/运行状态、ACE 用户进程、VBS/CI 状态、虚拟化/CPUID/RDTSC 基线、注册表已有孤儿服务键快照、`%TEMP%\*.sys` 基线列表、系统与 CodeIntegrity 事件日志、已有 minidump 列表 | 基线本身不稳定（ACE 崩溃/异常重启）先排除系统问题 |
| **G1a 驱动快加载卸载** | 游戏未启动，B1 或 B2 初始化后立即走正常两阶段卸载 | 连续 3 次成功加载/驻留 5s/卸载，间隔 ≥30s | 初始化实际走了哪条分支（是否触碰兼容 BYOVD 路径：对比前后设备 `\\.\avgSP_Avar` 是否出现、`g_CiOptions` 值是否被改、系统 CI 日志、驱动服务注册表项、互斥体句柄）；卸载返回值和耗时；`ACE-BOOT` 是否触发拒绝错误 | 出现拒绝加载（特别是 SDK 提示已有反作弊驱动）、0x109/蓝屏、卸载失败、残留服务无法清理、`g_CiOptions` 未恢复原值 |
| **G1b 驱动驻留** | G1a 成功后仅保持驱动加载，不 attach 游戏 | 30–60 分钟 | 工具内 watchdog 线程行为、外网连接目标/频率（观察 WinHTTP 与 socket 连接元数据即可）、系统 CPU/内核池内存变化、虚拟化状态、事件日志 | 异常网络重试风暴、内核池持续增长、驱动被系统/ACE 强卸 |
| **G2 游戏旁路共存** | 游戏运行（大厅 + 训练/对局两个场景分开测），只加载驱动不 attach、不读游戏 | 每场景 20–30 分钟，共 ≥3 轮 | 游戏 FPS/帧时间异常、ACE 服务/驱动状态变化、游戏断连/提示/异常退出、工具进程句柄/模块被查询的外部可观测迹象（只读记录系统日志） | 游戏断开连接、ACE 弹窗/警告、游戏或工具异常崩溃 |
| **G3 绑定与极小读** | attach 并每 1–2s 只读一次已确认的小地址（如 `s_GlobalMetadata` 指针与 PE 头，≤256 B） | 10 分钟 × 3 轮（大厅与训练房分开） | 请求次数、字节数、延迟 p50/p95/p99、成功率、读前后 PID/CR3/模块基址一致性；两次不同时间点的对比组（只 attach 不读 vs 定点读） | 读失败率突然上升、游戏卡顿/崩溃、模块头或 CR3 意外变化未触发重验证 |
| **G4a 全量只读记牌** | 按已验证对象链做结构化定点读取（scatter 合并），无 overlay 无输入 | 训练房/自定义整局 ≥3 局，后加正常模式对照 | 快照耗时分布、IO 请求/字节速率、对象锚点失效率、商店单槽/全槽与画面抽检一致性、连续读失败次数 | 任一字段值域锚点连续失败、场景切换残留旧状态未清除、异常事件 |
| **G4b Overlay 后端对照** | 在 G4a 只读基础上只开一个 OverlayBackend（先测普通用户态穿透窗口，再单独测 SDK DWM 并传 `0x10\|0x20\|0x40`） | 各 30–60 分钟 + 切分辨率/最小化/切桌面测试 | DWM 进程稳定性、`dwm.exe` 内存/异常模块检查、桌面闪烁/黑屏、前台切窗时 overlay 是否错误残留、截图与屏幕视觉校验一致性、关闭后 `CvmDrawShutdown` 返回码 | DWM 崩溃/重启、关闭后画面残留或 hook 未恢复、切到其他窗口 overlay 不隐藏 |
| **G5 单动作执行** | 在 G4a 之上只开放一个动作（如 1 个商店槽买牌，或 1 次手动确认点击），单在途、无循环自动 D | 离线 UI 夹具 100 次无误 → 训练/自定义真机 20–50 次单动作 | 每次 `offerToken`、微预检延迟、Down/Up 返回状态、鼠标 Up 释放确认、后置条件达成率/超时率、误点次数、自输入是否被误判为用户接管、用户物理接管延迟 | 出现 1 次点击到非目标位置、1 次连点/超时自动补发、按键未能释放、坐标随 DPI 漂移 |
| **G6 受限自动化** | 单独开放一个自动子模块（如愿望清单自动买）并设置阶段上限 | 训练/自定义 ≥10 局，再按小样本递增 | 每局动作次数分布、反应间隔分布、命中/失败原因分布、服务器/客户端断连或提示事件、后续数日到数周的延迟异常记录（只如实记录，不作无封禁保证） | 自动化决策错误率超阈值、任何异常提示或连续非预期行为 |

**统计与归因纪律**：
- 对照组和实验组在相同时间段交错进行（如 A-B-B-A 交替），避免把“游戏版本热更、服务器晚间维护、ACE 在线更新”误判为某个功能触发。
- 每项指标预先写明阈值与样本量，不许失败后改验收线。瞬时崩溃、蓝屏、ACE 弹窗等单次安全相关事件即为强停止信号，不做“再试 10 次确认是不是偶然”。
- 长期观察窗口单独记录（包括工具完全卸载后的 1–7 天账号状态），区分“本地未观察到异常”与“服务端已标记但延迟处理”。

## 7. 发布准入硬门禁（全部自动检查）

每次候选构建必须附带并全部通过：

1. **链接与导入门禁**：
   - 生成 `/MAP` 链接 map，核对拉入的 SDK `.obj` 成员清单；生产只读版本不得包含注入、APC、线程劫持、DSE/BYOVD 兼容加载或 EPT Hook 模块（若采用 B2 但需验证哪些 `.obj` 无法剥离，必须在报告中明确列出，不能假装已排除）。
   - 导入表 denylist：正式只读二进制禁止导入 `ReadProcessMemory`、`WriteProcessMemory`（除经批准的外部普通后端若确实使用它，则单独标注）、`CreateRemoteThread`、APC/注入相关 API；出现即 CI 失败。评审时点 `jcc_probe`/`jcc_selftest` 未过此门禁；2026-12-24 重写后两者均已不再链接 SDK 且导入表通过 denylist（`jcc_selftest` 现链接纯只读 `jcc_core_read`），并由 CTest `audit_production_binaries` 自动强制。
   - 字符串/资源扫描 denylist：正式只读版不得含 `avgSP_Avar`、`g_CiOptions`、研究断点/EPT 调试字符串、卡密字面量；不携带测试用的硬编码 key。
2. **构建配置与清单**：Release `/MT` 正常构建；Debug 不链 SDK 或统一 `/MT` 修复；嵌入正确的 `requireAdministrator`（仅驱动后端需要的构建）和 `PerMonitorV2` DPI 清单。
3. **接口与单元测试**：正式数据层编译依赖 `IReadBackend`（无写方法），mock 在独立测试 target；`ctest` 全通过（含新修的 `Pool`/`Picker` 用例，不用错误断言凑通过）。
4. **生命周期测试**：正常退出、Ctrl+C、窗口关闭、模拟驱动断连、租约失效信号与急停 6 条路径下，动作队列为空、输入按键全部释放、overlay 关闭、绘制 hook/vtable 恢复、驱动卸载状态有返回码记录。若发现强杀会留下 `g_CiOptions=0` 或 DWM vtable 悬挂，则该后端直接判定不适合正式版。
5. **证据链**：G0–G6 中适用于当前发布范围的当次实验记录齐全，所有未测项明确写 `未验证`，不许用“暂无异常”替代。
