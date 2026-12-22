#pragma once

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CVM_DLL_MAX_TIMEOUT_MS 30000u

#define CVM_DLL_APC_AUTO    0x00000000u
#define CVM_DLL_APC_SPECIAL 0x00000001u
#define CVM_DLL_APC_ALERT   0x00000002u
#define CVM_DLL_APC_KERNEL  0x00000004u

struct _CVM_CONTEXT;

typedef struct CVM_DLL_LOAD_TASK CVM_DLL_LOAD_TASK;

typedef struct CVM_DLL_LOAD_RESULT
{
    DWORD ProcessId;
    DWORD ThreadId;
    DWORD Completed;
    DWORD Status;
    DWORD ThreadExitCode;
    DWORD ModuleObserved;
    ULONGLONG ModuleBase;
} CVM_DLL_LOAD_RESULT;

DWORD CvmDllLoadStart(DWORD ProcessId, LPCWSTR AbsoluteDllPath, _Inout_ CVM_DLL_LOAD_TASK** Task);
DWORD CvmDllLoadApcStart(
    _In_opt_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD Flags,
    _Inout_ CVM_DLL_LOAD_TASK** Task);
DWORD CvmDllLoadWait(CVM_DLL_LOAD_TASK* Task, DWORD TimeoutMs, CVM_DLL_LOAD_RESULT* Result);
DWORD CvmDllLoadClose(_Inout_ CVM_DLL_LOAD_TASK** Task);
DWORD CvmDllLoad(DWORD ProcessId, LPCWSTR AbsoluteDllPath, DWORD TimeoutMs, _Out_opt_ CVM_DLL_LOAD_RESULT* Result);
DWORD CvmDllLoadApc(
    _In_opt_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD Flags,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result);
DWORD CvmDllLoadHijack(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result);
DWORD CvmDllLoadWithDriver(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result);
DWORD CvmDllUnload(DWORD ProcessId, ULONGLONG ModuleBase, DWORD TimeoutMs);

#define CVM_DLL_STEALTH_ERASE_HEADERS    0x00000001u
#define CVM_DLL_STEALTH_ZERO_STUB        0x00000002u
#define CVM_DLL_STEALTH_NO_AUTO_DEPS     0x00000004u
#define CVM_DLL_STEALTH_NO_EXCEPTION_REG 0x00000008u
#define CVM_DLL_STEALTH_SECTION_MAP      0x00000010u
#define CVM_DLL_STEALTH_NOISE_HEADERS    0x00000020u
#define CVM_DLL_STEALTH_THREAD_HIJACK    0x00000040u
#define CVM_DLL_STEALTH_SCRUB_ARTIFACTS  0x00000080u
#define CVM_DLL_STEALTH_EPT_CLOAK        0x00000100u
#define CVM_DLL_STEALTH_MODULE_STOMP     0x00000200u

typedef struct CVM_DLL_STEALTH_RESULT
{
    DWORD ProcessId;
    DWORD ThreadId;
    DWORD Status;
    DWORD DllMainReturn;
    ULONGLONG ImageBase;
    ULONG ImageSize;
    ULONG Reserved;
} CVM_DLL_STEALTH_RESULT;

DWORD CvmDllInjectMemory(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    _In_reads_bytes_(DllSize) const void* DllBuffer,
    ULONG DllSize,
    DWORD Flags,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result);

DWORD CvmDllLoadStealth(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD Flags,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result);

DWORD CvmDllInjectMemoryStomp(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    _In_reads_bytes_(DllSize) const void* DllBuffer,
    ULONG DllSize,
    _In_opt_ LPCWSTR TargetModuleName,
    DWORD Flags,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result);

DWORD CvmDllLoadStealthStomp(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    _In_opt_ LPCWSTR TargetModuleName,
    DWORD Flags,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result);

DWORD CvmDllUnloadStealth(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    ULONGLONG ImageBase,
    ULONG ImageSize,
    DWORD TimeoutMs);

// ============================================
// 独立模式拆分封装（免传 APC Flags / 隐蔽标志位掩码）
// ============================================
static inline DWORD CvmDllLoadApcAuto(
    _In_opt_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result)
{
    return CvmDllLoadApc(DriverContext, ProcessId, ThreadId, AbsoluteDllPath, CVM_DLL_APC_AUTO, TimeoutMs, Result);
}

static inline DWORD CvmDllLoadApcSpecial(
    _In_opt_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result)
{
    return CvmDllLoadApc(DriverContext, ProcessId, ThreadId, AbsoluteDllPath, CVM_DLL_APC_SPECIAL, TimeoutMs, Result);
}

static inline DWORD CvmDllLoadApcAlert(
    _In_opt_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result)
{
    return CvmDllLoadApc(DriverContext, ProcessId, ThreadId, AbsoluteDllPath, CVM_DLL_APC_ALERT, TimeoutMs, Result);
}

static inline DWORD CvmDllLoadApcKernel(
    _In_opt_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_LOAD_RESULT* Result)
{
    return CvmDllLoadApc(DriverContext, ProcessId, ThreadId, AbsoluteDllPath, CVM_DLL_APC_KERNEL, TimeoutMs, Result);
}

#define CVM_DLL_STEALTH_DEFAULT_FLAGS \
    (CVM_DLL_STEALTH_ERASE_HEADERS | CVM_DLL_STEALTH_ZERO_STUB | \
     CVM_DLL_STEALTH_SECTION_MAP | CVM_DLL_STEALTH_THREAD_HIJACK | \
     CVM_DLL_STEALTH_SCRUB_ARTIFACTS)

#define CVM_DLL_STEALTH_MAX_FLAGS \
    (CVM_DLL_STEALTH_NOISE_HEADERS | CVM_DLL_STEALTH_ZERO_STUB | \
     CVM_DLL_STEALTH_SECTION_MAP | CVM_DLL_STEALTH_THREAD_HIJACK | \
     CVM_DLL_STEALTH_SCRUB_ARTIFACTS | CVM_DLL_STEALTH_EPT_CLOAK | \
     CVM_DLL_STEALTH_NO_EXCEPTION_REG)

#define CVM_DLL_STEALTH_SVM_MAX_FLAGS \
    (CVM_DLL_STEALTH_MAX_FLAGS | CVM_DLL_STEALTH_MODULE_STOMP)

static inline DWORD CvmDllInjectMemoryDefault(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    _In_reads_bytes_(DllSize) const void* DllBuffer,
    ULONG DllSize,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result)
{
    return CvmDllInjectMemory(
        DriverContext, ProcessId, ThreadId, DllBuffer, DllSize,
        CVM_DLL_STEALTH_DEFAULT_FLAGS, TimeoutMs, Result);
}

static inline DWORD CvmDllLoadStealthDefault(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result)
{
    return CvmDllLoadStealth(
        DriverContext, ProcessId, ThreadId, AbsoluteDllPath,
        CVM_DLL_STEALTH_DEFAULT_FLAGS, TimeoutMs, Result);
}

static inline DWORD CvmDllInjectMemoryMax(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    _In_reads_bytes_(DllSize) const void* DllBuffer,
    ULONG DllSize,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result)
{
    return CvmDllInjectMemory(
        DriverContext, ProcessId, ThreadId, DllBuffer, DllSize,
        CVM_DLL_STEALTH_MAX_FLAGS, TimeoutMs, Result);
}

static inline DWORD CvmDllLoadStealthMax(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result)
{
    return CvmDllLoadStealth(
        DriverContext, ProcessId, ThreadId, AbsoluteDllPath,
        CVM_DLL_STEALTH_MAX_FLAGS, TimeoutMs, Result);
}

static inline DWORD CvmDllInjectMemorySvm(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    _In_reads_bytes_(DllSize) const void* DllBuffer,
    ULONG DllSize,
    _In_opt_ LPCWSTR TargetModuleName,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result)
{
    return CvmDllInjectMemoryStomp(
        DriverContext, ProcessId, ThreadId, DllBuffer, DllSize,
        TargetModuleName, CVM_DLL_STEALTH_SVM_MAX_FLAGS, TimeoutMs, Result);
}

static inline DWORD CvmDllLoadStealthSvm(
    _In_ struct _CVM_CONTEXT* DriverContext,
    DWORD ProcessId,
    DWORD ThreadId,
    LPCWSTR AbsoluteDllPath,
    _In_opt_ LPCWSTR TargetModuleName,
    DWORD TimeoutMs,
    _Out_opt_ CVM_DLL_STEALTH_RESULT* Result)
{
    return CvmDllLoadStealthStomp(
        DriverContext, ProcessId, ThreadId, AbsoluteDllPath,
        TargetModuleName, CVM_DLL_STEALTH_SVM_MAX_FLAGS, TimeoutMs, Result);
}

#ifdef __cplusplus
}
#endif
