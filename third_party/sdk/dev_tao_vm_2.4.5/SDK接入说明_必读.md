# DEV_TAO_VM SDK 对接说明（云下发驱动 + 卡密不落地安全版）

## 1. 包内结构与集成要求

- `include/cvm_sdk.h`：**推荐唯一入口头文件**（内部已自动引入 `cvm_client.h`、`cvm_dll.h`、`cvm_cooperative.h`）
- `include/cvm_obf_str.h`：可选编译期字符串加密宏 `CVM_OBF_A(...)`（推荐用于传入卡密，避免静态扫描）
- `include/cvm_client.h` / `cvm_dll.h` / `cvm_cooperative.h`：全部底层结构体与内核功能接口定义
- `lib/DEV_TAO_CLIENT_LIB.lib`：**Release (`/MT`) 静态库（分 `x64` 与 `x86 / Win32` 两个分发包，零静态主驱动载荷）**
  - **纯云端加密下发**：静态库与客户 EXE 内不再打包任何 `DEV_TAO_VM.sys` 字节；初始化时先鉴权有效卡密，再通过一次性 ECDH P-256 + AES-256-GCM 信道从服务器拉取 64 位内核驱动字节流至内存并加载，无需集成方本地携带 `.sys` 文件或开启测试签名
  - **32 位 / 64 位统一接入**：32 位 (`x86 / Win32`) 客户端自动通过内置 WoW64 64 位通道完成内核通信与签名探测，可直接枚举/读写/注入 64 位目标进程；所有地址参数保持 64 位 `ULONGLONG` 不截断
  - **初始化完成不落地**：卡密全程仅驻留内存并在 `CvmSdkInitialize` / `CvmSdkInitializeAndWipeKey` 返回前以 `SecureZeroMemory` 抹除，绝不写入配置文件或注册表；临时加载文件于异常、启动扫描与 `CvmSdkShutdown(..., TRUE)` 时自动覆写粉碎

> **目标机环境前置条件**：
> 1. 需以**管理员权限**运行业务程序且网络可访问授权服务器；
> 2. BIOS 开启虚拟化（Intel VT-x / AMD SVM）；**嵌套虚拟化（Nested Virtualization）随驱动启动默认自动开启**，无需在 SDK 中额外传参打开（可随时通过 `CvmGetVirtCapability` / `CvmGetNestedDiag` 查询状态）；
> 3. **关闭 Windows「内核隔离 → 内存完整性 (HVCI)」**（开启 HVCI 时系统安全策略会阻止无原生签名驱动的兼容加载）。

---

## 2. Visual Studio / MSVC 项目配置（Release x64 或 Release Win32 / x86）

1. **包与平台匹配**：64 位项目 (`x64`) 使用 `DEV_TAO_VM_SDK_x64_*.zip`，32 位项目 (`Win32 / x86`) 使用 `DEV_TAO_VM_SDK_x86_*.zip`
2. **附加包含目录**：指向对应包内 `SDK\include`（或 `SDK_x86\include`）
3. **代码生成 → 运行库**：必须选择 **多线程 (`/MT`)**（与 `DEV_TAO_CLIENT_LIB.lib` Release 匹配）
4. **链接器 → 附加依赖项**：添加 `DEV_TAO_CLIENT_LIB.lib`（`cvm_sdk.h` 已自带 `#pragma comment(lib, "advapi32.lib" / "winhttp.lib" / "bcrypt.lib")`）
5. **清单权限**：UAC 执行级别建议设为 `requireAdministrator`

---

## 3. 快速对接代码示例（卡密不落地初始化）

### 方式一：推荐安全写法（编译期混淆卡密 + 初始化完自动擦除内存缓冲）

```cpp
#include "cvm_sdk.h"
#include "cvm_obf_str.h"

CVM_CONTEXT ctx = { 0 };
CVM_AUTH_INFO auth = { 0 };

// 1) 运行时从编译器混淆串解密到局部栈缓冲（无明文常量、无配置文件落盘）
std::string decKey = CVM_OBF_A("你的32位驱动API_Key");
char keyBuf[128] = { 0 };
strncpy_s(keyBuf, sizeof(keyBuf), decKey.c_str(), _TRUNCATE);
SecureZeroMemory(&decKey[0], decKey.size());
decKey.clear();

// 2) 一键初始化：服务端校验卡密 -> ECDH+AES-GCM 云下发驱动 -> 兼容加载
// -> 24h 内核授信握手与 PDB 偏移同步 -> 返回前自动 SecureZeroMemory 清零 keyBuf
CVM_STATUS st = CvmSdkInitializeAndWipeKey(&ctx, keyBuf, &auth);
if (st != CVM_SUCCESS) {
    char err[1024] = { 0 };
    CvmSdkGetLastError(err, sizeof(err));
    // 失败原因（例如 HVCI 未关闭 / 卡密余额不足 / 未开 VT-x）在 err 中
    return -1;
}

// 3) 解锁后直接使用全部驱动接口（此时内存与磁盘均已无明文卡密）：
CvmMemSetProcess(&ctx, targetPid);
// CvmMemReadVirtual / CvmMemWriteVirtual / CvmMemReadVirtualScatter
// CvmHookSet / CvmEptBpSet / CvmWindowProtectAdd / CvmInputMouseMove / CvmDllInjectMemory

// 4) 退出时两阶段安全卸载并自动粉碎临时驱动文件（仅断开会话不卸载可改用 CvmSdkDisconnect(&ctx)）：
CvmSdkUnloadAndCleanup(&ctx, NULL);
```

### 方式二：高级配置（支持先用充值卡密核销再解锁 / 自定义服务名）

```cpp
CVM_SDK_CONFIG cfg = { 0 };
CvmSdkDefaultConfig(&cfg, "你的32位驱动API_Key"); // 若下方传充值卡密新建账号，DriverKey 可暂传 NULL
cfg.ServerUrl = NULL;                       // 默认使用内置授权地址
// cfg.Username = "user01";
// cfg.RechargeCardCode = "CARD-XXXX-XXXX"; // 可选：启动时自动核销充值卡密
cfg.WipeTempDriverAfterLoad = TRUE;         // 加载入内核后立即粉碎磁盘临时 .sys
cfg.AutoStopOnExpiry = TRUE;                // 24h 到期自动两阶段卸载

CVM_CONTEXT ctx = { 0 };
CVM_AUTH_INFO auth = { 0 };
CVM_STATUS st = CvmSdkInitialize(&ctx, &cfg, &auth);
```

---

## 4. 常用接口速查表

| 分类 | 核心接口 | 说明 |
|---|---|---|
| **SDK 初始化/退出** | `CvmSdkInitializeAndWipeKey` / `CvmSdkInitializeWithKey` / `CvmSdkInitialize` / `CvmSdkUnloadAndCleanup` / `CvmSdkDisconnect` | 云端下发驱动 + 兼容加载 + 卡密即擦 + 独立卸载/断开句柄 |
| **进程与模块** | `CvmProcEnumerate` / `CvmMemSetProcess` / `CvmProcGetInfo` / `CvmModuleGetBase` / `CvmModuleEnumerate` / `CvmModuleGetExport` | 选定目标进程，获取 `CR3/PEB`，遍历模块与导出 VA |
| **虚拟/物理读写** | `CvmMemReadVirtual` / `CvmMemWriteVirtual` / `CvmMemReadVirtualScatter` / `CvmMemReadPhysical` / `CvmMemReadPhysicalScatter` | 单次/跨页读写及 240Hz 虚拟离散批量读取 |
| **EPT/NPT 隐蔽与断点** | `CvmHookSet` / `CvmHookRemove` / `CvmMemReadHidden` / `CvmEptBpSet` / `CvmEptBpQuery` / `CvmEptBpClear` | 双视图 Execute-Only 无痕钩子与硬件单步断点 |
| **进程与窗口保护** | `CvmProcProtectEnable` / `CvmProcProtectWhitelist` / `CvmProcProtectAdd` / `CvmProcProtectWhitelistAdd` / `CvmProcUnprotect` / `CvmProcHideEnable` / `CvmProcUnhide` / `CvmWindowProtectAdd` / `CvmWindowProtectRemove` | 全参数独立封装：进程主槽/多槽保护与白名单管理、进程隐藏、DWM 防截屏保护 |
| **注入与卸载** | `CvmDllInjectMemoryMax` / `CvmDllLoadStealthMax` / `CvmDllInjectMemoryDefault` / `CvmDllLoadHijack` / `CvmDllLoadWithDriver` / `CvmDllLoadApcKernel` / `CvmDllUnloadStealth` | 极限隐匿（随机噪声头 + 去异常表 + PE 痕迹/IAT 名称擦除 + EPT 双视图代码页隐写 + 线程挂接）、默认隐蔽手动映射与自动还原卸载 |
| **无痕输入** | `CvmInputMouseMoveRel` / `CvmInputMouseMoveAbs` / `CvmInputMouseMoveSmooth` / `CvmInputMouseDown` / `CvmInputMouseUp` / `CvmInputMouseClick` / `CvmInputMouseWheelV` / `CvmInputMouseWheelH` / `CvmInputKeyDownVk` / `CvmInputKeyUpVk` / `CvmInputKeyClickVk` | 相对/绝对移动、按下/抬起、纵横滚轮独立接口（`mouclass`/`kbdclass` 跳板） |
| **无痕 DWM 绘制** | `CvmDrawInit` / `CvmDrawShutdown` / `CvmDrawSetVisible` / `CvmDrawSetAntiCapture` / `CvmDrawBeginFrame` / `CvmDrawEndFrame` | Zero-VAD 零窗口 DWM 合成叠加绘制、动态交换链自动接管与 Ring-0 防截屏保护 |
| **驱动隐匿与诊断** | `CvmDriverStealthQuery` / `CvmDriverStealthScrubTraces` / `CvmDriverStealthUnlink` / `CvmDriverStealthRelink` / `CvmDynSymQueryStatus` / `CvmGetNestedDiag` | 加载痕迹无痕擦除（默认，PatchGuard 安全）、驱动模块按需断链/重链/查询、动态符号状态与嵌套虚拟化遥测 |

---

## 5. 可编译命令行示例

完整示例见 `example\QuickStartSample.cpp`，使用对应位数的 MSVC 命令行（`x64 Native Tools` 配 x64 包 / `x86 Native Tools` 配 x86 包）即可编译运行：

```bat
cl.exe /nologo /TP /EHsc /W4 /O2 /MT /utf-8 /I "include" "example\QuickStartSample.cpp" /link "lib\DEV_TAO_CLIENT_LIB.lib"
QuickStartSample.exe <你的32位驱动API_Key> --unload
```


---

## v2.3.5 更新说明（云载荷 ECDSA 验签 / 并发防重放 / 零残留清理）

1. **云端驱动 ECDSA P-256 强验签 & HTTPS 强制**：客户端在加载云端下发驱动前强制校验服务端固定公钥的 ECDSA P-256 签名，并禁止非本地明文 HTTP 地址。
2. **多线程滑动防重放与内核稳定性加固**：加密通信层升级为 64 位滑动防重放窗口，支持业务程序多线程并发调用；修复进程退出清理路径的栈安全问题。
3. **临时组件自动清理与重启兜底**：初始化鉴权成功后自动卸载并清理临时加载组件；若文件被占用自动调用 `MoveFileExW(MOVEFILE_DELAY_UNTIL_REBOOT)`。
4. **清理与查询接口**：
   - `ULONG CvmSdkCleanupResidue(VOID);`：主动清理历史残留服务与 `%TEMP%` 临时文件（不影响运行中的 `DEV_TAO_VM`），返回本次处理数量。
   - `ULONG CvmGetAuxServiceName(LPWSTR OutBuf, ULONG MaxChars);`：查询当前临时加载服务名；清理完成后返回 `0` 且 `OutBuf` 为空字符串。

---

## v2.3.8 更新说明（自动隐身模式 + 失败精准诊断）

1. **默认随机化服务名（告别固定 `DEV_TAO_VM` 服务驻留）**：`CvmSdkInitialize` / `CvmSdkInitializeWithKey` / `CvmSdkInitializeAndWipeKey` 及易语言模块 `驱动.初始化` 在未指定 `ServiceName` 时，自动生成 10 位随机驱动服务名并在加载后粉碎临时 `.sys`；调用 `CvmSdkUnloadAndCleanup(&ctx, NULL)` 时自动匹配该随机服务名完成两阶段卸载与清理。
2. **默认自动内核模块断链隐藏**：鉴权解锁成功后自动执行一次 `CvmDriverStealthUnlink`（摘除 `PsLoadedModuleList`、擦除驱动对象特征与系统加载缓存痕迹），退出卸载前由驱动自动还原；如需关闭自动断链可于 `Config.Reserved` 传入 `CVM_SDK_FLAG_NO_AUTO_UNLINK`。
3. **兼容加载精准排错**：自动识别内核已运行的保护驱动（如 `EasyAntiCheat_EOS` / `BEDaisy` / `vgk` / `ACE`），并按阶段透传真实 `Win32` 错误码，不再误报内存完整性提示。

---

## v2.3.9 更新说明（零窗口 DWM 无痕绘制与 MPO 防遮挡）

1. **零窗口 EPT/NPT 隐身 DWM 合成绘制（一期）**：新增 [cvm_draw.h](include/cvm_draw.h) 与 [cvm_draw_proto.h](include/cvm_draw_proto.h)，通过内核匿名 Section（`PAGE_READONLY` 对端映射，0 命名内核对象、0 句柄残留）与 `dwm.exe` 内置 `.text` 跳板 + `dxgi.dll` CoW 拆分 / EPT R/X 视图分离，实现无需创建 `HWND` 窗口的 60Hz 桌面叠加绘制；写入帧过程完全零系统调用。
2. **MPO 防遮挡与脏矩形全帧输出**：自动拦截 `CheckMPO` / `CheckDirectFlip` 并在激活态强制 `PresentDWM` 全帧刷新及 `PresentMPO` 直接叠画，已实测兼容 `1920×1080` 无边框全屏与窗口化 `DXGI_SWAP_EFFECT_FLIP_DISCARD` 表面。
3. **绘制核心 API（均由 `cvm_sdk.h` 自动引入，`x64`/`x86` 双架构支持）**：
   - `CvmDrawInit(&ctx, targetPid, CVM_DRAW_BACKEND_AUTO, 0, &drawCtx)` / `CvmDrawShutdown(&drawCtx)`
   - `CvmDrawSetVisible(&drawCtx, TRUE/FALSE)` / `CvmDrawClear(&drawCtx)` / `CvmDrawGetScreenSize(&drawCtx, &w, &h)`
   - `CvmDrawBeginFrame(&drawCtx)` → `CvmDrawLine` / `CvmDrawRect` / `CvmDrawFilledRect` / `CvmDrawCircle` / `CvmDrawFilledCircle` / `CvmDrawFilledTriangle` / `CvmDrawTextW` / `CvmDrawTextA` → `CvmDrawEndFrame(&drawCtx)`
4. **头文件 UTF-8 BOM 零警告兼容**：全部发布头文件统一写入 UTF-8 BOM，未传 `/utf-8` 参数以 `/W4 /WX` 编译不再触发 `C4819`。

---

## v2.4.0 更新说明（Zero-VAD 深度隐身与 Ring-0 防截屏加固）

1. **Zero-VAD 载体隐身直推架构（0 新增内存区 / 0 模块列表增量）**：微渲染载荷直接复用 `dwm.exe` 既有模块（`D3D10Warp.dll`）段间隙映射，进程新增 `MEM_MAPPED`、`MEM_PRIVATE(EXEC)` 与加载模块计数全部保持 `0` 增量；帧图元通过载体 `.data` 零填充区无锁直推，每帧 `0` 系统调用。
2. **EPT Execute-Only CFG GFIDS + COM 堆虚表替换 + Stack SpoofCall**：完全不修改 `dxgi.dll` 代码页，结合 `FF 23` 栈帧欺骗与尾调用接管交换链，并新增 `CDXGIFactory`（`IDXGIFactoryDWM` / `IDXGIFactoryDWM2`）动态新建交换链自动挂接（兼容全屏、窗口化 `FLIP_DISCARD` 与 `DXGIOutputDuplication` 触发的新建 DDA 交换链）；`CvmDrawShutdown` 自动校验并安全恢复现存 COM 虚表指针。
3. **Ring-0 `dxgkrnl` 防截屏保护与 `CvmDrawSetAntiCapture`**：新增 `CvmDrawSetAntiCapture(&drawCtx, TRUE/FALSE)` 实时开关接口，协同内核捕获守卫阻断 GDI `BitBlt` 与 `DXGIOutputDuplication` / WGC 捕获通道读取叠加层（开启防截屏后截屏画面仅见原始背景，`CvmDrawShutdown` 自动解除；兼容诊断标志 `CVM_DRAW_FLAG_NO_ANTI_CAPTURE`）。

---

## v2.4.2 更新说明（修复 PatchGuard `0x109/0x19` 蓝屏 + 保留无痕擦除）

1. **彻底消除长驻 `CRITICAL_STRUCTURE_CORRUPTION (0x109, Arg4=0x19)` 蓝屏**：`CvmSdkInitialize` / `CvmSdkInitializeWithKey` / `CvmSdkInitializeAndWipeKey` 默认不再自动摘除 `PsLoadedModuleList`（保留随机服务名与落地即粉碎机制），避免长驻后触发 Windows PatchGuard 模块链表校验；如确需显式开启按需断链，可在 `Config.Reserved` 传入 `CVM_SDK_FLAG_AUTO_UNLINK`。
2. **新增独立只清痕迹模式 `CvmDriverStealthScrubTraces`**：驱动新增 `NV_MODULE_STEALTH_OP_SCRUB_TRACES`，初始化默认仅清理 `PiDDBCacheTable`、`CiHashBucket`、`MmUnloadedDrivers` 与 `WdFilter` 加载痕迹（并补全兼容辅助驱动卸载后的 `MmUnloadedDrivers` 清理），不触碰 `PsLoadedModuleList` 与 PE 头结构。

---

## v2.4.3 更新说明（修复复杂游戏进程注入 `0x1F` / `0x102` 超时）

1. **修复劫持失败后跳过 Special User APC 兜底的缺陷**：`CvmDllInjectMemoryDefault` / `CvmDllInjectMemoryMax` / `CvmDllLoadStealthMax` 在遇到线程劫持返回 `ERROR_GEN_FAILURE` / `ERROR_NOT_SUPPORTED` 或保护线程阻塞时（只要进程存活且未执行残留桩），不再提前中断并直接返回 `0x1F`，而是自动无损切换到 Special User APC；并将 APC 多线程候选轮询池从 `6` 条扩充至 `16` 条（`150ms` 轮转），单条派发失败不再覆写全局状态。
2. **修复 `AutoDeps` 重复 5 秒阻塞问题**：`api-ms-win-*` / `ext-ms-win-*` 优先匹配目标进程已加载宿主模块（`ucrtbase` / `kernelbase` / `kernel32` / `ntdll` 等），并增加缺失依赖失败缓存与 `2s` 快速超时上限，消除加载阶段动辄额外增加 6~15 秒的无效等待。
3. **`CvmDllLoadWithDriver` 升级多线程 APC 兜底**：使用原子认领（至多执行一次 `LoadLibraryW`）与 `CancelFlag` 保护的 `CvmpBuildApcLoadStub` 轮询最多 16 条候选线程，避免死等单条阻塞线程返回 `0x102`。
