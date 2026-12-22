#ifndef _CVM_SDK_H_
#define _CVM_SDK_H_

/*
  ============================================================================
  DEV_TAO_VM SDK 一体化接入头文件 (cvm_sdk.h)
  ============================================================================
  适用平台 : Windows 10 / Windows 11 x64
  编译运行库: Release|x64 请使用 /MT（静态运行库）；Debug|x64 请使用 /MDd

  封装特性 :
    1. 驱动采用「鉴权后云端加密下发 + 内存 GCM 解密 + 即用即毁」模式（静态 .lib 不内嵌主驱动，
       集成方无需携带外部 .sys 文件，也无需目标机开启测试签名；需系统关闭 HVCI 内存完整性）。
    2. 初始化仅需传入「32 位驱动 API Key」即可一步完成：
       卡密云端鉴权 -> ECDSA P-256 验签 + ECDH+AES-GCM 拉取驱动 -> 兼容加载与立即粉碎磁盘残留 ->
       ECDSA P-256 验签与 ECDH 加密通信信道建立 -> 云端 PDB 偏移同步 -> 用户态内存抹除卡密。
    3. 初始化完成后，主驱动成功鉴权后会实时卸载临时兼容加载组件、删除辅助服务项并粉碎其
       %TEMP% 临时文件（若遇极端占用会自动写入 MoveFileExW(MOVEFILE_DELAY_UNTIL_REBOOT) 兜底）；
       v2.3.2+ 临时文件统一释放到系统 %TEMP% 目录，不再生成固定特征子目录。
    4. 嵌套虚拟化（Intel VT-x / AMD SVM）随驱动加载默认强制开启，无需在 SDK 中单独开关，
       可通过 CvmGetVirtCapability / CvmGetNestedDiag 查询实时支持与遥测状态。

  最简接入示例（仅需 10 行）:
    #include "cvm_sdk.h"

    CVM_CONTEXT ctx = { 0 };
    CVM_AUTH_INFO auth = { 0 };
    if (CvmSdkInitializeWithKey(&ctx, "你的32位驱动API_Key", &auth) != CVM_SUCCESS) {
        char err[512] = { 0 };
        CvmSdkGetLastError(err, sizeof(err));
        printf("初始化失败: %s\n", err);
        return -1;
    }

    // 绑定目标 PID 后即可读写内存 / EPT Hook / 窗口隐蔽保护 / 键鼠模拟 / 隐蔽注入
    CvmMemSetProcess(&ctx, targetPid);
    // ...
    CvmSdkShutdown(&ctx, NULL, TRUE); // 退出时两阶段安全卸载并清理服务
  ============================================================================
*/

#include "cvm_client.h"
#include "cvm_dll.h"
#include "cvm_draw.h"
#include "cvm_cooperative.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "user32.lib")

#ifdef __cplusplus
extern "C" {
#endif

#define CVM_SDK_DEFAULT_AUTH_URL     ""
#define CVM_SDK_DEFAULT_SERVICE_NAME L""

typedef struct _CVM_SDK_CONFIG
{
    ULONG   StructSize;               // 传 sizeof(CVM_SDK_CONFIG) 或 0
    LPCSTR  ServerUrl;                // 授权服务器地址；传 NULL 或空串使用内置默认授权地址
    LPCSTR  DriverKey;                // 必填：32 位驱动卡密 / API Key
    LPCSTR  Username;                 // 可选：仅当同时传 RechargeCardCode 充值卡密时必填
    LPCSTR  RechargeCardCode;         // 可选：充值卡密；非空时先核销充点，再执行解锁
    LPCWSTR ServiceName;              // 可选：驱动服务名；传 NULL 自动生成随机隐蔽服务名（退出时自动匹配卸载）
    LPCWSTR DriverSysPath;            // 可选：外部 .sys 路径；传 NULL 自动使用云端下发载荷
    BOOL    ForceCompatLoad;          // FALSE=优先正常加载,遇签名拦截自动走内置兼容通道；TRUE=直接走兼容通道
    BOOL    WipeTempDriverAfterLoad;  // TRUE=加载入内核后立即清理临时释放文件（推荐 TRUE）
    BOOL    AutoStopOnExpiry;         // TRUE=24h 租约到期自动触发两阶段安全卸载
    ULONG   Reserved;                 // 保留置 0（默认清理加载缓存痕迹但不摘除 PsLoadedModuleList，避免 PatchGuard 0x109；传 CVM_SDK_FLAG_AUTO_UNLINK 才自动断链）
} CVM_SDK_CONFIG, *PCVM_SDK_CONFIG;

#define CVM_SDK_FLAG_NO_AUTO_UNLINK 0x00000001u
#define CVM_SDK_FLAG_AUTO_UNLINK    0x00000002u

static inline VOID CvmSdkDefaultConfig(PCVM_SDK_CONFIG Config, LPCSTR DriverKey)
{
    if (!Config) return;
    ZeroMemory(Config, sizeof(*Config));
    Config->StructSize = sizeof(*Config);
    Config->ServerUrl = NULL;
    Config->DriverKey = DriverKey;
    Config->ServiceName = NULL;
    Config->DriverSysPath = NULL;
    Config->ForceCompatLoad = FALSE;
    Config->WipeTempDriverAfterLoad = TRUE;
    Config->AutoStopOnExpiry = TRUE;
}

/*
  完整参数初始化：
    支持自定义 ServerUrl / RechargeCardCode / ServiceName / 外部 .sys。
*/
CVM_STATUS CvmSdkInitialize(
    PCVM_CONTEXT OutContext,
    const CVM_SDK_CONFIG* Config,
    PCVM_AUTH_INFO OutAuthInfo);

/*
  最简卡密初始化（推荐）：
    使用默认授权服务器：鉴权卡密后从云端加密拉取驱动并兼容加载，卡密与临时文件不落地。
    只需传入 32 位 DriverKey 即可。
*/
CVM_STATUS CvmSdkInitializeWithKey(
    PCVM_CONTEXT OutContext,
    LPCSTR DriverKey,
    PCVM_AUTH_INFO OutAuthInfo);

/*
  卡密内存抹除版初始化（高隐蔽推荐）：
    接受可写栈/堆缓冲区 MutableDriverKey，初始化完成或失败返回前自动使用 SecureZeroMemory 清零该缓冲区。
*/
CVM_STATUS CvmSdkInitializeAndWipeKey(
    PCVM_CONTEXT OutContext,
    LPSTR MutableDriverKey,
    PCVM_AUTH_INFO OutAuthInfo);

/*
  退出清理：
    UnloadDriver = FALSE : 仅关闭客户端会话句柄（保持驱动驻留以便下次秒连）；
    UnloadDriver = TRUE  : 执行两阶段安全卸载（自动还原 EPT/回调/窗口钩子后卸载驱动并删除服务）。
*/
DWORD CvmSdkShutdown(
    PCVM_CONTEXT Context,
    LPCWSTR ServiceName,
    BOOL UnloadDriver);

/*
  仅关闭当前进程会话句柄（保持驱动驻留后台，便于下次秒连）。
*/
static inline DWORD CvmSdkDisconnect(PCVM_CONTEXT Context)
{
    return CvmSdkShutdown(Context, NULL, FALSE);
}

/*
  两阶段安全卸载驱动、删除服务并清理临时文件（ServiceName 传 NULL 时自动匹配初始化使用的随机/默认服务名）。
*/
static inline DWORD CvmSdkUnloadAndCleanup(PCVM_CONTEXT Context, LPCWSTR ServiceName)
{
    return CvmSdkShutdown(Context, ServiceName, TRUE);
}

/*
  获取最近一次 SDK 初始化/卸载失败的详细原因（UTF-8）。
*/
ULONG CvmSdkGetLastError(LPSTR OutBuf, ULONG BufLen);

/*
  返回当前 .lib 内置静态驱动的字节大小（纯云下发模式下为 0，由服务端动态加密下发）。
*/
ULONG CvmSdkGetEmbeddedDriverSize(VOID);

/*
  主动清理历史/残留驱动服务及临时 .sys 文件（同时兼容清理 %TEMP%\DEV_TAO_VM_Test 与 %TEMP%\<8位随机名>.sys）：
  - 若文件仍被占用，会自动调用 MoveFileExW(MOVEFILE_DELAY_UNTIL_REBOOT) 保证重启后彻底删除；
  - 不会误删正在正常运行的 DEV_TAO_VM 服务；
  - 返回本次处理/标记清理的项目数量。
*/
ULONG CvmSdkCleanupResidue(VOID);

/*
  查询当前或最近一次兼容加载所使用的临时辅助服务名（若已实时卸载删除，则返回 0 且 OutBuf 置空）。
*/
ULONG CvmGetAuxServiceName(LPWSTR OutBuf, ULONG MaxChars);

#ifdef __cplusplus
}
#endif

#endif // _CVM_SDK_H_
