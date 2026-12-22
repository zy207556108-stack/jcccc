#pragma once

#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CVM_COOP_MAX_DATA 4096u
#define CVM_COOP_MAX_FUNCTIONS 64u
#define CVM_COOP_MAX_TIMEOUT_MS 30000u

typedef struct CVM_COOP_SERVER CVM_COOP_SERVER;

typedef DWORD (CALLBACK *CVM_COOP_FUNCTION)(
    const void* Input, DWORD InputSize, void* Output, DWORD OutputCapacity,
    DWORD* OutputSize, void* Context);

typedef struct CVM_COOP_REGISTRATION
{
    DWORD FunctionId;
    CVM_COOP_FUNCTION Function;
    void* Context;
} CVM_COOP_REGISTRATION;

typedef struct CVM_COOP_WINDOW_STATUS
{
    DWORD Enabled;
    DWORD WindowCount;
    DWORD ProtectedCount;
    DWORD FailedCount;
    DWORD FirstError;
} CVM_COOP_WINDOW_STATUS;

DWORD CvmCoopStart(const CVM_COOP_REGISTRATION* Functions, DWORD Count, _Inout_ CVM_COOP_SERVER** Server);
DWORD CvmCoopPump(CVM_COOP_SERVER* Server);
DWORD CvmCoopStop(CVM_COOP_SERVER** Server);
DWORD CvmProtectWindowsByPid(DWORD ProcessId, BOOL Enable, DWORD TimeoutMs, CVM_COOP_WINDOW_STATUS* Status);
DWORD CvmQueryWindowProtection(DWORD ProcessId, DWORD TimeoutMs, CVM_COOP_WINDOW_STATUS* Status);
DWORD CvmCallRegisteredFunction(DWORD ProcessId, DWORD FunctionId,
    const void* Input, DWORD InputSize, void* Output, DWORD OutputCapacity,
    DWORD* OutputSize, DWORD* FunctionStatus, DWORD TimeoutMs);

#ifdef __cplusplus
}
#endif
