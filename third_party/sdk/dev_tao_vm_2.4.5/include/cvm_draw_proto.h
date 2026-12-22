#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// DEV_TAO_VM 无痕绘制共享内存协议（v1）
// - 客户进程 (x64/x86) 与渲染宿主 (dwm.exe x64 / 未来 WDDM MPO) 共用
// - 严格固定宽度字段与自然对齐，无指针字段，兼容 WoW64(x86) <-> x64 共享
// - 匿名内核 Section 双端映射，0 句柄残留、0 命名对象、每帧 0 系统调用
// ============================================================================

#define CVM_DRAW_BOOTSTRAP_MAGIC    0x9D4E21F7B384C615ULL
#define CVM_DRAW_MAGIC              ((uint32_t)(((CVM_DRAW_BOOTSTRAP_MAGIC >> 32) ^ CVM_DRAW_BOOTSTRAP_MAGIC) & 0xFFFFFFFFULL))
#define CVM_DRAW_PROTO_VERSION      1u

#define CVM_DRAW_MAX_PRIMS          3072u
#define CVM_DRAW_TEXT_POOL_CHARS    32768u       // 64 KB UTF-16LE 文本池

// 渲染后端类型
#define CVM_DRAW_BACKEND_AUTO       0u           // 自动选择（当前一期默认 DWM 隐身；二期优先 MPO 自动回退 DWM）
#define CVM_DRAW_BACKEND_DWM_STEALTH 1u          // EPT/NPT 隐身 dwm.exe D3D11 合成层
#define CVM_DRAW_BACKEND_WDDM_MPO   2u           // 预留：WDDM MPO 独立硬件 Plane 直出（二期）

// 初始化/运行时标志
#define CVM_DRAW_FLAG_VISIBLE       0x00000001u  // 允许渲染显示
#define CVM_DRAW_FLAG_CLEAR_NOW     0x00000002u  // 立即清屏（忽略当前槽位图元）
#define CVM_DRAW_FLAG_SHUTDOWN      0x00000004u  // 通知渲染端释放资源并摘除 Hook
#define CVM_DRAW_FLAG_ANTI_CAPTURE    0x00000008u  // 抗截屏已激活状态
#define CVM_DRAW_FLAG_NO_EPT_CLOAK    0x00000010u  // 禁用微渲染模块 EPT/NPT 隐身（调试/兼容回退）
#define CVM_DRAW_FLAG_NO_STOMP        0x00000020u  // 禁用 Module Stomping（调试/兼容回退）
#define CVM_DRAW_FLAG_NO_ANTI_CAPTURE 0x00000040u  // 禁用内核态 OutputDupl/Capture 抗截屏（诊断用途）

// 图元类型
#define CVM_DRAW_PRIM_LINE          1u
#define CVM_DRAW_PRIM_RECT          2u
#define CVM_DRAW_PRIM_FILLED_RECT   3u
#define CVM_DRAW_PRIM_CIRCLE        4u
#define CVM_DRAW_PRIM_FILLED_CIRCLE 5u
#define CVM_DRAW_PRIM_TEXT          6u
#define CVM_DRAW_PRIM_FILLED_TRI    7u

#pragma pack(push, 8)

typedef struct _CVM_DRAW_PRIM
{
    uint32_t Type;          // CVM_DRAW_PRIM_*
    uint32_t Color;         // 0xAARRGGBB
    float    X1;
    float    Y1;
    float    X2;            // Line: x2; Rect/FilledRect: width; Circle: radius; Text: fontSize; Tri: x2
    float    Y2;            // Line: y2; Rect/FilledRect: height; Circle: segments; Text: flags; Tri: y2
    float    Thickness;     // Line/Rect/Circle: stroke width; Tri: x3
    float    Extra;         // Tri: y3; Rect: corner radius (reserved)
    uint32_t TextOffset;    // 文本在 TextPool 中的 wchar_t 字符偏移
    uint32_t TextChars;     // 文本 UTF-16 字符数（不含结尾 NUL）
} CVM_DRAW_PRIM;

typedef struct _CVM_DRAW_FRAME_SLOT
{
    volatile uint64_t FrameSeq;         // 单调递增提交序号
    volatile uint64_t TimestampMs;      // 提交时刻 GetTickCount64()
    uint32_t          PrimCount;        // 本帧图元数量（<= CVM_DRAW_MAX_PRIMS）
    uint32_t          TextCharsUsed;    // 本帧文本池已用字符数（<= CVM_DRAW_TEXT_POOL_CHARS）
    CVM_DRAW_PRIM     Prims[CVM_DRAW_MAX_PRIMS];
    uint16_t          TextPool[CVM_DRAW_TEXT_POOL_CHARS];
} CVM_DRAW_FRAME_SLOT;

typedef struct _CVM_DRAW_SHARED_HEADER
{
    uint32_t          Magic;            // CVM_DRAW_MAGIC
    uint32_t          Version;          // CVM_DRAW_PROTO_VERSION
    volatile uint32_t ActiveSlot;       // 0 或 1（原子翻转）
    volatile uint32_t Flags;            // CVM_DRAW_FLAG_*
    volatile uint32_t HostReady;        // 渲染端初始化并挂接成功后置 1，退出后置 0
    volatile uint32_t HostBackend;      // 实际激活的后端（CVM_DRAW_BACKEND_*）
    volatile uint32_t HostWidth;        // 宿主当前 BackBuffer 宽度
    volatile uint32_t HostHeight;       // 宿主当前 BackBuffer 高度
    volatile uint64_t HostFrameCount;   // 宿主已渲染帧计数
    volatile uint32_t HostLastError;    // 宿主最后一次错误码（0=OK）
    volatile uint32_t WatchdogMs;       // 超过此毫秒数未提交新帧自动清屏（默认 250ms）
    uint32_t          OwnerPid;         // 客户进程 PID
    uint32_t          TargetPid;        // 目标进程 PID（可选）
    volatile uint64_t HookTargetVA;     // 渲染端回传的 Hook 点 VA（可供驱动侧 EPT/NPT 隐身）
    volatile uint32_t HookInstalled;    // 1=Hook 已安装，0=未安装/已卸载
    volatile uint32_t Reserved32;
    uint64_t          Reserved[4];
} CVM_DRAW_SHARED_HEADER;

typedef struct _CVM_DRAW_SHARED_BLOCK
{
    CVM_DRAW_SHARED_HEADER Header;
    uint8_t                HeaderPad[4096 - sizeof(CVM_DRAW_SHARED_HEADER)];
    CVM_DRAW_FRAME_SLOT    Slots[2];
} CVM_DRAW_SHARED_BLOCK;

// DWM 微渲染模块启动引导与 Hook 描述符块（嵌入微渲染模块 .data 段）
#define CVM_DWM_MAX_HOOKS           5u
#define CVM_DWM_MAX_FAC_HOOKS       5u
#define CVM_DWM_MAX_FAC_OBJS        8u
#define CVM_DWM_MAX_DYN_SWAPPED     32u

#define CVM_DWM_HOOK_PRESENT_DWM    0u
#define CVM_DWM_HOOK_PRESENT_MPO    1u
#define CVM_DWM_HOOK_CHECK_MPO      2u
#define CVM_DWM_HOOK_CHECK_DFLIP    3u
#define CVM_DWM_HOOK_PRESENT_SC     4u

#define CVM_DWM_DIRECT_MAX_PRIMS    640u
#define CVM_DWM_DIRECT_TEXT_CHARS   4096u

typedef struct _CVM_DWM_CAPTURE_CTRL
{
    volatile uint32_t ActiveDuplCount;
    volatile uint32_t SuppressActive;
    volatile uint64_t SuppressUntilTick;
    volatile uint32_t CleanFramesAfterDupl;
    volatile uint32_t GuardEnabled;
} CVM_DWM_CAPTURE_CTRL;

typedef struct _CVM_DWM_DIRECT_FRAME
{
    uint32_t          Magic;
    uint32_t          Version;
    volatile uint32_t Flags;            // CVM_DRAW_FLAG_*
    volatile uint32_t WatchdogMs;
    volatile uint64_t CommitSeq;        // 奇数=写入中, 偶数=已提交完整帧
    volatile uint64_t TimestampMs;
    uint32_t          PrimCount;
    uint32_t          TextCharsUsed;
    CVM_DRAW_PRIM     Prims[CVM_DWM_DIRECT_MAX_PRIMS];
    uint16_t          TextPool[CVM_DWM_DIRECT_TEXT_CHARS];
} CVM_DWM_DIRECT_FRAME;

typedef struct _CVM_DWM_HOOK_SLOT
{
    uint64_t TargetVA;                  // dxgi.dll 原虚表函数或目标函数地址
    uint64_t DetourVA;                  // 微渲染模块内的接管函数地址 (ASM 尾调用入口)
    uint64_t TrampolineVA;              // CFG 合法 GFIDS 跳板地址或原指令跳板地址
    uint32_t PatchSize;                 // 占位长度
    volatile uint32_t Ready;            // 1 = 就绪
    uint8_t  OrigBytes[32];             // 原始字节备份
} CVM_DWM_HOOK_SLOT;

typedef struct _CVM_DRAW_BOOTSTRAP
{
    uint64_t Magic;                     // CVM_DRAW_BOOTSTRAP_MAGIC
    uint64_t SharedBlockVA;             // 兼容模式：映射在 dwm.exe 中的 CVM_DRAW_SHARED_BLOCK VA；0=Zero-VAD 直推模式
    uint32_t SharedBlockSize;           // sizeof(CVM_DRAW_SHARED_BLOCK)
    uint32_t Flags;                     // 初始化标志
    uint32_t TargetPid;                 // 预留
    uint32_t InitError;                 // 0=OK，非 0=失败原因
    volatile uint32_t HostState;        // 0=未就绪 1=就绪 2=停止中 3=已停机
    volatile uint32_t ShutdownReq;      // 客户端置 1 通知停止渲染并恢复现场
    volatile int32_t  ActiveCalls;      // 当前正在执行 Present/MPO Hook 的并发深度
    uint32_t HookCount;                 // 有效 Hook 槽数量
    volatile uint32_t HostWidth;        // 当前检测到的 DWM BackBuffer 宽度
    volatile uint32_t HostHeight;       // 当前检测到的 DWM BackBuffer 高度
    volatile uint64_t HostFrameCount;   // 已合成叠加的帧数
    volatile uint64_t HookHits[CVM_DWM_MAX_HOOKS];
    volatile uint64_t MpoSuppressedCount;
    uint64_t CarrierBaseVA;             // D3D10Warp.dll 基址（Stomp+VTable 模式）
    uint64_t DirectFrameVA;             // 位于载体 .data 零填充区的 CVM_DWM_DIRECT_FRAME VA
    uint64_t CaptureCtrlVA;             // 位于载体 .data 零填充区的 CVM_DWM_CAPTURE_CTRL VA
    uint64_t ShadowVtblVA;              // 位于载体 .data 的伪造 IDXGISwapChainDWM1 虚表 VA
    uint64_t OrigVtblVA;                // dxgi.dll 原始虚表 VA
    uint64_t SpoofGadgetVA;             // dxgi/dwmcore 中的 FF 23 栈帧欺骗 gadget VA
    uint32_t SwappedObjCount;           // 已替换虚表指针的 DWM SwapChain 堆对象数量
    uint32_t ReservedPad;
    uint64_t SwappedObjs[8];            // 被替换 [obj+0] 的 DWM SwapChain 堆对象地址列表
    CVM_DWM_HOOK_SLOT Hooks[CVM_DWM_MAX_HOOKS];
    uint64_t FactoryOrigVtblVA;
    uint64_t FactoryShadowVtblVA;
    uint64_t Factory1OrigVtblVA;
    uint64_t Factory1ShadowVtblVA;
    uint32_t FactoryObjCount;
    uint32_t Factory1ObjCount;
    uint64_t FactoryObjs[CVM_DWM_MAX_FAC_OBJS];
    uint64_t Factory1Objs[CVM_DWM_MAX_FAC_OBJS];
    volatile uint32_t DynSwappedCount;
    uint32_t DynSwappedPad;
    volatile uint64_t DynSwappedObjs[CVM_DWM_MAX_DYN_SWAPPED];
} CVM_DRAW_BOOTSTRAP;

#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(CVM_DRAW_PRIM) == 40, "CVM_DRAW_PRIM size mismatch");
static_assert(sizeof(CVM_DRAW_SHARED_HEADER) <= 4096, "CVM_DRAW_SHARED_HEADER exceeds 1 page");
#endif

#ifdef __cplusplus
}
#endif
