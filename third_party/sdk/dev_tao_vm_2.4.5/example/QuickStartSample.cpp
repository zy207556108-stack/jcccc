/*
  DEV_TAO_VM SDK 对接极简示例 (QuickStartSample.cpp)
  ============================================================================
  特点:
    1. 驱动采用服务端鉴权后 ECDH+AES-256-GCM 云端加密下发，DEV_TAO_CLIENT_LIB.lib 不内嵌 .sys 字节
    2. 无需手动开启 Windows 测试签名（关闭 HVCI 内存完整性下自动通过兼容通道加载并粉碎残余）
    3. 初始化支持栈上自擦除卡密缓冲（CvmSdkInitializeAndWipeKey），初始化完成后卡密与临时文件不落地

  VS / 命令行编译示例 (Release x64, /MT):
    cl.exe /nologo /TP /EHsc /W4 /O2 /MT /utf-8 ^
      /I "..\include" QuickStartSample.cpp ^
      /link "..\lib\DEV_TAO_CLIENT_LIB.lib" advapi32.lib winhttp.lib bcrypt.lib

  运行示例（需管理员权限；正式集成建议改用 CVM_OBF_A("dtv_...") 编译期混淆传入，勿放命令行）:
    QuickStartSample.exe <你的驱动卡密 dtv_...> [可选:目标PID] [--unload]
*/

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cvm_sdk.h"
#include "cvm_obf_str.h"

int main(int argc, char* argv[])
{
    SetConsoleOutputCP(CP_UTF8);

    if (argc < 2 || !argv[1] || !*argv[1])
    {
        printf("用法: %s <驱动卡密 dtv_...> [目标PID(默认读取当前进程)] [--unload]\n",
            argc > 0 ? argv[0] : "QuickStartSample.exe");
        return 1;
    }

    char keyBuf[160] = { 0 };
    strncpy_s(keyBuf, sizeof(keyBuf), argv[1], _TRUNCATE);
    SecureZeroMemory(argv[1], strlen(argv[1])); // 立即清零命令行入参，减少进程内存残留

    DWORD targetPid = GetCurrentProcessId();
    bool unloadOnExit = false;
    for (int i = 2; i < argc; ++i)
    {
        if (_stricmp(argv[i], "--unload") == 0)
            unloadOnExit = true;
        else
        {
            DWORD parsed = strtoul(argv[i], nullptr, 10);
            if (parsed > 0) targetPid = parsed;
        }
    }

    printf("[1] 云下发模式检查: 本地静态内嵌主驱动=%lu 字节 (0=纯云下发)\n",
        static_cast<unsigned long>(CvmSdkGetEmbeddedDriverSize()));

    // 1. 一键初始化（鉴权卡密 -> ECDH+AES-GCM 拉取加密驱动 -> 加载并清理 -> 24h 鉴权与 PDB 同步 -> 自动抹除 keyBuf）
    CVM_CONTEXT ctx = { 0 };
    CVM_AUTH_INFO auth = { 0 };
    CVM_STATUS st = CvmSdkInitializeAndWipeKey(&ctx, keyBuf, &auth);
    SecureZeroMemory(keyBuf, sizeof(keyBuf));
    if (st != CVM_SUCCESS)
    {
        char err[1024] = { 0 };
        CvmSdkGetLastError(err, sizeof(err));
        printf("[FAIL] CvmSdkInitializeAndWipeKey 失败 (%s): %s\n", CvmStatusToString(st), err);
        return 2;
    }

    printf("[PASS] SDK 初始化并解锁成功! 余额=%lu 扣点=%lu 剩余=%lus UID_OFF=0x%lX\n",
        static_cast<unsigned long>(auth.BalancePoints),
        static_cast<unsigned long>(auth.Deducted),
        static_cast<unsigned long>(auth.RemainingSeconds),
        static_cast<unsigned long>(auth.OffsetUniqueProcessId));

    // 2. 环境与虚拟化能力自检
    ULONG ver = 0, cap = 0;
    BOOL hvRun = FALSE;
    char vendor[64] = { 0 };
    CvmGetVersion(&ctx, &ver);
    CvmGetVirtCapability(&ctx, &cap);
    CvmIsHypervisorRunning(&ctx, &hvRun);
    CvmGetCpuVendor(&ctx, vendor, sizeof(vendor), nullptr);
    printf("[INFO] 驱动版本=0x%lX | VirtCap=0x%lX | HvRunning=%d | CPU=%s\n",
        static_cast<unsigned long>(ver), static_cast<unsigned long>(cap), (int)hvRun, vendor);

    // 3. 绑定目标进程并获取进程信息 / 读内存示例
    CVM_STATUS sBind = CvmMemSetProcess(&ctx, targetPid);
    if (sBind == CVM_SUCCESS)
    {
        CVM_PROCESS_INFO pinfo = { 0 };
        CvmProcGetInfo(&ctx, &pinfo);
        printf("[PASS] 已绑定 PID=%lu | CR3=0x%llX | PEB=0x%llX | Wow64=%lu\n",
            static_cast<unsigned long>(targetPid),
            static_cast<unsigned long long>(pinfo.Cr3),
            static_cast<unsigned long long>(pinfo.Peb),
            static_cast<unsigned long>(pinfo.Wow64));

        ULONGLONG ntdllBase = 0;
        if (CvmModuleGetBase(&ctx, L"ntdll.dll", &ntdllBase) == CVM_SUCCESS)
        {
            WORD mz = 0;
            CvmMemReadVirtual(&ctx, ntdllBase, &mz, sizeof(mz));
            printf("[PASS] ntdll.dll=0x%llX (MZ=0x%04X)\n",
                static_cast<unsigned long long>(ntdllBase), static_cast<unsigned>(mz));
        }

        // 4. 如为目标窗口进程，可开启 DWM 9 点 EPT 外置窗口隐蔽保护 / 查询:
        // CVM_WIN_PROTECT_STATUS wstat = { 0 };
        // CvmWindowProtectAdd(&ctx, targetPid, &wstat);
    }
    else
    {
        printf("[WARN] CvmMemSetProcess(%lu) 失败: %s\n",
            static_cast<unsigned long>(targetPid), CvmStatusToString(sBind));
    }

    // 5. 检查辅助服务状态与退出清理（--unload 时自动还原全部内核钩子、清理辅助驱动/主驱动与临时文件）
    WCHAR auxName[128] = { 0 };
    ULONG auxLen = CvmGetAuxServiceName(auxName, static_cast<ULONG>(_countof(auxName)));
    printf("[INFO] AuxService=%ls (len=%lu, 0表示已实时卸载删除)\n",
        auxLen ? auxName : L"(none)", static_cast<unsigned long>(auxLen));

    DWORD shutErr = unloadOnExit
        ? CvmSdkUnloadAndCleanup(&ctx, NULL)
        : CvmSdkDisconnect(&ctx);
    printf("[INFO] %s -> Win32=%lu\n",
        unloadOnExit ? "CvmSdkUnloadAndCleanup" : "CvmSdkDisconnect",
        static_cast<unsigned long>(shutErr));
    if (unloadOnExit)
    {
        ULONG resCnt = CvmSdkCleanupResidue();
        printf("[INFO] CvmSdkCleanupResidue -> extraCleaned=%lu\n", static_cast<unsigned long>(resCnt));
    }
    return 0;
}
