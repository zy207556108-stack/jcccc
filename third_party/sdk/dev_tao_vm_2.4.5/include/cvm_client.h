/*
  DEV_TAO_CLIENT_LIB - 用户模式客户端库

  本头文件是 DEV_TAO_VM 用户模式客户端库的公开 API。
  调用方仅需 #include "cvm_client.h" 并链接 DEV_TAO_CLIENT_LIB.lib。

  库本身不做任何标准输出 / 控制台打印,调用方按需自行打印。

  文件位置: /DEV_TAO_CLIENT_LIB/include/cvm_client.h
*/

#ifndef _CVM_CLIENT_H_
#define _CVM_CLIENT_H_

#include <windows.h>
#include "cvm_cooperative.h"
#include "cvm_dll.h"

#ifdef __cplusplus
extern "C" {
#endif

// ============================================
// 状态码
// ============================================
#define CVM_SUCCESS                 0
#define CVM_UNSUCCESSFUL            0xC0000000
#define CVM_INSUFFICIENT_RESOURCES  0xC0000001
#define CVM_NOT_IMPLEMENTED         0xC0000002
#define CVM_UNKNOWN_PROCESSOR       0xC0000003
#define CVM_INVALID_PARAMETER       0xC0000004
#define CVM_HYPERVISION_ABSENT      0xC0000005
#define CVM_NOT_FOUND               0xC0000006
#define CVM_BUSY                    0xC0000007

typedef ULONG32 CVM_STATUS;

// ============================================
// 与 DRIVER 端约定的注册表通讯协议
// 注:Magic / opcode 数值与 DEV_TAO_VM_DRIVER/regcomm.h 严格一致
// ============================================
#define CVM_COMM_MAGIC      0x4E564352
#define CVM_PAYLOAD_MAX     256
#define CVM_RESULT_MAX      64
#define CVM_MAX_VIRTUAL_TRANSFER (8u * 1024u * 1024u)


// ============================================
// Opcode(与 DRIVER 端 NV_OP_* 数值一致)
// ============================================
#define CVM_OP_VERSION              0x810
#define CVM_OP_CPU_VENDOR           0x811
#define CVM_OP_CPU_NAME             0x812
#define CVM_OP_VIRT_CAPABILITY      0x814
#define CVM_OP_VIRT_ENABLED         0x815
#define CVM_OP_HYPERVISOR_RUNNING   0x816
#define CVM_OP_NESTED_DIAG          0x817
#define CVM_OP_NESTED_DIAG_PRE      0x818
#define CVM_OP_NESTED_DIAG_SERIAL   0x819

#define CVM_OP_MEM_SET_PROCESS      0x831
#define CVM_OP_MEM_READ_VIRTUAL     0x832
#define CVM_OP_MEM_WRITE_VIRTUAL    0x833
#define CVM_OP_MEM_READ_PHYSICAL    0x834
#define CVM_OP_MEM_WRITE_PHYSICAL   0x835
#define CVM_OP_PROC_ENUMERATE       0x836
#define CVM_OP_PROC_GET_INFO        0x837
#define CVM_OP_MEM_WRITE_HIDDEN     0x839
#define CVM_OP_MEM_UNHIDE           0x83A
#define CVM_OP_MEM_UNHIDE_ALL       0x83B
#define CVM_OP_MEM_READ_HIDDEN      0x83C
#define CVM_OP_MEM_READ_PHYSICAL_SCATTER  0x83D
#define CVM_OP_MEM_WRITE_PHYSICAL_SCATTER 0x83E
#define CVM_OP_MEM_ALLOC_VIRTUAL          0x83F
#define CVM_OP_MEM_FREE_VIRTUAL           0x840
#define CVM_OP_PROC_PROTECT         0x841
#define CVM_OP_MEM_READ_VIRTUAL_SCATTER 0x842
#define CVM_OP_PROC_HIDE            0x843
#define CVM_OP_DLL_QUEUE_APC        0x844
#define CVM_OP_THREAD_HIJACK        0x845
#define CVM_OP_EPT_BP_SET           0x846
#define CVM_OP_EPT_BP_CLEAR         0x847
#define CVM_OP_EPT_BP_QUERY         0x848
#define CVM_OP_ENUM_THREADS         0x849
#define CVM_OP_MEM_PROTECT_VIRTUAL  0x84A
#define CVM_OP_INPUT_MOUSE          0x84B
#define CVM_OP_INPUT_KEYBOARD       0x84C
#define CVM_OP_INPUT_STATUS         0x84D
#define CVM_OP_DYN_SYM_QUERY        0x84E
#define CVM_OP_DYN_SYM_APPLY        0x84F
#define CVM_OP_DRIVER_MODULE_STEALTH 0x850
#define CVM_OP_FILE_FORCE_DELETE    0x851
#define CVM_OP_DRIVER_UNLOAD_PREPARE 0x852
#define CVM_OP_DRIVER_UNLOAD_STATUS  0x853
#define CVM_OP_DRIVER_UNLOAD_COMMIT  0x854
#define CVM_OP_WINDOW_PROTECT        0x855
#define CVM_OP_AUTH_GET_CHALLENGE    0x860
#define CVM_OP_AUTH_SUBMIT_GRANT     0x861
#define CVM_OP_AUTH_GET_STATUS       0x862
#define CVM_OP_AUTH_SECURE_CALL      0x863

#define CVM_AUTH_STATE_LOCKED        0u
#define CVM_AUTH_STATE_ACTIVE        1u
#define CVM_AUTH_STATE_EXPIRED       2u

#define CVM_DRIVER_UNLOAD_ACTIVE     0u
#define CVM_DRIVER_UNLOAD_PREPARING  1u
#define CVM_DRIVER_UNLOAD_PREPARED   2u
#define CVM_DRIVER_UNLOAD_FAILED     3u
#define CVM_DRIVER_UNLOAD_FINALIZING 4u
#define CVM_DRIVER_UNLOAD_COMMITTING 5u
#define CVM_DRIVER_UNLOAD_COMMITTED  6u

// ============================================
// 载荷与输出结构
// ============================================
#pragma pack(push, 1)

typedef struct _CVM_PHYS_SCATTER_ENTRY
{
    ULONG64 Address;
    ULONG   Size;
    ULONG   Status;
} CVM_PHYS_SCATTER_ENTRY, *PCVM_PHYS_SCATTER_ENTRY;

typedef struct _CVM_PHYS_SCATTER_PAYLOAD
{
    ULONG64 EntryBuffer;
    ULONG64 DataBuffer;
    ULONG   Count;
    ULONG   Reserved;
} CVM_PHYS_SCATTER_PAYLOAD, *PCVM_PHYS_SCATTER_PAYLOAD;

typedef struct _CVM_VIRT_SCATTER_ENTRY
{
    ULONG64 Address;
    ULONG   Size;
    ULONG   Status;
} CVM_VIRT_SCATTER_ENTRY, *PCVM_VIRT_SCATTER_ENTRY;

typedef struct _CVM_VIRT_SCATTER_PAYLOAD
{
    ULONG64 EntryBuffer;
    ULONG64 DataBuffer;
    ULONG   Count;
    ULONG   Reserved;
} CVM_VIRT_SCATTER_PAYLOAD, *PCVM_VIRT_SCATTER_PAYLOAD;

#define CVM_WIN_PROTECT_OP_ADD    0u
#define CVM_WIN_PROTECT_OP_REMOVE 1u
#define CVM_WIN_PROTECT_OP_CLEAR  2u
#define CVM_WIN_PROTECT_OP_QUERY  3u

typedef struct _CVM_WIN_PROTECT_PAYLOAD
{
    ULONG ProcessId;
    ULONG Operation;
} CVM_WIN_PROTECT_PAYLOAD, *PCVM_WIN_PROTECT_PAYLOAD;

typedef struct _CVM_WIN_PROTECT_STATUS
{
    ULONG Ready;
    ULONG HooksInstalled;
    ULONG HookMask;
    ULONG ProtectedCount;
    ULONG PendingGuiSession;
    ULONG SessionAttached;
} CVM_WIN_PROTECT_STATUS, *PCVM_WIN_PROTECT_STATUS;

typedef struct _CVM_MEM_PAYLOAD
{
    ULONG64 Address;
    ULONG64 Size;
    ULONG64 UserBuffer;
} CVM_MEM_PAYLOAD, *PCVM_MEM_PAYLOAD;

typedef struct _CVM_MEM_ALLOC_PAYLOAD
{
    ULONG64 AddressHint;
    ULONG64 Size;
    ULONG   Protect;
    ULONG   Reserved;
} CVM_MEM_ALLOC_PAYLOAD, *PCVM_MEM_ALLOC_PAYLOAD;

typedef struct _CVM_MEM_ALLOC_SHARED_PAYLOAD
{
    ULONG   PeerProcessId;
    ULONG   PeerProtect;
    ULONG64 Size;
} CVM_MEM_ALLOC_SHARED_PAYLOAD, *PCVM_MEM_ALLOC_SHARED_PAYLOAD;

typedef struct _CVM_MEM_ALLOC_SHARED_RESULT
{
    ULONG64 CallerBaseAddress;
    ULONG64 PeerBaseAddress;
} CVM_MEM_ALLOC_SHARED_RESULT, *PCVM_MEM_ALLOC_SHARED_RESULT;

typedef struct _CVM_MEM_FREE_PAYLOAD
{
    ULONG64 BaseAddress;
    ULONG64 Size;
    ULONG   FreeType;
    ULONG   Reserved;
} CVM_MEM_FREE_PAYLOAD, *PCVM_MEM_FREE_PAYLOAD;

typedef struct _CVM_MEM_PROTECT_PAYLOAD
{
    ULONG64 BaseAddress;
    ULONG64 Size;
    ULONG   NewProtect;
    ULONG   Reserved;
} CVM_MEM_PROTECT_PAYLOAD, *PCVM_MEM_PROTECT_PAYLOAD;

typedef struct _CVM_THREAD_ENTRY
{
    ULONG   ThreadId;
    ULONG   OwnerProcessId;
    ULONG   ThreadState;
    ULONG   WaitReason;
    ULONG64 StartAddress;
} CVM_THREAD_ENTRY, *PCVM_THREAD_ENTRY;

typedef struct _CVM_ENUM_THREAD_PAYLOAD
{
    ULONG   ProcessId;
    ULONG   BufferSize;
    ULONG64 UserBuffer;
} CVM_ENUM_THREAD_PAYLOAD, *PCVM_ENUM_THREAD_PAYLOAD;

typedef struct _CVM_ENUM_PROC_PAYLOAD
{
    ULONG64 UserBuffer;
    ULONG   BufferSize;
} CVM_ENUM_PROC_PAYLOAD, *PCVM_ENUM_PROC_PAYLOAD;

#define CVM_PROCESS_NAME_MAX    64

typedef struct _CVM_PROCESS_ENTRY
{
    ULONG ProcessId;
    ULONG ParentProcessId;
    CHAR  ImageName[CVM_PROCESS_NAME_MAX];
} CVM_PROCESS_ENTRY, *PCVM_PROCESS_ENTRY;

typedef struct _CVM_PROCESS_INFO
{
    ULONGLONG Peb;
    ULONGLONG Cr3;
    ULONG     Wow64;
    ULONG     ProcessId;
} CVM_PROCESS_INFO, *PCVM_PROCESS_INFO;

typedef struct _CVM_ENUM_PROCESSES_OUTPUT
{
    ULONG Count;
    ULONG Reserved;
    CVM_PROCESS_ENTRY Entries[1];
} CVM_ENUM_PROCESSES_OUTPUT, *PCVM_ENUM_PROCESSES_OUTPUT;

typedef struct _CVM_PROC_CTRL_PAYLOAD
{
    ULONG ProcessId;
    ULONG Type;
} CVM_PROC_CTRL_PAYLOAD, *PCVM_PROC_CTRL_PAYLOAD;

#define CVM_APC_FLAG_ALERT          0x00000001u
#define CVM_APC_FLAG_SPECIAL        0x00000002u

typedef struct _CVM_APC_QUEUE_PAYLOAD
{
    ULONG   ProcessId;
    ULONG   ThreadId;
    ULONG64 RoutineVA;
    ULONG64 ParameterVA;
    ULONG   Flags;
    ULONG   Reserved;
} CVM_APC_QUEUE_PAYLOAD, *PCVM_APC_QUEUE_PAYLOAD;

#define CVM_THREAD_HIJACK_FLAG_QUERY_ONLY 0x00000001u

typedef struct _CVM_THREAD_HIJACK_PAYLOAD
{
    ULONG   ProcessId;
    ULONG   ThreadId;
    ULONG64 NewRip;
    ULONG64 SaveOrigRipVA;
    ULONG64 ExpectedRip;
    ULONG   Flags;
    ULONG   Reserved;
} CVM_THREAD_HIJACK_PAYLOAD, *PCVM_THREAD_HIJACK_PAYLOAD;

typedef struct _CVM_THREAD_HIJACK_RESULT
{
    ULONG64 OrigRip;
    ULONG64 OrigRsp;
} CVM_THREAD_HIJACK_RESULT, *PCVM_THREAD_HIJACK_RESULT;

typedef struct _CVM_EPT_BP_SET_PAYLOAD
{
    ULONG64 TargetVA;
    ULONG   SingleStepCount;
    ULONG   Flags;
} CVM_EPT_BP_SET_PAYLOAD, *PCVM_EPT_BP_SET_PAYLOAD;

typedef struct _CVM_EPT_BP_CLEAR_PAYLOAD
{
    ULONG BpId;
    ULONG Reserved;
} CVM_EPT_BP_CLEAR_PAYLOAD, *PCVM_EPT_BP_CLEAR_PAYLOAD;

typedef struct _CVM_EPT_BP_QUERY_PAYLOAD
{
    ULONG   BpId;
    ULONG   BufferSize;
    ULONG64 OutBuffer;
} CVM_EPT_BP_QUERY_PAYLOAD, *PCVM_EPT_BP_QUERY_PAYLOAD;

typedef struct _CVM_EPT_BP_INFO
{
    ULONG   Active;
    ULONG   BpId;
    ULONG   HitCount;
    ULONG   StepCount;
    ULONG64 TargetVA;
    ULONG64 TargetGPA;
    ULONG64 LastRip;
    ULONG64 LastRflags;
    ULONG64 Rax;
    ULONG64 Rcx;
    ULONG64 Rdx;
    ULONG64 Rbx;
    ULONG64 Rsp;
    ULONG64 Rbp;
    ULONG64 Rsi;
    ULONG64 Rdi;
    ULONG64 R8;
    ULONG64 R9;
    ULONG64 R10;
    ULONG64 R11;
    ULONG64 StepTrace[16];
} CVM_EPT_BP_INFO, *PCVM_EPT_BP_INFO;

typedef struct _CVM_FORCE_DELETE_PAYLOAD
{
    ULONG PathBytes;
    CHAR  Path[240];
} CVM_FORCE_DELETE_PAYLOAD, *PCVM_FORCE_DELETE_PAYLOAD;

typedef struct _CVM_DRIVER_UNLOAD_STATUS
{
    ULONG State;
    LONG LastStatus;
    ULONG DriverUnloadEnabled;
} CVM_DRIVER_UNLOAD_STATUS, *PCVM_DRIVER_UNLOAD_STATUS;

typedef struct _CVM_NESTED_DIAG_INFO
{
    ULONG   VmxonCount;
    ULONG   VmptrldCount;
    ULONG   VmlaunchCount;
    ULONG   VmresumeCount;
    ULONG   Vmcs02EntryFailCount;
    ULONG   Vmcs01ResumeFailCount;
    ULONG   L2ExitCount;
    ULONG   L2EptViolationCount;
    ULONG   L2EptMapOkCount;
    ULONG   L2EptEscalateCount;
    ULONG   LastVmcs02Err;
    ULONG   LastVmcs01Err;
    ULONG   LastL2ExitReason;
    ULONG   LastL2QualLow;
    ULONG64 LastL2Rip;
} CVM_NESTED_DIAG_INFO, *PCVM_NESTED_DIAG_INFO;

typedef struct _CVM_NESTED_PRE_DIAG_INFO
{
    ULONG   Cr4VmxeSetCount;
    ULONG   Cr4VmxeClearCount;
    ULONG   RdmsrVmxCount;
    ULONG   RdmsrFeatCtlCount;
    ULONG   WrmsrFeatCtlCount;
    ULONG   VmxonEnterCount;
    ULONG   VmxonFailGpCount;
    ULONG   VmxonFailUdCount;
    ULONG   VmxonFailInvalidCount;
    ULONG   VmxonFailValidCount;
    ULONG   VmptrldFailCount;
    ULONG   LastVmxonFailTag;
    ULONG64 LastVmxonPa;
    ULONG64 LastCr4Written;
} CVM_NESTED_PRE_DIAG_INFO, *PCVM_NESTED_PRE_DIAG_INFO;

#define CVM_NESTED_SERIAL_CHUNK_DATA 48u

typedef struct _CVM_NESTED_SERIAL_CHUNK
{
    ULONG TotalWritten;
    ULONG Offset;
    ULONG ChunkLen;
    ULONG Reserved;
    UCHAR Data[CVM_NESTED_SERIAL_CHUNK_DATA];
} CVM_NESTED_SERIAL_CHUNK, *PCVM_NESTED_SERIAL_CHUNK;

typedef struct _CVM_INPUT_MOUSE_PAYLOAD
{
    LONG   DeltaX;
    LONG   DeltaY;
    USHORT ButtonFlags;
    USHORT ButtonData;
    USHORT Flags;
    USHORT Reserved;
    ULONG  ExtraInformation;
    ULONG  Reserved2;
} CVM_INPUT_MOUSE_PAYLOAD, *PCVM_INPUT_MOUSE_PAYLOAD;

typedef struct _CVM_INPUT_KEYBOARD_PAYLOAD
{
    USHORT MakeCode;
    USHORT Flags;
    ULONG  ExtraInformation;
} CVM_INPUT_KEYBOARD_PAYLOAD, *PCVM_INPUT_KEYBOARD_PAYLOAD;

typedef struct _CVM_INPUT_STATUS_INFO
{
    ULONG   MouseReady;
    ULONG   KeyboardReady;
    ULONG   MouseGadgetReady;
    ULONG   KeyboardGadgetReady;
    ULONG64 MouseDevice;
    ULONG64 KeyboardDevice;
    ULONG64 MouseCallback;
    ULONG64 KeyboardCallback;
    ULONG64 MouseTrampoline;
    ULONG64 KeyboardTrampoline;
} CVM_INPUT_STATUS_INFO, *PCVM_INPUT_STATUS_INFO;

#define CVM_DYN_SYM_ID_KE_REMOVE_APC       1u
#define CVM_DYN_SYM_ID_ZW_PROTECT_VM       2u
#define CVM_DYN_SYM_ID_PSP_TERMINATE_THRD  3u
#define CVM_DYN_SYM_ID_CUSTOM              4u
#define CVM_DYN_SYM_MAX_CLOUD_ENTRIES      12u

typedef struct _CVM_DYN_SYM_STATUS
{
    ULONG   NtTimeDateStamp;
    ULONG   NtSizeOfImage;
    ULONG   NtBuildNumber;
    ULONG   ExportResolvedMask;
    ULONG   AobResolvedMask;
    ULONG   CloudRvaMask;
    ULONG   ExportResolvedCount;
    ULONG   Reserved;
    ULONG64 NtoskrnlBase;
    ULONG64 ResolvedProtectVA;
    ULONG64 ResolvedRemoveApcVA;
    ULONG64 CustomCloudVA;
} CVM_DYN_SYM_STATUS, *PCVM_DYN_SYM_STATUS;


#define CVM_MODULE_STEALTH_QUERY        0u
#define CVM_MODULE_STEALTH_UNLINK       1u
#define CVM_MODULE_STEALTH_RELINK       2u
#define CVM_MODULE_STEALTH_SCRUB_TRACES 3u

typedef struct _CVM_MODULE_STEALTH_STATUS
{
    BOOLEAN   Unlinked;
    BOOLEAN   HasEntry;
    BOOLEAN   DriverSectionCleared;
    UCHAR     TraceScrubMask;
    ULONG     UnlinkCount;
    ULONG     RelinkCount;
    ULONG     Reserved2;
    ULONGLONG EntryPtr;
    ULONGLONG ImageBase;
} CVM_MODULE_STEALTH_STATUS, *PCVM_MODULE_STEALTH_STATUS;
#pragma pack(pop)

// ============================================
// 客户端上下文
// ============================================
typedef struct _CVM_CONTEXT
{
    BOOL  Connected;
    BOOL  MemReady;
    ULONG Version;
    ULONG VirtCapability;
    BOOL  VirtEnabled;
    ULONG TargetProcessId;
} CVM_CONTEXT, *PCVM_CONTEXT;


// ============================================
// 生命周期
// ============================================
CVM_STATUS CvmInit(PCVM_CONTEXT Context);
void       CvmCleanup(PCVM_CONTEXT Context);
CVM_STATUS CvmPrepareDriverUnload(PCVM_CONTEXT Context);
CVM_STATUS CvmGetDriverUnloadStatus(PCVM_CONTEXT Context, PCVM_DRIVER_UNLOAD_STATUS Status);
CVM_STATUS CvmCommitDriverUnload(PCVM_CONTEXT Context, PHANDLE CompletionThread);
DWORD      CvmWaitForDriverUnload(HANDLE CompletionThread, DWORD TimeoutMs, PLONG CompletionStatus);

// ============================================
// 信息查询(查询型 API,只回写出参,不打印)
// ============================================
CVM_STATUS CvmGetVersion        (PCVM_CONTEXT Context, PULONG Version);
CVM_STATUS CvmGetVirtCapability (PCVM_CONTEXT Context, PULONG Capability);
CVM_STATUS CvmIsVirtEnabled     (PCVM_CONTEXT Context, PBOOL Enabled);
CVM_STATUS CvmIsHypervisorRunning(PCVM_CONTEXT Context, PBOOL Running);
CVM_STATUS CvmGetNestedDiag     (PCVM_CONTEXT Context, PCVM_NESTED_DIAG_INFO Diag);
CVM_STATUS CvmGetNestedPreDiag  (PCVM_CONTEXT Context, PCVM_NESTED_PRE_DIAG_INFO PreDiag);
CVM_STATUS CvmGetNestedSerialChunk(PCVM_CONTEXT Context, ULONG Offset, PCVM_NESTED_SERIAL_CHUNK Chunk);
CVM_STATUS CvmGetNestedSerial   (PCVM_CONTEXT Context, ULONG Offset, PULONG NextOffset, PSTR Buffer, ULONG BufferSize, PULONG OutLen);
// 写出以 \0 结尾的字符串到 Buffer,通过 OutLen 返回有效字节数(不含 \0)
CVM_STATUS CvmGetCpuVendor      (PCVM_CONTEXT Context, PSTR Buffer, ULONG BufferSize, PULONG OutLen);
CVM_STATUS CvmGetCpuName        (PCVM_CONTEXT Context, PSTR Buffer, ULONG BufferSize, PULONG OutLen);

// ============================================
// 工具
// ============================================
const char* CvmStatusToString(CVM_STATUS Status);

// ============================================
// 内存操作(虚拟/物理/隐写)
// ============================================
#define CVM_MEM_ALLOC_FLAG_SECTION 0x00000001u

CVM_STATUS CvmMemSetProcess  (PCVM_CONTEXT Context, ULONG ProcessId);
CVM_STATUS CvmMemReadVirtual (PCVM_CONTEXT Context, ULONGLONG Address, PVOID Buffer, ULONG Size);
CVM_STATUS CvmMemWriteVirtual(PCVM_CONTEXT Context, ULONGLONG Address, PVOID Buffer, ULONG Size);
CVM_STATUS CvmMemAllocVirtual(PCVM_CONTEXT Context, ULONGLONG AddressHint, ULONG64 Size, ULONG Protect, PULONGLONG OutBaseAddress);
CVM_STATUS CvmMemAllocSection(PCVM_CONTEXT Context, ULONGLONG AddressHint, ULONG64 Size, ULONG Protect, PULONGLONG OutBaseAddress);
CVM_STATUS CvmMemAllocSharedPair(PCVM_CONTEXT Context, ULONG PeerProcessId, ULONG64 Size, ULONG PeerProtect, PULONGLONG OutCallerBase, PULONGLONG OutPeerBase);
CVM_STATUS CvmMemFreeVirtual (PCVM_CONTEXT Context, ULONGLONG BaseAddress, ULONG64 Size, ULONG FreeType);
CVM_STATUS CvmMemProtectVirtual(PCVM_CONTEXT Context, ULONGLONG BaseAddress, ULONG64 Size, ULONG NewProtect, PULONG OutOldProtect);
CVM_STATUS CvmMemReadPhysical (PCVM_CONTEXT Context, ULONGLONG PhysAddr, PVOID Buffer, ULONG Size);
CVM_STATUS CvmMemWritePhysical(PCVM_CONTEXT Context, ULONGLONG PhysAddr, PVOID Buffer, ULONG Size);
CVM_STATUS CvmMemReadPhysicalScatter(PCVM_CONTEXT Context, ULONG Count, PCVM_PHYS_SCATTER_ENTRY Entries, PVOID DataBuffer);
CVM_STATUS CvmMemWritePhysicalScatter(PCVM_CONTEXT Context, ULONG Count, PCVM_PHYS_SCATTER_ENTRY Entries, PVOID DataBuffer);
CVM_STATUS CvmMemReadVirtualScatter(PCVM_CONTEXT Context, ULONG Count, PCVM_VIRT_SCATTER_ENTRY Entries, PVOID DataBuffer);
CVM_STATUS CvmMemWriteHidden  (PCVM_CONTEXT Context, ULONGLONG Address, PVOID Buffer, ULONG Size);
CVM_STATUS CvmMemReadHidden  (PCVM_CONTEXT Context, ULONGLONG Address, PVOID Buffer, ULONG Size);
CVM_STATUS CvmMemUnhide      (PCVM_CONTEXT Context, ULONGLONG Address);
CVM_STATUS CvmMemUnhideAll   (PCVM_CONTEXT Context);

// ============================================
// 进程
// ============================================
CVM_STATUS CvmProcEnumerate(PCVM_CONTEXT Context, PCVM_PROCESS_ENTRY Buffer, ULONG MaxCount, PULONG ActualCount);
CVM_STATUS CvmThreadEnumerate(PCVM_CONTEXT Context, ULONG ProcessId, PCVM_THREAD_ENTRY Buffer, ULONG MaxCount, PULONG ActualCount);
CVM_STATUS CvmProcGetInfo  (PCVM_CONTEXT Context, PCVM_PROCESS_INFO Info);
#define CVM_PROC_PROTECT_SET_PRIMARY       0u
#define CVM_PROC_PROTECT_SET_WHITELIST     1u
#define CVM_PROC_PROTECT_CLEAR_ALL         2u
#define CVM_PROC_PROTECT_ADD               3u
#define CVM_PROC_PROTECT_ADD_WHITELIST     4u
#define CVM_PROC_PROTECT_REMOVE            5u
#define CVM_PROC_PROTECT_REMOVE_WHITELIST  6u

#define CVM_PROC_HIDE_ENABLE               0u
#define CVM_PROC_HIDE_DISABLE              1u

CVM_STATUS CvmProcProtect  (PCVM_CONTEXT Context, ULONG ProcessId, ULONG Type); // Type: 见 CVM_PROC_PROTECT_* 或使用下方拆分封装
CVM_STATUS CvmProcHide     (PCVM_CONTEXT Context, ULONG ProcessId, ULONG Type); // Type: 0=hide, 1=unhide (或使用 CvmProcHideEnable / CvmProcUnhide)
CVM_STATUS CvmFileForceDelete(PCVM_CONTEXT Context, LPCSTR Path);
CVM_STATUS CvmQueueUserApc(PCVM_CONTEXT Context, ULONG ProcessId, ULONG ThreadId, ULONGLONG RoutineVA, ULONGLONG ParameterVA, ULONG Flags);
CVM_STATUS CvmThreadHijack(
    PCVM_CONTEXT Context,
    ULONG ProcessId,
    ULONG ThreadId,
    ULONGLONG NewRip,
    ULONGLONG SaveOrigRipVA,
    ULONGLONG ExpectedRip,
    ULONG Flags,
    PCVM_THREAD_HIJACK_RESULT OutResult);

// ============================================
// 模块(基于 PEB → PEB_LDR_DATA → InMemoryOrderModuleList 遍历)
// 调用前需先 CvmMemSetProcess 选定目标进程
// ============================================
#define CVM_MODULE_NAME_MAX 260

typedef struct _CVM_MODULE_ENTRY
{
    ULONGLONG DllBase;
    ULONG     SizeOfImage;
    ULONG     Reserved;
    WCHAR     BaseDllName[CVM_MODULE_NAME_MAX];
} CVM_MODULE_ENTRY, *PCVM_MODULE_ENTRY;

CVM_STATUS CvmModuleGetBase(PCVM_CONTEXT Context, LPCWSTR ModuleName, PULONGLONG OutBase);
CVM_STATUS CvmModuleEnumerate(PCVM_CONTEXT Context, PCVM_MODULE_ENTRY Entries, ULONG MaxCount, PULONG ActualCount);
CVM_STATUS CvmModuleGetExport(PCVM_CONTEXT Context, ULONGLONG ModuleBase, LPCSTR ExportNameOrOrdinal, PULONGLONG OutAddress);

// ============================================
// EPT Hook（基于内存隐写的语义封装）
// ============================================
CVM_STATUS CvmHookSet   (PCVM_CONTEXT Context, ULONGLONG Address, PVOID Buffer, ULONG Size);
CVM_STATUS CvmHookRemove(PCVM_CONTEXT Context, ULONGLONG Address);
CVM_STATUS CvmEptBpSet(PCVM_CONTEXT Context, ULONGLONG TargetVA, ULONG SingleStepCount, PULONG OutBpId);
CVM_STATUS CvmEptBpClear(PCVM_CONTEXT Context, ULONG BpId);
typedef struct _CVM_EPT_BP_CTX
{
    ULONG64 Rax;
    ULONG64 Rcx;
    ULONG64 Rdx;
    ULONG64 Rbx;
    ULONG64 Rsp;
    ULONG64 Rbp;
    ULONG64 Rsi;
    ULONG64 Rdi;
    ULONG64 R8;
    ULONG64 R9;
    ULONG64 R10;
    ULONG64 R11;
    ULONG64 R12;
    ULONG64 R13;
    ULONG64 R14;
    ULONG64 R15;
    ULONG64 Rip;
    ULONG64 Rflags;
    ULONG64 TebBase;
    ULONG   BpId;
    ULONG   HitSeq;
} CVM_EPT_BP_CTX, *PCVM_EPT_BP_CTX;

typedef struct _CVM_EPT_BP_SET_CB_PAYLOAD
{
    ULONG64 TargetVA;
    ULONG   TimeoutMs;
    ULONG   Flags;
} CVM_EPT_BP_SET_CB_PAYLOAD, *PCVM_EPT_BP_SET_CB_PAYLOAD;

typedef struct _CVM_EPT_BP_WAIT_PAYLOAD
{
    ULONG   BpId;
    ULONG   WaitMs;
    ULONG   BufferSize;
    ULONG   Reserved;
    ULONG64 OutBuffer;
} CVM_EPT_BP_WAIT_PAYLOAD, *PCVM_EPT_BP_WAIT_PAYLOAD;

typedef struct _CVM_EPT_BP_RESUME_PAYLOAD
{
    ULONG          BpId;
    ULONG          Reserved;
    CVM_EPT_BP_CTX Ctx;
} CVM_EPT_BP_RESUME_PAYLOAD, *PCVM_EPT_BP_RESUME_PAYLOAD;

CVM_STATUS CvmEptBpQuery(PCVM_CONTEXT Context, ULONG BpId, PCVM_EPT_BP_INFO OutInfo);
CVM_STATUS CvmEptBpSetCallback(PCVM_CONTEXT Context, ULONGLONG TargetVA, ULONG TimeoutMs, PULONG OutBpId);
CVM_STATUS CvmEptBpWait(PCVM_CONTEXT Context, ULONG BpId, ULONG WaitMs, PCVM_EPT_BP_CTX OutCtx);
CVM_STATUS CvmEptBpResume(PCVM_CONTEXT Context, ULONG BpId, const CVM_EPT_BP_CTX* ModifiedCtx);

// ============================================
// 无痕内核输入模拟 (mouclass/kbdclass + 签名模块返回地址跳板)
// ============================================
#define CVM_INPUT_BTN_LEFT      0x0001u
#define CVM_INPUT_BTN_RIGHT     0x0002u
#define CVM_INPUT_BTN_MIDDLE    0x0004u
#define CVM_INPUT_BTN_X1        0x0008u
#define CVM_INPUT_BTN_X2        0x0010u

CVM_STATUS CvmInputQueryStatus(PCVM_CONTEXT Context, PCVM_INPUT_STATUS_INFO OutStatus);
CVM_STATUS CvmInputMouseMove(PCVM_CONTEXT Context, LONG X, LONG Y, BOOL Absolute);
CVM_STATUS CvmInputMouseButton(PCVM_CONTEXT Context, ULONG ButtonMask, BOOL Down);
CVM_STATUS CvmInputMouseClick(PCVM_CONTEXT Context, ULONG ButtonMask, ULONG HoldMs);
CVM_STATUS CvmInputMouseWheel(PCVM_CONTEXT Context, SHORT Delta, BOOL Horizontal);
CVM_STATUS CvmInputMouseMoveSmooth(PCVM_CONTEXT Context, LONG TargetX, LONG TargetY, ULONG Steps, ULONG DurationMs);
CVM_STATUS CvmInputKeyScan(PCVM_CONTEXT Context, USHORT ScanCode, BOOL Extended, BOOL Down);
CVM_STATUS CvmInputKeyVk(PCVM_CONTEXT Context, USHORT VirtualKey, BOOL Down);
CVM_STATUS CvmInputKeyClickVk(PCVM_CONTEXT Context, USHORT VirtualKey, ULONG HoldMs);

// ============================================
// 运行时动态符号解析与跨版本 RVA 重定位
// ============================================
CVM_STATUS CvmDynSymQueryStatus(PCVM_CONTEXT Context, PCVM_DYN_SYM_STATUS OutStatus);
CVM_STATUS CvmDriverModuleStealth(PCVM_CONTEXT Context, ULONG Operation, PCVM_MODULE_STEALTH_STATUS OutStatus);

// ============================================
// 独立语义拆分封装（免记 Type / Operation / BOOL 参数）
// ============================================
static inline CVM_STATUS CvmProcProtectEnable         (PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_SET_PRIMARY); }
static inline CVM_STATUS CvmProcProtectWhitelist      (PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_SET_WHITELIST); }
static inline CVM_STATUS CvmProcUnprotect             (PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_CLEAR_ALL); }
static inline CVM_STATUS CvmProcProtectAdd            (PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_ADD); }
static inline CVM_STATUS CvmProcProtectWhitelistAdd   (PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_ADD_WHITELIST); }
static inline CVM_STATUS CvmProcProtectRemove         (PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_REMOVE); }
static inline CVM_STATUS CvmProcProtectWhitelistRemove(PCVM_CONTEXT c, ULONG pid) { return CvmProcProtect(c, pid, CVM_PROC_PROTECT_REMOVE_WHITELIST); }

static inline CVM_STATUS CvmProcHideEnable(PCVM_CONTEXT c, ULONG pid) { return CvmProcHide(c, pid, CVM_PROC_HIDE_ENABLE); }
static inline CVM_STATUS CvmProcUnhide    (PCVM_CONTEXT c, ULONG pid) { return CvmProcHide(c, pid, CVM_PROC_HIDE_DISABLE); }

static inline CVM_STATUS CvmDriverStealthQuery      (PCVM_CONTEXT c, PCVM_MODULE_STEALTH_STATUS out) { return CvmDriverModuleStealth(c, CVM_MODULE_STEALTH_QUERY, out); }
static inline CVM_STATUS CvmDriverStealthUnlink     (PCVM_CONTEXT c, PCVM_MODULE_STEALTH_STATUS out) { return CvmDriverModuleStealth(c, CVM_MODULE_STEALTH_UNLINK, out); }
static inline CVM_STATUS CvmDriverStealthRelink     (PCVM_CONTEXT c, PCVM_MODULE_STEALTH_STATUS out) { return CvmDriverModuleStealth(c, CVM_MODULE_STEALTH_RELINK, out); }
static inline CVM_STATUS CvmDriverStealthScrubTraces(PCVM_CONTEXT c, PCVM_MODULE_STEALTH_STATUS out) { return CvmDriverModuleStealth(c, CVM_MODULE_STEALTH_SCRUB_TRACES, out); }

static inline CVM_STATUS CvmInputMouseMoveRel(PCVM_CONTEXT c, LONG dx, LONG dy)             { return CvmInputMouseMove(c, dx, dy, FALSE); }
static inline CVM_STATUS CvmInputMouseMoveAbs(PCVM_CONTEXT c, LONG x, LONG y)               { return CvmInputMouseMove(c, x, y, TRUE); }
static inline CVM_STATUS CvmInputMouseDown   (PCVM_CONTEXT c, ULONG buttonMask)             { return CvmInputMouseButton(c, buttonMask, TRUE); }
static inline CVM_STATUS CvmInputMouseUp     (PCVM_CONTEXT c, ULONG buttonMask)             { return CvmInputMouseButton(c, buttonMask, FALSE); }
static inline CVM_STATUS CvmInputMouseWheelV (PCVM_CONTEXT c, SHORT delta)                  { return CvmInputMouseWheel(c, delta, FALSE); }
static inline CVM_STATUS CvmInputMouseWheelH (PCVM_CONTEXT c, SHORT delta)                  { return CvmInputMouseWheel(c, delta, TRUE); }
static inline CVM_STATUS CvmInputKeyDownScan (PCVM_CONTEXT c, USHORT scanCode, BOOL ext)    { return CvmInputKeyScan(c, scanCode, ext, TRUE); }
static inline CVM_STATUS CvmInputKeyUpScan   (PCVM_CONTEXT c, USHORT scanCode, BOOL ext)    { return CvmInputKeyScan(c, scanCode, ext, FALSE); }
static inline CVM_STATUS CvmInputKeyDownVk   (PCVM_CONTEXT c, USHORT vk)                    { return CvmInputKeyVk(c, vk, TRUE); }
static inline CVM_STATUS CvmInputKeyUpVk     (PCVM_CONTEXT c, USHORT vk)                    { return CvmInputKeyVk(c, vk, FALSE); }

CVM_STATUS CvmWindowProtect(PCVM_CONTEXT Context, ULONG ProcessId, ULONG Operation, PCVM_WIN_PROTECT_STATUS OutStatus);
static inline CVM_STATUS CvmWindowProtectAdd   (PCVM_CONTEXT c, ULONG pid, PCVM_WIN_PROTECT_STATUS out) { return CvmWindowProtect(c, pid, CVM_WIN_PROTECT_OP_ADD, out); }
static inline CVM_STATUS CvmWindowProtectRemove(PCVM_CONTEXT c, ULONG pid, PCVM_WIN_PROTECT_STATUS out) { return CvmWindowProtect(c, pid, CVM_WIN_PROTECT_OP_REMOVE, out); }
static inline CVM_STATUS CvmWindowProtectClear (PCVM_CONTEXT c, PCVM_WIN_PROTECT_STATUS out)            { return CvmWindowProtect(c, 0, CVM_WIN_PROTECT_OP_CLEAR, out); }
static inline CVM_STATUS CvmWindowProtectQuery (PCVM_CONTEXT c, PCVM_WIN_PROTECT_STATUS out)            { return CvmWindowProtect(c, 0, CVM_WIN_PROTECT_OP_QUERY, out); }

typedef struct _CVM_AUTH_INFO
{
    ULONG     State;
    ULONG     RemainingSeconds;
    ULONG     AuthorizedSessions;
    ULONG     BalancePoints;
    ULONG     Deducted;
    ULONGLONG ExpiresAtUnix;
    ULONG     OffsetUniqueProcessId;
    ULONG     OffsetActiveProcessLinks;
    ULONG     OffsetDirectoryTableBase;
} CVM_AUTH_INFO, *PCVM_AUTH_INFO;

// 授权与云下发：卡密充值 / 纯 API Key 鉴权与自动拉起（支持 24 小时扣点与可选兼容用户名）/ 查询状态 / 到期安全停机
DWORD      CvmAuthRedeemCard(LPCSTR ServerUrl, LPCSTR Username, LPCSTR CardCode, PULONG OutBalancePoints, LPSTR OutApiKey, ULONG ApiKeyBufLen);
CVM_STATUS CvmAuthAuthorizeByKey(
    PCVM_CONTEXT Context,
    LPCSTR ServerUrl,
    LPCSTR ApiKey,
    LPCWSTR ServiceName,
    LPCWSTR DriverSysPath,
    BOOL AutoStopOnExpiry,
    PCVM_AUTH_INFO OutInfo);
CVM_STATUS CvmAuthLoginAndStart(
    PCVM_CONTEXT Context,
    LPCSTR ServerUrl,
    LPCSTR Username,
    LPCSTR ApiKey,
    LPCWSTR ServiceName,
    LPCWSTR DriverSysPath,
    BOOL AutoStopOnExpiry,
    PCVM_AUTH_INFO OutInfo);
CVM_STATUS CvmAuthGetStatus(PCVM_AUTH_INFO OutInfo);
ULONG      CvmAuthGetLastErrorDetail(LPSTR OutBuf, ULONG BufLen);
void       CvmAuthDisconnect(PCVM_CONTEXT Context);
DWORD      CvmAuthStopDriver(PCVM_CONTEXT Context, LPCWSTR ServiceName);
DWORD      CvmAuthInstallBootStart(LPCWSTR ServiceName, LPCWSTR DriverSysPath);
DWORD      CvmAuthUninstallBootStart(LPCWSTR ServiceName, BOOL DeleteServiceFlag);

#ifdef CVM_INTERNAL_TOOLS
typedef struct _CVM_DSE_PROBE_INFO
{
    ULONG   CodeIntegrityOptions;
    ULONG   TestSigningEnabled;
    ULONG   HvciActive;
    ULONG64 CiKernelBase;
    ULONG   CiInitializeRva;
    ULONG   CipInitializeRva;
    ULONG   CiOptionsRva;
    ULONG64 CiOptionsVa;
    ULONG   DeviceOpened;
    ULONG   KernelReadOk;
    ULONG64 KernelReadQword;
    ULONG   ReadLooksValid;
} CVM_DSE_PROBE_INFO, *PCVM_DSE_PROBE_INFO;

BOOL       CvmDseProbe(PCVM_DSE_PROBE_INFO OutInfo, LPWSTR OutErr, ULONG ErrChars);
BOOL       CvmDseStartDriverService(
    LPCWSTR ServiceName,
    LPCWSTR DriverSysPath,
    BOOL ForceDse,
    BOOL WipeDiskAfterLoad,
    LPWSTR OutDetail,
    ULONG DetailChars);
BOOL       CvmDseStartDriverServiceTrackAux(
    LPCWSTR ServiceName,
    LPCWSTR DriverSysPath,
    BOOL ForceDse,
    BOOL WipeDiskAfterLoad,
    LPWSTR OutDetail,
    ULONG DetailChars,
    LPWSTR OutAuxServiceName,
    ULONG AuxServiceChars,
    LPWSTR OutAuxDriverPath,
    ULONG AuxPathChars);
VOID       CvmDseWipeFileBestEffort(LPCWSTR FilePath);
VOID       CvmDseWipeFileWithFallback(LPCWSTR FilePath, BOOL AllowRebootFallback);
#endif

#ifdef __cplusplus
}
#endif

#endif  // _CVM_CLIENT_H_
