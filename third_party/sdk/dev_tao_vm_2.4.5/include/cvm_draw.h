#ifndef _CVM_DRAW_H_
#define _CVM_DRAW_H_

#include "cvm_client.h"
#include "cvm_draw_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

// 便捷颜色构造宏（0xAARRGGBB）
#define CVM_ARGB(a, r, g, b) \
    ((((DWORD)(a) & 0xFFu) << 24) | (((DWORD)(r) & 0xFFu) << 16) | (((DWORD)(g) & 0xFFu) << 8) | ((DWORD)(b) & 0xFFu))
#define CVM_RGBA(r, g, b, a) CVM_ARGB((a), (r), (g), (b))

typedef struct _CVM_DRAW_HOOK_RECORD
{
    ULONGLONG TargetVA;
    ULONG     PatchSize;
    ULONG     Installed;
    ULONG     EptCloaked;
    ULONG     PageCount;
    ULONGLONG CloakedPages[2];
    BYTE      OrigBytes[32];
} CVM_DRAW_HOOK_RECORD;

typedef struct _CVM_DRAW_CONTEXT
{
    PCVM_CONTEXT          DriverContext;
    ULONG                 Initialized;
    ULONG                 Backend;
    ULONG                 Flags;
    ULONG                 DwmPid;
    ULONG                 TargetPid;
    ULONG                 WriteSlot;
    ULONG                 DirectZeroVad;
    ULONGLONG             NextFrameSeq;
    ULONGLONG             CallerSharedVA;
    ULONGLONG             DwmSharedVA;
    ULONGLONG             RendererImageBase;
    ULONG                 RendererImageSize;
    ULONG                 RendererStomped;
    ULONGLONG             BootstrapRemoteVA;
    ULONGLONG             DirectFrameRemoteVA;
    ULONGLONG             CaptureCtrlRemoteVA;
    ULONGLONG             OrigVtblVA;
    ULONGLONG             ShadowVtblVA;
    ULONGLONG             CfgGfidsPageVA;
    ULONG                 SwappedObjCount;
    ULONG                 CaptureGuardActive;
    ULONGLONG             SwappedObjs[8];
    ULONG                 HookCount;
    ULONG                 LastScreenW;
    ULONG                 LastScreenH;
    CVM_DRAW_HOOK_RECORD  Hooks[CVM_DWM_MAX_HOOKS];
} CVM_DRAW_CONTEXT, *PCVM_DRAW_CONTEXT;

/*
  初始化无痕 DWM 合成绘制环境：
  - TargetProcessId : 可选（非 0 时初始化完毕会自动切回绑定该 PID）
  - Backend         : CVM_DRAW_BACKEND_AUTO(0) 或 CVM_DRAW_BACKEND_DWM_STEALTH(1)
  - Flags           : 默认传 0（开启 EPT/NPT 隐身与防 MPO 遮挡）；支持 CVM_DRAW_FLAG_NO_EPT_CLOAK / NO_STOMP
*/
CVM_STATUS CvmDrawInit(
    _In_ PCVM_CONTEXT DriverContext,
    ULONG TargetProcessId,
    ULONG Backend,
    ULONG Flags,
    _Out_ PCVM_DRAW_CONTEXT OutDrawCtx);

/*
  卸载无痕绘制环境：
  - 自动恢复 dxgi.dll 钩子与 EPT 页，等待渲染回调归零后卸载微渲染模块并释放双端共享内存。
*/
CVM_STATUS CvmDrawShutdown(_Inout_ PCVM_DRAW_CONTEXT DrawCtx);

/*
  控制全局叠加层显隐（0 系统调用，Zero-VAD 模式下通过直推帧同步）。
*/
CVM_STATUS CvmDrawSetVisible(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, BOOL Visible);

/*
  开关抗截屏保护（屏蔽 DXGIOutputDuplication / WGC / BitBlt 捕获）。
*/
CVM_STATUS CvmDrawSetAntiCapture(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, BOOL Enable);

/*
  立即清屏并隐藏当前帧内容（0 系统调用）。
*/
CVM_STATUS CvmDrawClear(_Inout_ PCVM_DRAW_CONTEXT DrawCtx);

/*
  获取最近一次渲染到的桌面逻辑宽高（像素）。
*/
CVM_STATUS CvmDrawGetScreenSize(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, _Out_opt_ PULONG OutWidth, _Out_opt_ PULONG OutHeight);

/*
  开始构建新的一帧图元（纯本地共享内存写入，0 系统调用）。
*/
CVM_STATUS CvmDrawBeginFrame(_Inout_ PCVM_DRAW_CONTEXT DrawCtx);

CVM_STATUS CvmDrawLine(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float X1, float Y1, float X2, float Y2, DWORD ColorARGB, float Thickness);
CVM_STATUS CvmDrawRect(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float X, float Y, float Width, float Height, DWORD ColorARGB, float Thickness);
CVM_STATUS CvmDrawFilledRect(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float X, float Y, float Width, float Height, DWORD ColorARGB);
CVM_STATUS CvmDrawCircle(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float CenterX, float CenterY, float Radius, DWORD ColorARGB, float Thickness, ULONG Segments);
CVM_STATUS CvmDrawFilledCircle(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float CenterX, float CenterY, float Radius, DWORD ColorARGB, ULONG Segments);
CVM_STATUS CvmDrawFilledTriangle(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float X1, float Y1, float X2, float Y2, float X3, float Y3, DWORD ColorARGB);
CVM_STATUS CvmDrawTextW(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float X, float Y, _In_z_ LPCWSTR Text, DWORD ColorARGB, float FontSize);
CVM_STATUS CvmDrawTextA(_Inout_ PCVM_DRAW_CONTEXT DrawCtx, float X, float Y, _In_z_ LPCSTR Text, DWORD ColorARGB, float FontSize);

/*
  原子提交并翻转双缓冲（0 系统调用）。
*/
CVM_STATUS CvmDrawEndFrame(_Inout_ PCVM_DRAW_CONTEXT DrawCtx);

#ifdef __cplusplus
}
#endif

#endif // _CVM_DRAW_H_
