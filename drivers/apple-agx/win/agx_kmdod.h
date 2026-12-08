/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Apple AGX Multi-Gen WDDM 3.x Kernel-Mode Display & GPU Miniport Driver
 *
 * Bridges Windows B8G8R8X8 / 10-bit desktop & DirectFlip presentation onto
 * Apple DCP panels (solving WatariBoot F-44) while integrating:
 *  - Per-SoC OPP power initdata & dynamic P-max boost governor (M1/M2/M4)
 *  - Multi-engine WDDM node topology (3D + Compute + Copy/Blit)
 *  - Hardware VSync pacing & ScanLine tracking (60 Hz / 120 Hz ProMotion)
 *  - VMID 1 UAT isolation, TDR Reset/RestartFromTimeout & clean D0/D3 power
 */

#ifndef APPLE_AGX_WIN_KMDOD_H_
#define APPLE_AGX_WIN_KMDOD_H_

#include "../core/agx_edid.h"
#include "../core/agx_hw_profile.h"
#include "../core/agx_power_governor.h"
#include "../core/agx_uat_packer.h"
#include "../core/dcp_color_blit.h"
#include "../render3d/agx_directflip.h"
#include "../render3d/agx_drm_bridge.h"
#include "../render3d/agx_drm_uapi.h"
#include "../render3d/agx_fw_queue.h"
#include "../render3d/agx_wddm_sched.h"

/*
 * Multi-Display VidPn Topology Constants (available to both kernel and host tests):
 *  - Child 0 (disp0/dcp):   Built-in Apple Retina / ProMotion eDP panel (always connected)
 *  - Child 1 (dcpext0):     External USB-C DisplayPort Alt-Mode / HDMI output #0
 *  - Child 2 (dcpext1):     External USB-C DisplayPort Alt-Mode / HDMI output #1
 *  - Child 3 (dcpext2):     External USB-C DisplayPort Alt-Mode / HDMI output #2
 * When only Child 0 is connected, VidPn stays strictly on the clean 0 -> 0 single-panel default.
 */
#define AGX_KMDOD_MAX_VIEWS         4u
#define AGX_KMDOD_MAX_CHILDREN      4u
#define AGX_KMDOD_PANEL_CHILD_UID   0u
#define AGX_KMDOD_EXTDP0_CHILD_UID  1u
#define AGX_KMDOD_EXTDP1_CHILD_UID  2u
#define AGX_KMDOD_EXTDP2_CHILD_UID  3u
#define AGX_KMDOD_EXTDP_CHILD_UID   AGX_KMDOD_EXTDP0_CHILD_UID

#ifdef _KERNEL_MODE

/* Exact WDK header order required for clean /W4 /WX ARM64 compilation */
#include <ntddk.h>
#include <windef.h>
#include <winerror.h>
#include <wingdi.h>
#ifdef AGX_KMDOD_DEFINE_GUIDS
#include <initguid.h>
#endif
#include <ntddvdeo.h>
#include <d3dkmddi.h>
#include <d3dkmthk.h>
#include <dispmprt.h>

C_ASSERT(AGX_KMDOD_MAX_CHILDREN >= 4u);
C_ASSERT(AGX_KMDOD_MAX_CHILDREN == AGX_MAX_TARGETS);
C_ASSERT(AGX_KMDOD_MAX_VIEWS == AGX_MAX_TARGETS);

#define AGX_KMDOD_POOL_TAG          'xgaA'

/* EL2 Virtual Backlight / Shadow FB Capabilities MMIO page @ 0xF4008000 */
#define AGX_EL2_BL_MMIO_PA          0xF4008000ULL
#define AGX_EL2_BL_MMIO_SIZE        0x1000u
#define AGX_EL2_BL_OFF_DISPLAY      0x00u
#define AGX_EL2_BL_OFF_CAPS         0x0Cu
#define AGX_EL2_BL_OFF_FB_PA_LO     0x48u
#define AGX_EL2_BL_OFF_FB_PA_HI     0x4Cu
#define AGX_EL2_BL_OFF_FB_WIDTH     0x50u
#define AGX_EL2_BL_OFF_FB_HEIGHT    0x54u
#define AGX_EL2_BL_OFF_FB_STRIDE    0x58u
#define AGX_EL2_BL_MAGIC_MASK       0xFFFF0000u
#define AGX_EL2_BL_MAGIC_VAL        0x424C0000u
#define AGX_EL2_BL_CAP_SHADOW_BGRX8 (1u << 7)

/* Diagnostic DDI trace identifiers written to Device Parameters\AgxLastDdi / AgxFailDdi */
#define AGX_DDI_NONE                    0x00u
#define AGX_DDI_ADD_DEVICE              0x01u
#define AGX_DDI_START_DEVICE            0x02u
#define AGX_DDI_STOP_DEVICE             0x03u
#define AGX_DDI_REMOVE_DEVICE           0x04u
#define AGX_DDI_QUERY_ADAPTER_INFO      0x05u
#define AGX_DDI_QUERY_CHILD_RELATIONS   0x06u
#define AGX_DDI_QUERY_CHILD_STATUS      0x07u
#define AGX_DDI_QUERY_DEVICE_DESC       0x08u
#define AGX_DDI_SET_POWER_STATE         0x09u
#define AGX_DDI_QUERY_INTERFACE         0x0Au
#define AGX_DDI_IS_SUPPORTED_VIDPN      0x0Bu
#define AGX_DDI_RECOMMEND_FUNC_VIDPN    0x0Cu
#define AGX_DDI_ENUM_COFUNC_MODALITY    0x0Du
#define AGX_DDI_SET_VISIBILITY          0x0Eu
#define AGX_DDI_COMMIT_VIDPN            0x0Fu
#define AGX_DDI_UPDATE_ACTIVE_PATH      0x10u
#define AGX_DDI_RECOMMEND_MON_MODES     0x11u
#define AGX_DDI_QUERY_VIDPN_HW_CAPS     0x12u
#define AGX_DDI_PRESENT_DISPLAY_ONLY    0x13u
#define AGX_DDI_STOP_RELEASE_POST       0x14u
#define AGX_DDI_SYSTEM_DISPLAY_ENABLE   0x15u
#define AGX_DDI_CONTROL_INTERRUPT       0x16u
#define AGX_DDI_GET_SCAN_LINE           0x17u
#define AGX_DDI_ESCAPE                  0x18u

/* StartDevice diagnostic bitmask written to Device Parameters\AgxStartFlags */
#define AGX_START_FLAG_STARTED          (1u << 0)
#define AGX_START_FLAG_POST_ACQUIRED    (1u << 1)
#define AGX_START_FLAG_EL2_MMIO_VALID   (1u << 2)
#define AGX_START_FLAG_EL2_FB_GEOM      (1u << 3)
#define AGX_START_FLAG_REG_FB_GEOM      (1u << 4)
#define AGX_START_FLAG_FB_MAPPED        (1u << 5)
#define AGX_START_FLAG_EDID_VALID       (1u << 6)
#define AGX_START_FLAG_SOC_T8112        (1u << 7)
#define AGX_START_FLAG_SHADOW_BGRX8     (1u << 8)
#define AGX_START_FLAG_POST_CALL_OK     (1u << 9)
#define AGX_START_FLAG_SOC_T8132        (1u << 10)
#define AGX_START_FLAG_MULTI_CHILD      (1u << 11)

typedef struct _AGX_KMDOD_CHILD_STATE {
    ULONG                               ChildUid;
    D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY     InterfaceTech;
    DXGK_CHILD_DEVICE_HPD_AWARENESS     HpdAwareness;
    PHYSICAL_ADDRESS                    FbPhysBase;
    SIZE_T                              FbMappedBytes;
    PVOID                               FbVirtBase;
    dcp_surface_desc_t                  Surface;
    UCHAR                               Edid[AGX_EDID_BLOCK_SIZE];
    BOOLEAN                             EdidValid;
    BOOLEAN                             Connected;
    BOOLEAN                             Visible;
    BOOLEAN                             VidPnActive;
    BOOLEAN                             VrrSupported;
    BOOLEAN                             HdrSupported;
    BOOLEAN                             HdrActive;
    UINT                                NativeWidth;
    UINT                                NativeHeight;
    UINT                                NativeRefreshHz;
    UINT                                ActiveSrcWidth;
    UINT                                ActiveSrcHeight;
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING  ActiveScaling;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION ActiveRotation;
    D3DDDI_VIDEO_PRESENT_SOURCE_ID      BoundSourceId;
} AGX_KMDOD_CHILD_STATE, *PAGX_KMDOD_CHILD_STATE;

typedef struct _AGX_KMDOD_ADAPTER {
    PDEVICE_OBJECT             PhysicalDeviceObject;
    DXGKRNL_INTERFACE          DxgkInterface;
    DXGK_DEVICE_INFO           DeviceInfo;
    DXGK_DISPLAY_INFORMATION   PostDisplayInfo;

    const agx_hw_profile_t    *HwProfile;
    agx_vmid_policy_t          VmidPolicy;
    agx_uat_context_mgr_t      UatCtxMgr;
    agx_power_governor_t       PowerGov;
    agx_fw_queue_mgr_t         FwQueueMgr;
    agx_directflip_swapchain_t DirectFlip;
    agx_wddm_adapter_ctrl_t    WddmCtrl;
    agx_drm_bridge_t           DrmBridge;
    agx_uat_leaf_table_t      *DrmLeafPool;
    ULONG                      DrmLeafPoolCount;
    FAST_MUTEX                 DrmBridgeLock;

    /* Mapped hardware Apple DCP framebuffer (Target 0: Internal eDP/DCP panel) */
    PHYSICAL_ADDRESS           PanelPhysBase;
    SIZE_T                     PanelMappedBytes;
    PVOID                      PanelVirtBase;
    dcp_surface_desc_t         PanelSurface;
    dcp_pixel_format_t         PanelFormat;

    /* Target 1..3: External USB-C DisplayPort Alt-Mode / HDMI outputs (DCPext0..2) */
    PHYSICAL_ADDRESS           ExtDisplayPhysBase;
    SIZE_T                     ExtDisplayMappedBytes;
    PVOID                      ExtDisplayVirtBase;
    dcp_surface_desc_t         ExtDisplaySurface;
    BOOLEAN                    TargetVisible[AGX_MAX_TARGETS];
    AGX_KMDOD_CHILD_STATE      Children[AGX_KMDOD_MAX_CHILDREN];
    D3DDDI_VIDEO_PRESENT_TARGET_ID SourceToTarget[AGX_KMDOD_MAX_VIEWS];
    ULONG                      ConnectedChildCount;

    /* Registry-configurable performance options */
    ULONG                      TargetRefreshHz;
    BOOLEAN                    EnableDirectFlip;
    BOOLEAN                    EnableGpuBoost;
    BOOLEAN                    EnableVsyncPacing;

    /* High-resolution KTIMER / KDPC VSync pacing fallback (60 / 120 Hz ProMotion) */
    KTIMER                     VsyncTimer;
    KDPC                       VsyncDpc;
    volatile LONG              VsyncTimerActive;
    volatile LONG              VsyncTimerSyncPending;
    BOOLEAN                    HasHardwareVsyncIrq;

    /* Persistent EL2 Backlight / Telemetry MMIO window @ 0xF4008000 (mapped once) */
    PVOID                      BlMmioVa;
    BOOLEAN                    BlMmioValid;
    ULONG                      BlCaps;

    /* Brightness v2/v3 state */
    BOOLEAN                    SmoothBrightnessEnabled;
    DXGK_BACKLIGHT_OPTIMIZATION_LEVEL BacklightOptLevel;
    UINT32                     CurrentBrightnessMillinits;

    /* Synthesized checksum-verified 128-byte Retina EDID v1.4 (Target 0) */
    UCHAR                               PanelEdid[AGX_EDID_BLOCK_SIZE];
    BOOLEAN                             EdidValid;

    /* Active committed VidPn mode state (Target 0 single-source 0 -> 0 topology) */
    UINT                                ActiveSrcWidth;
    UINT                                ActiveSrcHeight;
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING  ActiveScaling;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION ActiveRotation;
    BOOLEAN                             VidPnActive;

    /* Telemetry & lifecycle state */
    dcp_blit_stats_t           BlitStats;
    LARGE_INTEGER              QpcFrequency;
    volatile LONG              PendingVsyncDpc;
    volatile LONG              BrightnessInterfaceRefCount;
    ULONG                      DirectFlipZeroCopyHits;
    ULONG                      LastDdi;
    ULONG                      FailDdi;
    ULONG                      FailStatus;
    ULONG                      StartFlags;
    ULONG                      CommitCount;
    ULONG                      PresentCount;
    BOOLEAN                    Started;
    BOOLEAN                    PostDisplayAcquired;
    BOOLEAN                    SourceVisible;
    BOOLEAN                    SystemDisplayActive;
    DEVICE_POWER_STATE         PowerState;
} AGX_KMDOD_ADAPTER, *PAGX_KMDOD_ADAPTER;

/* DriverEntry & WDDM KMDOD DDI callbacks */
DRIVER_INITIALIZE DriverEntry;

NTSTATUS APIENTRY AgxKmdodAddDevice(
    _In_     PDEVICE_OBJECT PhysicalDeviceObject,
    _Outptr_ PVOID         *MiniportDeviceContext);

NTSTATUS APIENTRY AgxKmdodStartDevice(
    _In_  PVOID              MiniportDeviceContext,
    _In_  PDXGK_START_INFO   DxgkStartInfo,
    _In_  PDXGKRNL_INTERFACE DxgkInterface,
    _Out_ PULONG             NumberOfVideoPresentSources,
    _Out_ PULONG             NumberOfChildren);

NTSTATUS APIENTRY AgxKmdodStopDevice(
    _In_ PVOID MiniportDeviceContext);

NTSTATUS APIENTRY AgxKmdodRemoveDevice(
    _In_ PVOID MiniportDeviceContext);

VOID APIENTRY AgxKmdodResetDevice(
    _In_ PVOID MiniportDeviceContext);

VOID APIENTRY AgxKmdodUnload(VOID);

NTSTATUS APIENTRY AgxKmdodDispatchIoRequest(
    _In_ PVOID                 MiniportDeviceContext,
    _In_ ULONG                 VidPnSourceId,
    _In_ PVIDEO_REQUEST_PACKET VideoRequestPacket);

BOOLEAN APIENTRY AgxKmdodInterruptRoutine(
    _In_ PVOID MiniportDeviceContext,
    _In_ ULONG MessageNumber);

VOID APIENTRY AgxKmdodDpcRoutine(
    _In_ PVOID MiniportDeviceContext);

NTSTATUS APIENTRY AgxKmdodQueryChildRelations(
    _In_  PVOID                 MiniportDeviceContext,
    _Out_writes_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
    _In_  ULONG                 ChildRelationsSize);

NTSTATUS APIENTRY AgxKmdodQueryChildStatus(
    _In_    PVOID              MiniportDeviceContext,
    _Inout_ PDXGK_CHILD_STATUS ChildStatus,
    _In_    BOOLEAN            NonDestructiveOnly);

NTSTATUS APIENTRY AgxKmdodQueryDeviceDescriptor(
    _In_    PVOID                   MiniportDeviceContext,
    _In_    ULONG                   ChildUid,
    _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor);

NTSTATUS APIENTRY AgxKmdodSetPowerState(
    _In_ PVOID              MiniportDeviceContext,
    _In_ ULONG              HardwareUid,
    _In_ DEVICE_POWER_STATE DevicePowerState,
    _In_ POWER_ACTION       ActionType);

NTSTATUS APIENTRY AgxKmdodQueryInterface(
    _In_ PVOID            MiniportDeviceContext,
    _In_ PQUERY_INTERFACE QueryInterface);

NTSTATUS APIENTRY AgxKmdodQueryAdapterInfo(
    _In_ CONST HANDLE                    hAdapter,
    _In_ CONST DXGKARG_QUERYADAPTERINFO *pQueryAdapterInfo);

NTSTATUS APIENTRY AgxKmdodSetPointerPosition(
    _In_ CONST HANDLE                      hAdapter,
    _In_ CONST DXGKARG_SETPOINTERPOSITION *pSetPointerPosition);

NTSTATUS APIENTRY AgxKmdodSetPointerShape(
    _In_ CONST HANDLE                   hAdapter,
    _In_ CONST DXGKARG_SETPOINTERSHAPE *pSetPointerShape);

NTSTATUS APIENTRY AgxKmdodEscape(
    _In_ CONST HANDLE          hAdapter,
    _In_ CONST DXGKARG_ESCAPE *pEscape);

NTSTATUS APIENTRY AgxKmdodNotifyTargetHotplug(
    _In_ PVOID                           MiniportDeviceContext,
    _In_ ULONG                           ChildUid,
    _In_ BOOLEAN                         Connected,
    _In_ D3DKMDT_VIDEO_OUTPUT_TECHNOLOGY InterfaceTech,
    _In_ ULONG                           Width,
    _In_ ULONG                           Height,
    _In_ ULONG                           RefreshHz,
    _In_ BOOLEAN                         VrrSupported,
    _In_ BOOLEAN                         HdrSupported);

NTSTATUS APIENTRY AgxKmdodNotifyExternalDisplayHotplug(
    _In_ PVOID   MiniportDeviceContext,
    _In_ BOOLEAN Connected,
    _In_ ULONG   Width,
    _In_ ULONG   Height,
    _In_ ULONG   RefreshHz);

NTSTATUS APIENTRY AgxKmdodIsSupportedVidPn(
    _In_    CONST HANDLE              hAdapter,
    _Inout_ DXGKARG_ISSUPPORTEDVIDPN *pIsSupportedVidPn);

NTSTATUS APIENTRY AgxKmdodRecommendFunctionalVidPn(
    _In_ CONST HANDLE                            hAdapter,
    _In_ CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN *pRecommendFunctionalVidPn);

NTSTATUS APIENTRY AgxKmdodEnumVidPnCofuncModality(
    _In_ CONST HANDLE                           hAdapter,
    _In_ CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY *pEnumCofuncModality);

NTSTATUS APIENTRY AgxKmdodSetVidPnSourceVisibility(
    _In_ CONST HANDLE                            hAdapter,
    _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY *pSetVidPnSourceVisibility);

NTSTATUS APIENTRY AgxKmdodCommitVidPn(
    _In_ CONST HANDLE               hAdapter,
    _In_ CONST DXGKARG_COMMITVIDPN *pCommitVidPn);

NTSTATUS APIENTRY AgxKmdodUpdateActiveVidPnPresentPath(
    _In_ CONST HANDLE                                hAdapter,
    _In_ CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *pUpdateActiveVidPnPresentPath);

NTSTATUS APIENTRY AgxKmdodRecommendMonitorModes(
    _In_ CONST HANDLE                         hAdapter,
    _In_ CONST DXGKARG_RECOMMENDMONITORMODES *pRecommendMonitorModes);

NTSTATUS APIENTRY AgxKmdodQueryVidPnHWCapability(
    _In_    CONST HANDLE                    hAdapter,
    _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pVidPnHWCaps);

NTSTATUS APIENTRY AgxKmdodPresentDisplayOnly(
    _In_ CONST HANDLE                       hAdapter,
    _In_ CONST DXGKARG_PRESENT_DISPLAYONLY *pPresentDisplayOnly);

NTSTATUS APIENTRY AgxKmdodStopDeviceAndReleasePostDisplayOwnership(
    _In_  PVOID                          MiniportDeviceContext,
    _In_  D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    _Out_ PDXGK_DISPLAY_INFORMATION      DisplayInfo);

NTSTATUS APIENTRY AgxKmdodSystemDisplayEnable(
    _In_  PVOID                                MiniportDeviceContext,
    _In_  D3DDDI_VIDEO_PRESENT_TARGET_ID       TargetId,
    _In_  PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
    _Out_ UINT                                *Width,
    _Out_ UINT                                *Height,
    _Out_ D3DDDIFORMAT                        *ColorFormat);

VOID APIENTRY AgxKmdodSystemDisplayWrite(
    _In_ PVOID MiniportDeviceContext,
    _In_ PVOID Source,
    _In_ UINT  SourceWidth,
    _In_ UINT  SourceHeight,
    _In_ UINT  SourceStride,
    _In_ UINT  PositionX,
    _In_ UINT  PositionY);

/* WDDM 3.x VSync, ScanLine, Multi-Engine Node & TDR DDI handlers */
NTSTATUS APIENTRY AgxDdiControlInterrupt(
    _In_ CONST HANDLE            hAdapter,
    _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
    _In_ BOOLEAN                 EnableInterrupt);

NTSTATUS APIENTRY AgxDdiGetScanLine(
    _In_    CONST HANDLE         hAdapter,
    _Inout_ DXGKARG_GETSCANLINE *pGetScanLine);

NTSTATUS APIENTRY AgxDdiResetFromTimeout(
    _In_ CONST HANDLE hAdapter);

NTSTATUS APIENTRY AgxDdiRestartFromTimeout(
    _In_ CONST HANDLE hAdapter);

NTSTATUS APIENTRY AgxDdiGetNodeMetadata(
    _In_  CONST HANDLE     hAdapter,
    _In_  UINT             NodeOrdinal,
    _Out_ DXGK_NODEMETADATA *pNodeMetadata);

/* Display Brightness DDI (DXGK_BRIGHTNESS_INTERFACE v1 / v2 / v3) */
NTSTATUS APIENTRY AgxDdiGetPossibleBrightness(
    _In_  PVOID  Context,
    _In_  ULONG  BufferSize,
    _Out_ PUCHAR LevelCount,
    _Out_writes_bytes_(BufferSize) PUCHAR BrightnessLevels);

NTSTATUS APIENTRY AgxDdiSetBrightness(
    _In_ PVOID Context,
    _In_ UCHAR Brightness);

NTSTATUS APIENTRY AgxDdiGetBrightness(
    _In_  PVOID  Context,
    _Out_ PUCHAR Brightness);

NTSTATUS APIENTRY AgxDdiGetBrightnessCaps(
    _In_  PVOID                 Context,
    _Out_ DXGK_BRIGHTNESS_CAPS *BrightnessCaps);

NTSTATUS APIENTRY AgxDdiSetBrightnessState(
    _In_ PVOID                  Context,
    _In_ DXGK_BRIGHTNESS_STATE *BrightnessState);

NTSTATUS APIENTRY AgxDdiSetBacklightOptimization(
    _In_ PVOID                             Context,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL OptimizationLevel);

NTSTATUS APIENTRY AgxDdiGetBacklightReduction(
    _In_  PVOID                Context,
    _Out_ DXGK_BACKLIGHT_INFO *BacklightInfo);

#ifdef DXGK_BRIGHTNESS_INTERFACE_VERSION_3
NTSTATUS APIENTRY AgxDdiSetBrightness3(
    _In_ PVOID                   Context,
    _In_ ULONG                   ChildUid,
    _In_ PDXGK_BRIGHTNESS_SET_IN pIn);

NTSTATUS APIENTRY AgxDdiGetBrightness3(
    _In_  PVOID                    Context,
    _In_  ULONG                    ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_OUT pOut);

NTSTATUS APIENTRY AgxDdiGetBrightnessCaps3(
    _In_  PVOID                 Context,
    _In_  ULONG                 ChildUid,
    _Out_ DXGK_BRIGHTNESS_CAPS *pBrightnessCaps);

NTSTATUS APIENTRY AgxDdiGetNitRanges(
    _In_  PVOID                             Context,
    _In_  ULONG                             ChildUid,
    _Out_ PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT pOut);

NTSTATUS APIENTRY AgxDdiSetBacklightOptimization3(
    _In_ PVOID                             Context,
    _In_ ULONG                             ChildUid,
    _In_ DXGK_BACKLIGHT_OPTIMIZATION_LEVEL OptimizationLevel);
#endif /* DXGK_BRIGHTNESS_INTERFACE_VERSION_3 */

#endif /* _KERNEL_MODE */

#endif /* APPLE_AGX_WIN_KMDOD_H_ */
