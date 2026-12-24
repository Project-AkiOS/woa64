/*
 * umd.c: Woa64GpuUmd.dll, the Direct3D 10/11 user-mode driver of akita's display adapter (Woa64Display in full WDDM
 * mode). Stage 2: still a pass-through to the system's software rasterizer (d3d10warp.dll), which draws everything;
 * on the way it counts the DDI calls (census.c), observes them (observe.c: shadow objects, pipeline state, one
 * captured frame) and compiles every vertex and pixel shader for the Mali on a thread of its own (shader.c,
 * w64gpucc), reporting what it saw and how the compiles went.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * The runtime (d3d11.dll, through dxgi's LoadUMD) loads us for KMTUMDVERSION_DX11 and calls OpenAdapter10_2. We load
 * the rasterizer from System32, let it open the adapter with the runtime's own arguments (its callbacks, so it keeps
 * speaking its private protocol to the miniport), and put our wrappers in front of its five adapter functions.
 * CreateDevice goes to the rasterizer the same way; then census.c wraps the device and DXGI tables it filled.
 * Handles stay the rasterizer's: the runtime's device memory (CalcPrivateDeviceSize) is its device.
 *
 * The census and the report reach the miniport by the escape the rasterizer itself uses (pfnEscapeCb with the
 * runtime's adapter and device handles), private data W64UMD_CENSUS / W64UMD_CHUNK (w64umd_esc.h). The miniport
 * hands us its configuration (Parameters\UmdConfig) in the UMDRIVERPRIVATE answer, when asked for more bytes than
 * the rasterizer asks for: W64UMD_CFG_FL10 announces feature level 10_0 at most (the rasterizer's cap 0x82 answer
 * masked), W64UMD_CFG_NO_COMPILE / _NO_OBSERVE turn stage 2 down.
 *
 * Nothing on our side may disturb the forwarded call or the process: the observers run under SEH (a fault switches
 * them off and is reported), the compiler runs on its own thread under SEH with every Mesa path that would end the
 * process (abort, exit, unreachable: the contained build, w64gpucc_contain.h) turned into an exception caught there,
 * and the C runtime's invalid-parameter handler (ours: the runtime library is static) raises the same exception.
 *
 * Exports: OpenAdapter10_2 only, as the rasterizer (it has no OpenAdapter10; D3D9's OpenAdapter is not ours: the
 * INF keeps the rasterizer in the D3D9 and D3D10 entries of UserModeDriverName).
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <d3d10umddi.h>

#include "w64umd.h"

/* the contained compiler's exit (..\compiler\stubs\w64gpucc_contain.h, which compiler objects include, not us) */
enum { W64GPUCC_FATAL_ABORT = 1, W64GPUCC_FATAL_EXIT = 2, W64GPUCC_FATAL_UNREACHABLE = 3 };
__declspec(noreturn) void w64gpucc_fatal(const char *file, int line, int kind);

/* table sizes the rasterizer fills (it copies these many bytes, see the census notes); 0: not wrapped */
#define IFACE_WDDM1_3       0x000B0010u
#define IFACE_WDDM2_0       0x000B0020u
#define IFACE_WDDM2_1       0x000B0022u
#define IFACE_WDDM2_2       0x000B0023u
#define IFACE_WDDM2_6       0x000B002Du     /* Windows 11: the 2.2 table plus two entries at its end */
#define IFACE_LEVEL9        0x00090003u     /* the rasterizer's level-9 table: the 2.2 table plus 10 entries */
#define LEVEL9_TABLE_BYTES  0x5C0u
#define DESTROY_SLOT        (offsetof(D3DWDDM2_2DDI_DEVICEFUNCS, pfnDestroyDevice) / sizeof(void *))

/* cap 0x82 with W64UMD_CFG_FL10: 10_0 and the 9_x levels only */
#define FL10_PIPELINES      (D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_10_0) |              \
                             D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_9_1) |             \
                             D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_9_2) |             \
                             D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11_1DDI_3DPIPELINELEVEL_9_3))

#define W64U_FATAL_CODE     0xE0573634u     /* our exception: the compiler wanted to end the process */

_Static_assert(sizeof(D3DWDDM1_3DDI_DEVICEFUNCS) == 0x520, "WDDM 1.3 device table");
_Static_assert(sizeof(D3DWDDM2_0DDI_DEVICEFUNCS) == 0x540, "WDDM 2.0 device table");
_Static_assert(sizeof(D3DWDDM2_1DDI_DEVICEFUNCS) == 0x550, "WDDM 2.1 device table");
_Static_assert(sizeof(D3DWDDM2_2DDI_DEVICEFUNCS) == 0x570, "WDDM 2.2 device table");
_Static_assert(offsetof(D3DWDDM1_3DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (1.3)");
_Static_assert(offsetof(D3DWDDM2_0DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (2.0)");
_Static_assert(offsetof(D3DWDDM2_1DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (2.1)");
_Static_assert(offsetof(D3DWDDM2_2DDI_DEVICEFUNCS, pfnDestroyDevice) == 0x318, "DestroyDevice (2.2)");
_Static_assert(sizeof(DXGI1_3_DDI_BASE_FUNCTIONS) == W64U_DXGI_WRAP * sizeof(void *), "DXGI 1.3 table");
_Static_assert(LEVEL9_TABLE_BYTES / sizeof(void *) <= W64U_DEV_SLOTS, "thunk slots");
/* the offsets the rasterizer itself uses (its OpenAdapterInternal, UMAdapter::GetCaps, UMDevice::Create) */
_Static_assert(offsetof(D3D10DDIARG_OPENADAPTER, Interface) == 0x10, "OPENADAPTER");
_Static_assert(offsetof(D3D10DDIARG_OPENADAPTER, pAdapterCallbacks) == 0x18, "OPENADAPTER");
_Static_assert(offsetof(D3D10DDIARG_OPENADAPTER, pAdapterFuncs_2) == 0x20, "OPENADAPTER");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, pKTCallbacks) == 0x10, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, pDeviceFuncs) == 0x18, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, hDrvDevice) == 0x20, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, DXGIBaseDDI) == 0x28, "CREATEDEVICE");
_Static_assert(offsetof(D3D10DDIARG_CREATEDEVICE, Flags) == 0x48, "CREATEDEVICE");
_Static_assert(offsetof(D3D10_2DDIARG_GETCAPS, pData) == 0x10, "GETCAPS");
_Static_assert(offsetof(D3D10_2DDIARG_GETCAPS, DataSize) == 0x18, "GETCAPS");
_Static_assert(offsetof(D3DDDI_DEVICECALLBACKS, pfnEscapeCb) == 0x48, "escape callback");
_Static_assert(sizeof(W64UMD_CENSUS) == 0x480, "census layout");
_Static_assert(DESTROY_SLOT == 99, "DestroyDevice slot");
_Static_assert(D3D11DDICAPS_3DPIPELINESUPPORT == 0x82, "cap 0x82");
_Static_assert(FL10_PIPELINES == 0x71, "10_0 and 9_x");

/* the observers' slot numbers (w64ddi.h): the same entry in every table they act on */
#define SLOT(field, value)                                                                                         \
    _Static_assert(offsetof(D3DWDDM2_2DDI_DEVICEFUNCS, field) / 8 == (value), #field " (2.2)");                   \
    _Static_assert(offsetof(D3DWDDM1_3DDI_DEVICEFUNCS, field) / 8 == (value), #field " (1.3)")
SLOT(pfnVsSetConstantBuffers, W64D_VS_SET_CB);              SLOT(pfnPsSetShaderResources, W64D_PS_SET_SRV);
SLOT(pfnPsSetShader, W64D_PS_SET_SHADER);                   SLOT(pfnPsSetSamplers, W64D_PS_SET_SAMPLERS);
SLOT(pfnVsSetShader, W64D_VS_SET_SHADER);                   SLOT(pfnDrawIndexed, W64D_DRAW_INDEXED);
SLOT(pfnDraw, W64D_DRAW);                                   SLOT(pfnPsSetConstantBuffers, W64D_PS_SET_CB);
SLOT(pfnDynamicIABufferMapNoOverwrite, W64D_DYN_IA_MAP_NOOVERWRITE);
SLOT(pfnDynamicConstantBufferMapDiscard, W64D_DYN_CB_MAP_DISCARD);
SLOT(pfnDynamicIABufferMapDiscard, W64D_DYN_IA_MAP_DISCARD); SLOT(pfnDynamicResourceMapDiscard, W64D_DYN_RES_MAP_DISCARD);
SLOT(pfnIaSetInputLayout, W64D_IA_SET_LAYOUT);              SLOT(pfnIaSetVertexBuffers, W64D_IA_SET_VB);
SLOT(pfnIaSetIndexBuffer, W64D_IA_SET_IB);                  SLOT(pfnDrawIndexedInstanced, W64D_DRAW_INDEXED_INSTANCED);
SLOT(pfnDrawInstanced, W64D_DRAW_INSTANCED);                SLOT(pfnGsSetShader, W64D_GS_SET_SHADER);
SLOT(pfnIaSetTopology, W64D_IA_SET_TOPOLOGY);               SLOT(pfnVsSetShaderResources, W64D_VS_SET_SRV);
SLOT(pfnVsSetSamplers, W64D_VS_SET_SAMPLERS);               SLOT(pfnSetRenderTargets, W64D_SET_RENDER_TARGETS);
SLOT(pfnSetBlendState, W64D_SET_BLEND);                     SLOT(pfnSetDepthStencilState, W64D_SET_DEPTH);
SLOT(pfnSetRasterizerState, W64D_SET_RASTER);               SLOT(pfnResourceCopyRegion, W64D_COPY_REGION);
SLOT(pfnResourceUpdateSubresourceUP, W64D_UPDATE_UP);       SLOT(pfnSetViewports, W64D_SET_VIEWPORTS);
SLOT(pfnSetScissorRects, W64D_SET_SCISSORS);                SLOT(pfnClearRenderTargetView, W64D_CLEAR_RTV);
SLOT(pfnClearDepthStencilView, W64D_CLEAR_DSV);             SLOT(pfnResourceCopy, W64D_COPY);
SLOT(pfnCreateResource, W64D_CREATE_RESOURCE);              SLOT(pfnOpenResource, W64D_OPEN_RESOURCE);
SLOT(pfnDestroyResource, W64D_DESTROY_RESOURCE);            SLOT(pfnCreateShaderResourceView, W64D_CREATE_SRV);
SLOT(pfnDestroyShaderResourceView, W64D_DESTROY_SRV);       SLOT(pfnCreateRenderTargetView, W64D_CREATE_RTV);
SLOT(pfnDestroyRenderTargetView, W64D_DESTROY_RTV);         SLOT(pfnCreateDepthStencilView, W64D_CREATE_DSV);
SLOT(pfnDestroyDepthStencilView, W64D_DESTROY_DSV);         SLOT(pfnCreateElementLayout, W64D_CREATE_LAYOUT);
SLOT(pfnDestroyElementLayout, W64D_DESTROY_LAYOUT);         SLOT(pfnCreateBlendState, W64D_CREATE_BLEND);
SLOT(pfnDestroyBlendState, W64D_DESTROY_BLEND);             SLOT(pfnCreateDepthStencilState, W64D_CREATE_DEPTH);
SLOT(pfnDestroyDepthStencilState, W64D_DESTROY_DEPTH);      SLOT(pfnCreateRasterizerState, W64D_CREATE_RASTER);
SLOT(pfnDestroyRasterizerState, W64D_DESTROY_RASTER);       SLOT(pfnCreateVertexShader, W64D_CREATE_VS);
SLOT(pfnCreateGeometryShader, W64D_CREATE_GS);              SLOT(pfnCreatePixelShader, W64D_CREATE_PS);
SLOT(pfnCreateGeometryShaderWithStreamOutput, W64D_CREATE_GS_SO);
SLOT(pfnDestroyShader, W64D_DESTROY_SHADER);                SLOT(pfnCreateSampler, W64D_CREATE_SAMPLER);
SLOT(pfnDestroySampler, W64D_DESTROY_SAMPLER);              SLOT(pfnCheckFormatSupport, W64D_CHECK_FORMAT);
SLOT(pfnCheckMultisampleQualityLevels, W64D_CHECK_MSQL);    SLOT(pfnCheckCounterInfo, W64D_CHECK_COUNTER_INFO);
SLOT(pfnDestroyDevice, W64D_DESTROY_DEVICE);                SLOT(pfnHsSetShader, W64D_HS_SET_SHADER);
SLOT(pfnDsSetShader, W64D_DS_SET_SHADER);                   SLOT(pfnCreateHullShader, W64D_CREATE_HS);
SLOT(pfnCreateDomainShader, W64D_CREATE_DS);                SLOT(pfnCreateComputeShader, W64D_CREATE_CS);
SLOT(pfnCsSetShader, W64D_CS_SET_SHADER);                   SLOT(pfnCreateUnorderedAccessView, W64D_CREATE_UAV);
SLOT(pfnDestroyUnorderedAccessView, W64D_DESTROY_UAV);      SLOT(pfnDiscard, W64D_DISCARD);
SLOT(pfnDynamicIABufferUnmap, W64D_DYN_IA_UNMAP);           SLOT(pfnDynamicConstantBufferUnmap, W64D_DYN_CB_UNMAP);
SLOT(pfnDynamicResourceUnmap, W64D_DYN_RES_UNMAP);          SLOT(pfnStagingResourceMap, W64D_STAGING_MAP);
SLOT(pfnStagingResourceUnmap, W64D_STAGING_UNMAP);          SLOT(pfnResourceMap, W64D_RESOURCE_MAP);
SLOT(pfnResourceUnmap, W64D_RESOURCE_UNMAP);
SLOT(pfnDrawAuto, W64D_DRAW_AUTO);                          SLOT(pfnGenMips, W64D_GEN_MIPS);
SLOT(pfnResourceResolveSubresource, W64D_RESOLVE);          SLOT(pfnResourceConvert, W64D_CONVERT);
SLOT(pfnResourceConvertRegion, W64D_CONVERT_REGION);        SLOT(pfnClearView, W64D_CLEAR_VIEW);
SLOT(pfnDrawIndexedInstancedIndirect, W64D_DRAW_INDEXED_INDIRECT);
SLOT(pfnDrawInstancedIndirect, W64D_DRAW_INDIRECT);
_Static_assert(sizeof(D3DWDDM1_3DDI_DEVICEFUNCS) / 8 >= W64D_SLOTS_OBSERVED, "observed slots");
_Static_assert(offsetof(D3DWDDM2_2DDI_DEVICEFUNCS, pfnDefaultConstantBufferUpdateSubresourceUP) == 0, "slot 0");
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnPresent) / 8 == W64D_DXGI_PRESENT, "Present");
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnPresent1) / 8 == W64D_DXGI_PRESENT1, "Present1");
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnRotateResourceIdentities) / 8 == W64D_DXGI_ROTATE, "Rotate");
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnBlt) / 8 == W64D_DXGI_BLT, "Blt");
_Static_assert(offsetof(DXGI1_3_DDI_BASE_FUNCTIONS, pfnBlt1) / 8 == W64D_DXGI_BLT1, "Blt1");
_Static_assert(offsetof(DXGI_DDI_ARG_BLT, hDstResource) == 8 && offsetof(DXGI_DDI_ARG_BLT1, hDstResource) == 8, "BLT");
_Static_assert(offsetof(DXGI_DDI_ARG_PRESENT, hDevice) == 0, "PRESENT");
_Static_assert(offsetof(DXGI_DDI_ARG_PRESENT1, hDevice) == 0, "PRESENT1");

/* the mirrors of w64ddi.h against the SDK */
#define SAME(mine, theirs)          _Static_assert(sizeof(mine) == sizeof(theirs), #theirs)
#define AT(mine, f, theirs, g)      _Static_assert(offsetof(mine, f) == offsetof(theirs, g), #theirs "." #g)
SAME(W64D_MIPINFO, D3D10DDI_MIPINFO);
AT(W64D_MIPINFO, TexelHeight, D3D10DDI_MIPINFO, TexelHeight);
SAME(W64D_CREATERESOURCE, D3D11DDIARG_CREATERESOURCE);
AT(W64D_CREATERESOURCE, pInitialDataUP, D3D11DDIARG_CREATERESOURCE, pInitialDataUP);
AT(W64D_CREATERESOURCE, ResourceDimension, D3D11DDIARG_CREATERESOURCE, ResourceDimension);
AT(W64D_CREATERESOURCE, Usage, D3D11DDIARG_CREATERESOURCE, Usage);
AT(W64D_CREATERESOURCE, BindFlags, D3D11DDIARG_CREATERESOURCE, BindFlags);
AT(W64D_CREATERESOURCE, MapFlags, D3D11DDIARG_CREATERESOURCE, MapFlags);
AT(W64D_CREATERESOURCE, MiscFlags, D3D11DDIARG_CREATERESOURCE, MiscFlags);
AT(W64D_CREATERESOURCE, Format, D3D11DDIARG_CREATERESOURCE, Format);
AT(W64D_CREATERESOURCE, SampleCount, D3D11DDIARG_CREATERESOURCE, SampleDesc.Count);
AT(W64D_CREATERESOURCE, SampleQuality, D3D11DDIARG_CREATERESOURCE, SampleDesc.Quality);
AT(W64D_CREATERESOURCE, MipLevels, D3D11DDIARG_CREATERESOURCE, MipLevels);
AT(W64D_CREATERESOURCE, ArraySize, D3D11DDIARG_CREATERESOURCE, ArraySize);
AT(W64D_CREATERESOURCE, pPrimaryDesc, D3D11DDIARG_CREATERESOURCE, pPrimaryDesc);
AT(W64D_CREATERESOURCE, ByteStride, D3D11DDIARG_CREATERESOURCE, ByteStride);
AT(W64D_CREATERESOURCE, TextureLayout, D3D11DDIARG_CREATERESOURCE, TextureLayout);
#define VIEW(theirs)                                                                                               \
    AT(W64D_CREATEVIEW, hDrvResource, theirs, hDrvResource);                                                       \
    AT(W64D_CREATEVIEW, Format, theirs, Format);                                                                   \
    AT(W64D_CREATEVIEW, ResourceDimension, theirs, ResourceDimension);                                             \
    _Static_assert(sizeof(theirs) >= offsetof(W64D_CREATEVIEW, U), #theirs)
VIEW(D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW);
VIEW(D3D11DDIARG_CREATESHADERRESOURCEVIEW);
VIEW(D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW);
VIEW(D3D10DDIARG_CREATERENDERTARGETVIEW);
VIEW(D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW);
VIEW(D3D11DDIARG_CREATEUNORDEREDACCESSVIEW);
AT(W64D_CREATEDSV, hDrvResource, D3D11DDIARG_CREATEDEPTHSTENCILVIEW, hDrvResource);
AT(W64D_CREATEDSV, Format, D3D11DDIARG_CREATEDEPTHSTENCILVIEW, Format);
AT(W64D_CREATEDSV, ResourceDimension, D3D11DDIARG_CREATEDEPTHSTENCILVIEW, ResourceDimension);
AT(W64D_CREATEDSV, Flags, D3D11DDIARG_CREATEDEPTHSTENCILVIEW, Flags);
SAME(W64D_ELEMENT, D3D10DDIARG_INPUT_ELEMENT_DESC);
AT(W64D_ELEMENT, Format, D3D10DDIARG_INPUT_ELEMENT_DESC, Format);
AT(W64D_ELEMENT, InputSlotClass, D3D10DDIARG_INPUT_ELEMENT_DESC, InputSlotClass);
AT(W64D_ELEMENT, InputRegister, D3D10DDIARG_INPUT_ELEMENT_DESC, InputRegister);
SAME(W64D_CREATELAYOUT, D3D10DDIARG_CREATEELEMENTLAYOUT);
AT(W64D_CREATELAYOUT, NumElements, D3D10DDIARG_CREATEELEMENTLAYOUT, NumElements);
SAME(W64D_RT_BLEND, D3D11_1_DDI_RENDER_TARGET_BLEND_DESC);
AT(W64D_RT_BLEND, LogicOp, D3D11_1_DDI_RENDER_TARGET_BLEND_DESC, LogicOp);
AT(W64D_RT_BLEND, RenderTargetWriteMask, D3D11_1_DDI_RENDER_TARGET_BLEND_DESC, RenderTargetWriteMask);
SAME(W64D_BLEND_DESC, D3D11_1_DDI_BLEND_DESC);
AT(W64D_BLEND_DESC, RenderTarget, D3D11_1_DDI_BLEND_DESC, RenderTarget);
SAME(W64D_DEPTH_DESC, D3D10_DDI_DEPTH_STENCIL_DESC);
AT(W64D_DEPTH_DESC, StencilReadMask, D3D10_DDI_DEPTH_STENCIL_DESC, StencilReadMask);
AT(W64D_DEPTH_DESC, FrontFace, D3D10_DDI_DEPTH_STENCIL_DESC, FrontFace);
AT(W64D_DEPTH_DESC, BackFace, D3D10_DDI_DEPTH_STENCIL_DESC, BackFace);
AT(W64D_RASTER_DESC, ForcedSampleCount, D3DWDDM2_0DDI_RASTERIZER_DESC, ForcedSampleCount);
AT(W64D_RASTER_DESC, ForcedSampleCount, D3D11_1_DDI_RASTERIZER_DESC, ForcedSampleCount);
AT(W64D_RASTER_DESC, DepthBiasClamp, D3D11_1_DDI_RASTERIZER_DESC, DepthBiasClamp);
SAME(W64D_SAMPLER_DESC, D3D10_DDI_SAMPLER_DESC);
AT(W64D_SAMPLER_DESC, BorderColor, D3D10_DDI_SAMPLER_DESC, BorderColor);
AT(W64D_SAMPLER_DESC, MaxLOD, D3D10_DDI_SAMPLER_DESC, MaxLOD);
SAME(W64D_SIGENTRY, D3D11_1DDIARG_SIGNATURE_ENTRY2);
AT(W64D_SIGENTRY, Stream, D3D11_1DDIARG_SIGNATURE_ENTRY2, Stream);
AT(W64D_SIGENTRY, RegisterComponentType, D3D11_1DDIARG_SIGNATURE_ENTRY2, RegisterComponentType);
AT(W64D_SIGENTRY, MinPrecision, D3D11_1DDIARG_SIGNATURE_ENTRY2, MinPrecision);
SAME(W64D_SIGENTRY, D3D11_1DDIARG_SIGNATURE_ENTRY);
SAME(W64D_SIGNATURES, D3D11_1DDIARG_STAGE_IO_SIGNATURES);
AT(W64D_SIGNATURES, NumInputSignatureEntries, D3D11_1DDIARG_STAGE_IO_SIGNATURES, NumInputSignatureEntries);
AT(W64D_SIGNATURES, pOutputSignature, D3D11_1DDIARG_STAGE_IO_SIGNATURES, pOutputSignature);
AT(W64D_SIGNATURES, NumOutputSignatureEntries, D3D11_1DDIARG_STAGE_IO_SIGNATURES, NumOutputSignatureEntries);
SAME(W64D_VIEWPORT, D3D10_DDI_VIEWPORT);
SAME(W64D_RECT, D3D10_DDI_RECT);
SAME(W64D_BOX, D3D10_DDI_BOX);
SAME(W64D_MAPPED, D3D10DDI_MAPPED_SUBRESOURCE);
SAME(W64D_SUBRESOURCE_UP, D3D10_DDIARG_SUBRESOURCE_UP);
_Static_assert(sizeof(W64UMD_MARK) == 0x80 && offsetof(W64UMD_MARK, Va) == W64UMD_MARK_SIZE_A2 &&
               sizeof(W64UMD_SURFACE) == 0x30 && sizeof(W64UMD_JOB) == 0x30, "A2, B0");
/* the lock the rasterizer itself makes of an opened shared allocation (ResourceShape::LockKmMemoryStatic): pData at
   0x18, Flags at 0x20 */
_Static_assert(offsetof(D3DDDICB_LOCK, pData) == 0x18 && offsetof(D3DDDICB_LOCK, Flags) == 0x20, "lock");
_Static_assert(offsetof(D3DDDI_DEVICECALLBACKS, pfnLockCb) == 0x38, "lock callback");
AT(W64D_OPENRESOURCE, pOpenAllocationInfo, D3D10DDIARG_OPENRESOURCE, pOpenAllocationInfo);
AT(W64D_OPENRESOURCE, hKMResource, D3D10DDIARG_OPENRESOURCE, hKMResource);
AT(W64D_OPENRESOURCE, PrivateDriverDataSize, D3D10DDIARG_OPENRESOURCE, PrivateDriverDataSize);
_Static_assert(offsetof(D3DDDI_OPENALLOCATIONINFO, hAllocation) == 0 &&
               offsetof(D3DDDI_OPENALLOCATIONINFO2, hAllocation) == 0, "open allocation info");
_Static_assert(offsetof(D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT, pShaderCode) == 0, "GS with SO");

/* the report's records (w64umd_report.h) */
_Static_assert(sizeof(W64UMD_REPORT) == 0x20 && sizeof(W64UMD_SECTION) == 8, "report");
_Static_assert(sizeof(W64UMD_SUMMARY) == 0x80 && sizeof(W64UMD_RESCLASS) == 0x24, "report");
_Static_assert(sizeof(W64UMD_VIEWCLASS) == 0x10 && sizeof(W64UMD_BLEND) == 0x18, "report");
_Static_assert(sizeof(W64UMD_DEPTH) == 0x18 && sizeof(W64UMD_RASTER) == 0x1C, "report");
_Static_assert(sizeof(W64UMD_SAMPLER) == 0x30 && sizeof(W64UMD_LAYOUT) == 0x8C, "report");
_Static_assert(sizeof(W64UMD_SHADER) == 0x40 && sizeof(W64UMD_COUNT) == 8, "report");
_Static_assert(sizeof(W64UMD_PIPELINE) == 0x14 && sizeof(W64UMD_TARGET) == 0x0C, "report");
_Static_assert(sizeof(W64UMD_CHECKMS) == 0x0C && sizeof(W64UMD_CALLER) == 0x38, "report");
_Static_assert(sizeof(W64UMD_MODULE) == 0x30 && sizeof(W64UMD_FRAME) == 0x20, "report");
_Static_assert(sizeof(W64UMD_EVENT) == 0x94 && sizeof(W64UMD_OBJECT) == 0x14, "report");
_Static_assert(sizeof(W64UMD_TEXT) == 0x40 && sizeof(W64UMD_CHUNK) == 0x20, "report");
_Static_assert(sizeof(W64UMD_CHUNK) + W64UMD_CHUNK_DATA <= 0x1000, "chunk");
_Static_assert(W64UMD_REPORT_MAX <= W64UMD_REPORT_LIMIT, "report size");

static SRWLOCK                  gLock = SRWLOCK_INIT;
static SRWLOCK                  gLoadLock = SRWLOCK_INIT;
static HMODULE                  gSelf;
static HMODULE                  gWarp;
static PFND3D10DDI_OPENADAPTER  gWarpOpen;
static D3D10_2DDI_ADAPTERFUNCS  gWarpFuncs;     /* the rasterizer's (the same for every adapter it opens) */
static ULONG                    gConfig;        /* W64UMD_CFG_*, from the miniport */
static BOOL                     gSetUp;
static HANDLE                   gWake;          /* the compile thread's event */
static volatile DWORD           gWorkerTid;
static LARGE_INTEGER            gQpf;

/* runtime adapter handle of each adapter the rasterizer opened for us (escapes name it) */
#define MAX_ADAPTERS 16
static struct { void *hDrv; HANDLE hRT; } gAdapters[MAX_ADAPTERS];

static ULONG64 Ticks(void) { return GetTickCount64(); }
static void Lock(void) { AcquireSRWLockExclusive(&gLock); }
static void Unlock(void) { ReleaseSRWLockExclusive(&gLock); }

static HRESULT EscapeCb(const W64U_DEVREC *Dev, void *Data, UINT Size)
{
    const D3DDDI_DEVICECALLBACKS *Cb = (const D3DDDI_DEVICECALLBACKS *)Dev->Ctx[2];
    D3DDDICB_ESCAPE Esc;

    if (Cb == NULL || Cb->pfnEscapeCb == NULL) {
        return E_FAIL;
    }
    ZeroMemory(&Esc, sizeof(Esc));
    Esc.hDevice = (HANDLE)Dev->Ctx[1];
    Esc.pPrivateDriverData = Data;
    Esc.PrivateDriverDataSize = Size;
    return Cb->pfnEscapeCb((HANDLE)Dev->Ctx[0], &Esc);
}

static void Send(const W64U_DEVREC *Dev, W64UMD_CENSUS *Census)
{
    (void)EscapeCb(Dev, Census, sizeof(*Census));        /* a miniport without the census refuses it: fine */
}

static void SendReplay(const W64U_DEVREC *Dev);

/* under the census lock (w64u_send) */
static void SendReport(const W64U_DEVREC *Dev)
{
    static UCHAR Report[W64UMD_REPORT_MAX];
    static UCHAR Chunk[sizeof(W64UMD_CHUNK) + W64UMD_CHUNK_DATA];
    static ULONG Generation;
    W64UMD_CHUNK *c = (W64UMD_CHUNK *)Chunk;
    ULONG n = 0, Off, Len;

    __try {
        n = w64u_report(Report, sizeof(Report));
        if (n != 0) {
            ((W64UMD_REPORT *)Report)->TickMs = GetTickCount64();
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        n = 0;
        w64u_observe_fault(GetExceptionCode());
    }
    if (n == 0) {
        SendReplay(Dev);
        return;
    }
    Generation++;
    for (Off = 0; Off < n; Off += Len) {
        Len = n - Off < W64UMD_CHUNK_DATA ? n - Off : W64UMD_CHUNK_DATA;
        c->Code = W64UMD_ESC_CODE;
        c->Version = W64UMD_ESC_CHUNK;
        c->Size = (ULONG)sizeof(*c) + Len;
        c->Generation = Generation;
        c->Total = n;
        c->Offset = Off;
        c->Length = Len;
        c->Reserved = 0;
        CopyMemory(c + 1, Report + Off, Len);
        if (FAILED(EscapeCb(Dev, c, c->Size))) {
            break;                                      /* the miniport drops the incomplete report */
        }
    }
    SendReplay(Dev);
}

/* the replay job, once (under the census lock, after the census and report): in pieces, or the reason it failed */
static void SendReplay(const W64U_DEVREC *Dev)
{
    static UCHAR Chunk[sizeof(W64UMD_CHUNK) + W64UMD_CHUNK_DATA];
    W64UMD_CHUNK *c = (W64UMD_CHUNK *)Chunk;
    const UCHAR *Job;
    ULONG n = 0, Why = 0, Off, Len;

    Job = (const UCHAR *)w64u_replay_job(&n, &Why);
    if (Job == NULL && Why == 0) {
        return;
    }
    Off = 0;
    do {
        Len = n - Off < W64UMD_CHUNK_DATA ? n - Off : W64UMD_CHUNK_DATA;
        c->Code = W64UMD_ESC_CODE;
        c->Version = W64UMD_ESC_REPLAY;
        c->Size = (ULONG)sizeof(*c) + Len;
        c->Generation = 1;
        c->Total = n;
        c->Offset = Off;
        c->Length = Len;
        c->Reserved = Why;
        if (Len != 0) {
            CopyMemory(c + 1, Job + Off, Len);
        }
        if (FAILED(EscapeCb(Dev, c, c->Size))) {
            break;                                      /* the miniport drops the incomplete job */
        }
        Off += Len;
    } while (Off < n);
    w64u_replay_sent();                                 /* once, whatever the miniport answered */
}

static void Observe(ULONG Slot, const ULONG64 *Args)
{
    __try {
        w64u_observe(Slot, Args);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        w64u_observe_fault(GetExceptionCode());
    }
}

/* step A1: the Maps' observer after the call (the mapped pointer), contained as Observe is */
static int WantsAfter(ULONG Slot)
{
    return w64u_wants_after(Slot);
}

static void After(ULONG Slot, const ULONG64 *Args, ULONG64 Ret)
{
    __try {
        w64u_observe_after(Slot, Args, Ret);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        w64u_observe_fault(GetExceptionCode());
    }
}

static const W64U_PLATFORM gCountOnly = { Ticks, Lock, Unlock, Send, NULL, NULL, NULL, NULL };
static const W64U_PLATFORM gObserving = { Ticks, Lock, Unlock, Send, Observe, SendReport, WantsAfter, After };

/* ---------------------------------------------------------------------------------------------------------------- */
/* the compile thread and its containment                                                                           */

static const char *gFatalFile;
static int gFatalLine, gFatalKind;

/* the contained compiler's exits (w64gpucc_contain.h): only ever on the compile thread */
__declspec(noreturn) void w64gpucc_fatal(const char *file, int line, int kind)
{
    ULONG_PTR Info[1];

    gFatalFile = file;
    gFatalLine = line;
    gFatalKind = kind;
    Info[0] = (ULONG_PTR)line;
    RaiseException(W64U_FATAL_CODE, EXCEPTION_NONCONTINUABLE, 1, Info);
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);           /* not reached: the exception does not continue */
}

/* our C runtime's (static, so only our calls reach it): fail the compile instead of ending the process */
static void InvalidParameter(const wchar_t *Expr, const wchar_t *Func, const wchar_t *File, unsigned Line,
                             uintptr_t Reserved)
{
    (void)Expr; (void)Func; (void)File; (void)Reserved;
    if (GetCurrentThreadId() == gWorkerTid) {
        w64gpucc_fatal("C runtime: invalid parameter", (int)Line, W64GPUCC_FATAL_ABORT);
    }
}

static ULONG64 Micros(void)
{
    LARGE_INTEGER t;

    QueryPerformanceCounter(&t);
    return gQpf.QuadPart != 0 ? (ULONG64)(t.QuadPart * 1000000 / gQpf.QuadPart) : 0;
}

static void *Alloc(size_t Size)
{
    return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, Size);
}

static void Free(void *p)
{
    HeapFree(GetProcessHeap(), 0, p);
}

static DWORD WINAPI WorkerMain(void *Param)
{
    ULONG Guarantee = 64 * 1024;
    SYSTEM_INFO Si;

    /* the replay builds wait on this thread (B0: about 120 ms a frame at below normal): normal priority, and the
       highest-numbered processor as its ideal one (the big core on akita; a hint, the scheduler may move it) */
    GetSystemInfo(&Si);
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    if (Si.dwNumberOfProcessors > 1 && Si.dwNumberOfProcessors <= MAXIMUM_PROCESSORS) {
        /* (found at run time: linking it adds an api set, processthreads-l1-1-3, the import list did not have) */
        HMODULE Kb = GetModuleHandleW(L"kernelbase.dll");
        FARPROC Fn = Kb != NULL ? GetProcAddress(Kb, "SetThreadIdealProcessor") : NULL;

        if (Fn != NULL) {
            (void)((DWORD(WINAPI *)(HANDLE, DWORD))(void *)Fn)(GetCurrentThread(), Si.dwNumberOfProcessors - 1);
        }
    }
    (void)Param;
    gWorkerTid = GetCurrentThreadId();
    (void)SetThreadStackGuarantee(&Guarantee);      /* room for the handler after a stack overflow */
    w64u_worker();
    gWorkerTid = 0;
    return 0;
}

static int StartWorker(void)
{
    HANDLE h = CreateThread(NULL, 8u << 20, WorkerMain, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);

    if (h == NULL) {
        return -1;
    }
    CloseHandle(h);
    return 0;
}

static void Wake(void)
{
    SetEvent(gWake);
}

static void Wait(void)
{
    (void)WaitForSingleObject(gWake, INFINITE);
}

static const char *Base(const char *Path)
{
    const char *b = Path;

    for (; Path != NULL && *Path; Path++) {
        if (*Path == '\\' || *Path == '/') {
            b = Path + 1;
        }
    }
    return b;
}

static int Compile(const W64U_JOB *Job, W64U_CRESULT *Out)
{
    DWORD Code = 0;
    ULONG64 At = 0;
    int Stop = 0;

    __try {
        (void)w64u_compile(Job, Out);
    } __except (Code = GetExceptionCode(),
                At = (ULONG64)(GetExceptionInformation())->ExceptionRecord->ExceptionAddress,
                EXCEPTION_EXECUTE_HANDLER) {
        ZeroMemory(Out, sizeof(*Out));
        if (Code == W64U_FATAL_CODE) {
            static const char *const Kind[] = { "?", "abort", "exit", "unreachable" };
            Out->Status = W64UMD_C_FATAL;
            Out->Detail = (ULONG)gFatalLine;
            _snprintf_s(Out->Message, sizeof(Out->Message), _TRUNCATE, "%s at %s:%d",
                        Kind[gFatalKind >= 1 && gFatalKind <= 3 ? gFatalKind : 0], Base(gFatalFile), gFatalLine);
        } else {
            Out->Status = W64UMD_C_EXCEPTION;
            Out->Detail = Code;
            _snprintf_s(Out->Message, sizeof(Out->Message), _TRUNCATE, "exception %08lx at Woa64GpuUmd+%llx",
                        (unsigned long)Code, (unsigned long long)(At - (ULONG64)(ULONG_PTR)gSelf));
        }
        /* the stack's guard page is spent after an overflow: this thread ends, another one takes over */
        Stop = Code == EXCEPTION_STACK_OVERFLOW;
    }
    return Stop;
}

static ULONG64 UptimeMs(void)
{
    return GetTickCount64();
}

/* the replay job's build (the compile thread), contained as a compile is: step A1, the captured frame */
static ULONG Build(const struct W64U_CAPTURE *Cap, void *Out, ULONG Size, ULONG *Why)
{
    ULONG Bytes = 0;

    __try {
        Bytes = w64u_replay_a1(Cap, Out, Size, Why);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Bytes = 0;
        *Why = 7;
    }
    return Bytes;
}

/* the direct path: the present waits for the compile thread to build its frame's job */
static HANDLE gBuilt;

static void BuiltSet(void)
{
    if (gBuilt != NULL) {
        SetEvent(gBuilt);
    }
}

static void BuiltWait(ULONG Ms)
{
    if (gBuilt != NULL) {
        (void)WaitForSingleObject(gBuilt, Ms);
    }
}

/*
 * An opened shared surface's address in this process (0: none): our own lock of it, as the rasterizer makes its own
 * (pfnLockCb, flags DonotWait | IgnoreSync: what its LockKmMemoryStatic passes for a lock it does not keep). Such a
 * surface lives in its backing store only (r160: in no segment); the rasterizer has it locked for as long as it has
 * it open, so ours maps the same pages and does not wait. Released by Unlock after the mark's escape.
 */
static ULONG64 LockSurface(const W64U_DEVREC *Dev, ULONG Km)
{
    const D3DDDI_DEVICECALLBACKS *Cb = (const D3DDDI_DEVICECALLBACKS *)Dev->Ctx[2];
    D3DDDICB_LOCK L;

    if (Cb == NULL || Cb->pfnLockCb == NULL || Cb->pfnUnlockCb == NULL || Km == 0) {
        return 0;
    }
    ZeroMemory(&L, sizeof(L));
    L.hAllocation = Km;
    L.Flags.DonotWait = 1;
    L.Flags.IgnoreSync = 1;
    if (FAILED(Cb->pfnLockCb((HANDLE)Dev->Ctx[1], &L)) || L.pData == NULL) {
        return 0;
    }
    return (ULONG64)(ULONG_PTR)L.pData;
}

static void UnlockSurface(const W64U_DEVREC *Dev, ULONG Km)
{
    const D3DDDI_DEVICECALLBACKS *Cb = (const D3DDDI_DEVICECALLBACKS *)Dev->Ctx[2];
    D3DDDICB_UNLOCK U;
    D3DKMT_HANDLE H = Km;

    ZeroMemory(&U, sizeof(U));
    U.NumAllocations = 1;
    U.phAllocations = &H;
    (void)Cb->pfnUnlockCb((HANDLE)Dev->Ctx[1], &U);
}

/* the captured frame is complete (under the census lock, from its present): the miniport keeps what it shows, and
   copies (or, KEEP, maps) the surfaces of other processes it read (step A2), from their addresses here */
static void Mark(void *hDevice, ULONG Frame, const ULONG *Km, ULONG Surfaces, ULONG Target)
{
    W64U_DEVREC Rec;
    W64UMD_MARK M;
    ULONG i;

    if (!w64u_device_rec(hDevice, &Rec)) {
        return;
    }
    ZeroMemory(&M, sizeof(M));
    M.Code = W64UMD_ESC_CODE;
    M.Version = W64UMD_ESC_MARK;
    M.Size = sizeof(M);
    M.Frame = Frame;
    M.TickMs = GetTickCount64();
    M.Target = Target;
    for (i = 0; i < Surfaces && i < W64UMD_MARK_SURFACES; i++) {
        M.Km[i] = Km[i];
        M.Va[i] = LockSurface(&Rec, Km[i]);
    }
    M.Surfaces = i;
    if (EscapeCb(&Rec, &M, sizeof(M)) == E_INVALIDARG) {
        M.Size = W64UMD_MARK_SIZE_A2;                   /* (an older miniport refuses the size) */
        (void)EscapeCb(&Rec, &M, W64UMD_MARK_SIZE_A2);
    }
    for (i = 0; i < M.Surfaces; i++) {
        if (M.Va[i] != 0) {
            UnlockSurface(&Rec, M.Km[i]);
        }
    }
}

/* step A2: what the miniport knows of an allocation this process opened (from OpenResource, under the lock) */
static int Describe(void *hDevice, ULONG Km, ULONG *Width, ULONG *Height, ULONG *Format, ULONG *Pitch)
{
    W64U_DEVREC Rec;
    W64UMD_SURFACE S;

    if (!w64u_device_rec(hDevice, &Rec)) {
        return -1;
    }
    ZeroMemory(&S, sizeof(S));
    S.Code = W64UMD_ESC_CODE;
    S.Version = W64UMD_ESC_SURFACE;
    S.Size = sizeof(S);
    S.Km = Km;
    S.Status = -1;                                      /* left so by a miniport that does not know the escape */
    if (FAILED(EscapeCb(&Rec, &S, sizeof(S))) || S.Status != 0 || (S.Bpp != 4 && S.Bpp != 1)) {
        return -1;
    }
    *Width = S.Width;
    *Height = S.Height;
    *Format = S.Format;
    *Pitch = S.Pitch;
    return 0;
}

/* step B0: a job (or why there is none) to the miniport in one escape that names it in this process */
static LONG SendJob(void *hDevice, const void *Job, ULONG Bytes, ULONG Why, ULONG Frame, ULONG CaptureUs,
                    ULONG BuildUs, ULONG SendUs)
{
    W64U_DEVREC Rec;
    W64UMD_JOB J;

    if (!w64u_device_rec(hDevice, &Rec)) {
        return 0;
    }
    ZeroMemory(&J, sizeof(J));
    J.Code = W64UMD_ESC_CODE;
    J.Version = W64UMD_ESC_JOB;
    J.Size = sizeof(J);
    J.Why = Job != NULL ? 0 : (Why != 0 ? Why : 8);
    J.Data = (ULONG64)(ULONG_PTR)Job;
    J.Bytes = Job != NULL ? Bytes : 0;
    J.Frame = Frame;
    J.CaptureUs = CaptureUs;
    J.BuildUs = BuildUs;
    J.SendUs = SendUs;
    if (FAILED(EscapeCb(&Rec, &J, sizeof(J)))) {
        return J.Answer != 0 ? J.Answer : W64UMD_JOB_REFUSED;
    }
    return J.Answer;
}

/* this process is dwm.exe (the only one that replays) */
static BOOL IsDwm(void)
{
    WCHAR Path[MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, Path, MAX_PATH), i;
    const WCHAR *b = Path;

    if (n == 0 || n >= MAX_PATH) {
        return FALSE;
    }
    for (i = 0; i < n; i++) {
        if (Path[i] == L'\\' || Path[i] == L'/') {
            b = Path + i + 1;
        }
    }
    return CompareStringOrdinal(b, -1, L"dwm.exe", -1, TRUE) == CSTR_EQUAL;
}

static int ModuleOf(ULONG64 Address, char Name[32], ULONG64 *ModBase, ULONG *Size)
{
    HMODULE m = NULL;
    WCHAR Path[MAX_PATH];
    const WCHAR *b;
    const IMAGE_DOS_HEADER *Dos;
    const IMAGE_NT_HEADERS *Nt;
    DWORD n, i;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(ULONG_PTR)Address, &m) || m == NULL) {
        return 0;
    }
    n = GetModuleFileNameW(m, Path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return 0;
    }
    for (b = Path, i = 0; i < n; i++) {
        if (Path[i] == L'\\' || Path[i] == L'/') {
            b = Path + i + 1;
        }
    }
    for (i = 0; i < 31 && b[i] != 0; i++) {
        Name[i] = b[i] < 0x80 ? (char)b[i] : '?';
    }
    Name[i] = 0;
    *ModBase = (ULONG64)(ULONG_PTR)m;
    Dos = (const IMAGE_DOS_HEADER *)m;
    Nt = (const IMAGE_NT_HEADERS *)((const UCHAR *)m + Dos->e_lfanew);
    *Size = Nt->OptionalHeader.SizeOfImage;
    return 1;
}

/* a frame record on this thread's stack */
static int FrameOk(ULONG64 Fp)
{
    const NT_TIB *Tib = (const NT_TIB *)NtCurrentTeb();

    return Fp != 0 && (Fp & 7) == 0 && Fp >= (ULONG64)(ULONG_PTR)Tib->StackLimit &&
           Fp + 16 <= (ULONG64)(ULONG_PTR)Tib->StackBase;
}

/* ---------------------------------------------------------------------------------------------------------------- */

static ULONG DeviceTableSlots(ULONG Interface, ULONG Version)
{
    switch (Interface) {
    case IFACE_WDDM1_3: return sizeof(D3DWDDM1_3DDI_DEVICEFUNCS) / sizeof(void *);
    case IFACE_WDDM2_0: return ((Version >> 16) < 9 ? 0x538u : (ULONG)sizeof(D3DWDDM2_0DDI_DEVICEFUNCS)) / sizeof(void *);
    case IFACE_WDDM2_1: return sizeof(D3DWDDM2_1DDI_DEVICEFUNCS) / sizeof(void *);
    case IFACE_WDDM2_2: return sizeof(D3DWDDM2_2DDI_DEVICEFUNCS) / sizeof(void *);
    case IFACE_WDDM2_6: return sizeof(D3DWDDM2_2DDI_DEVICEFUNCS) / sizeof(void *) + 2;    /* our SDK lacks the type */
    case IFACE_LEVEL9:  return LEVEL9_TABLE_BYTES / sizeof(void *);
    default:            return 0;
    }
}

static HANDLE RuntimeAdapter(void *hDrv)
{
    HANDLE h = NULL;
    ULONG i;

    AcquireSRWLockShared(&gLoadLock);
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if (gAdapters[i].hDrv == hDrv) {
            h = gAdapters[i].hRT;
            break;
        }
    }
    ReleaseSRWLockShared(&gLoadLock);
    return h;
}

/* ---------------------------------------------------------------------------------------------------------------- */
/* adapter functions                                                                                                */

static SIZE_T APIENTRY CalcPrivateDeviceSize(D3D10DDI_HADAPTER hAdapter, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *a)
{
    w64u_count(W64UMD_SLOT_ADAPTER + 0);
    return gWarpFuncs.pfnCalcPrivateDeviceSize(hAdapter, a);
}

/*
 * The allocations the rasterizer makes: its devices get a copy of the runtime's callbacks whose pfnAllocateCb notes
 * the kernel handle it got while the rasterizer's CreateResource runs on the thread (the rasterizer names no
 * resource in the call). The observer, which runs before that CreateResource, says where the note goes (KmNote) and
 * ends it at the thread's next call. With it the miniport can read a texture of this process the way it reads a
 * surface of another.
 */
#define CB_TABLES 8
static struct { const D3DDDI_DEVICECALLBACKS *Orig; D3DDDI_DEVICECALLBACKS T; } gCb[CB_TABLES];
static PFND3DDDI_ALLOCATECB gAllocateCb;
static DWORD gTlsKm = TLS_OUT_OF_INDEXES;
static BOOL gNoteAllocs;

static HRESULT APIENTRY AllocateNoted(HANDLE hDevice, D3DDDICB_ALLOCATE *p)
{
    HRESULT hr = gAllocateCb(hDevice, p);
    ULONG *Km = (ULONG *)TlsGetValue(gTlsKm);

    if (Km != NULL && SUCCEEDED(hr) && p != NULL) {
        /* one allocation, in one call: the resource's; anything else: not known */
        *Km = *Km == 0 && p->NumAllocations == 1 && p->pAllocationInfo != NULL ? p->pAllocationInfo[0].hAllocation
                                                                              : W64U_KM_NONE;
    }
    return hr;
}

static void KmNote(ULONG *Km)
{
    if (Km != NULL || TlsGetValue(gTlsKm) != NULL) {
        (void)TlsSetValue(gTlsKm, Km);
    }
}

/* the callbacks the rasterizer's device gets: the runtime's, or their noting copy */
static const D3DDDI_DEVICECALLBACKS *NotedCallbacks(const D3DDDI_DEVICECALLBACKS *Cb)
{
    const D3DDDI_DEVICECALLBACKS *Out = Cb;
    ULONG i;

    if (!gNoteAllocs || Cb == NULL || Cb->pfnAllocateCb == NULL) {
        return Cb;
    }
    AcquireSRWLockExclusive(&gLoadLock);
    if (gAllocateCb == NULL || gAllocateCb == Cb->pfnAllocateCb) {
        for (i = 0; i < CB_TABLES && gCb[i].Orig != NULL && gCb[i].Orig != Cb; i++) {
        }
        if (i < CB_TABLES) {
            gAllocateCb = Cb->pfnAllocateCb;
            gCb[i].T = *Cb;
            gCb[i].T.pfnAllocateCb = AllocateNoted;
            gCb[i].Orig = Cb;
            Out = &gCb[i].T;
        }
    }
    ReleaseSRWLockExclusive(&gLoadLock);
    return Out;
}

static HRESULT APIENTRY CreateDevice(D3D10DDI_HADAPTER hAdapter, D3D10DDIARG_CREATEDEVICE *a)
{
    const D3DDDI_DEVICECALLBACKS *Cb = a->pKTCallbacks;
    HRESULT hr;
    ULONG Slots;

    w64u_count(W64UMD_SLOT_ADAPTER + 1);
    a->pKTCallbacks = NotedCallbacks(Cb);
    hr = gWarpFuncs.pfnCreateDevice(hAdapter, a);
    a->pKTCallbacks = Cb;
    w64u_note_create(a->Interface, a->Version, a->Flags, hr);
    if (FAILED(hr)) {
        return hr;
    }
    Slots = DeviceTableSlots(a->Interface, a->Version);
    if (Slots == 0) {
        w64u_flag(W64UMD_F_UNWRAPPED);
    } else if (a->pDeviceFuncs != NULL) {
        (void)w64u_wrap_device(a->Interface, (void **)a->pDeviceFuncs, Slots, (ULONG)DESTROY_SLOT);
    }
    if (a->DXGIBaseDDI.pDXGIDDIBaseFunctions2 != NULL) {
        (void)w64u_wrap_dxgi((void **)a->DXGIBaseDDI.pDXGIDDIBaseFunctions2, W64U_DXGI_WRAP);
    }
    if (w64u_device_add(a->hDrvDevice.pDrvPrivate, RuntimeAdapter(hAdapter.pDrvPrivate), a->hRTDevice.handle,
                        (void *)a->pKTCallbacks)) {
        w64u_send(a->hDrvDevice.pDrvPrivate, 0);
    }
    return hr;
}

static HRESULT APIENTRY CloseAdapter(D3D10DDI_HADAPTER hAdapter)
{
    ULONG i;

    w64u_count(W64UMD_SLOT_ADAPTER + 2);
    AcquireSRWLockExclusive(&gLoadLock);
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if (gAdapters[i].hDrv == hAdapter.pDrvPrivate) {
            gAdapters[i].hDrv = NULL;
        }
    }
    ReleaseSRWLockExclusive(&gLoadLock);
    return gWarpFuncs.pfnCloseAdapter(hAdapter);
}

static HRESULT APIENTRY GetSupportedVersions(D3D10DDI_HADAPTER hAdapter, UINT32 *puEntries, UINT64 *pVersions)
{
    HRESULT hr;

    w64u_count(W64UMD_SLOT_ADAPTER + 3);
    hr = gWarpFuncs.pfnGetSupportedVersions(hAdapter, puEntries, pVersions);
    if (SUCCEEDED(hr) && pVersions != NULL && puEntries != NULL) {
        w64u_note_versions(pVersions, *puEntries);
    }
    return hr;
}

static HRESULT APIENTRY GetCaps(D3D10DDI_HADAPTER hAdapter, const D3D10_2DDIARG_GETCAPS *a)
{
    HRESULT hr;
    ULONG Value = 0;

    w64u_count(W64UMD_SLOT_ADAPTER + 4);
    hr = gWarpFuncs.pfnGetCaps(hAdapter, a);
    if (SUCCEEDED(hr) && a->pData != NULL && a->DataSize >= sizeof(ULONG)) {
        if ((gConfig & W64UMD_CFG_FL10) && a->Type == D3D11DDICAPS_3DPIPELINESUPPORT) {
            ((D3D11DDI_3DPIPELINESUPPORT_CAPS *)a->pData)->Caps &= FL10_PIPELINES;
            w64u_flag(W64UMD_F_FL10);
        }
        CopyMemory(&Value, a->pData, sizeof(Value));
    }
    w64u_note_cap((ULONG)a->Type, a->DataSize, SUCCEEDED(hr), Value);
    return hr;
}

/* ---------------------------------------------------------------------------------------------------------------- */

static BOOL LoadRasterizer(void)
{
    BOOL Ok;

    AcquireSRWLockExclusive(&gLoadLock);
    if (gWarpOpen == NULL) {
        /* our thunks stay in the runtime's tables for the life of the process: never unloaded */
        (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                 (LPCWSTR)(void *)&LoadRasterizer, &gSelf);
        w64u_init(&gCountOnly);
        gWarp = LoadLibraryExW(L"d3d10warp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (gWarp != NULL) {
            gWarpOpen = (PFND3D10DDI_OPENADAPTER)(void *)GetProcAddress(gWarp, "OpenAdapter10_2");
        }
    }
    Ok = gWarpOpen != NULL;
    ReleaseSRWLockExclusive(&gLoadLock);
    return Ok;
}

/* once, at the first adapter (under gLoadLock): the miniport's configuration, then stage 2 as configured */
static void SetUp(const D3D10DDIARG_OPENADAPTER *a)
{
    ULONG Buf[W64UMD_CFG_QUERY_SIZE / sizeof(ULONG)];
    D3DDDICB_QUERYADAPTERINFO Q;
    W64U_OBS_PLATFORM O;

    ZeroMemory(Buf, sizeof(Buf));
    Q.pPrivateDriverData = Buf;
    Q.PrivateDriverDataSize = sizeof(Buf);
    if (a->pAdapterCallbacks != NULL && a->pAdapterCallbacks->pfnQueryAdapterInfoCb != NULL &&
        SUCCEEDED(a->pAdapterCallbacks->pfnQueryAdapterInfoCb(a->hRTAdapter.handle, &Q)) &&
        Buf[4] == W64UMD_CFG_MAGIC) {
        gConfig = Buf[5];
    }
    if (gConfig & W64UMD_CFG_NO_OBSERVE) {
        return;
    }
    QueryPerformanceFrequency(&gQpf);
    gWake = CreateEventExW(NULL, NULL, 0, EVENT_MODIFY_STATE | SYNCHRONIZE);
    ZeroMemory(&O, sizeof(O));
    O.Config = gConfig;
    O.Micros = Micros;
    O.Alloc = Alloc;
    O.Free = Free;
    if (gWake != NULL && !(gConfig & W64UMD_CFG_NO_COMPILE)) {
        O.StartWorker = StartWorker;
        O.Wake = Wake;
        O.Wait = Wait;
        O.Compile = Compile;
        /* stage 3 step A: dwm's first captured frame after 120 s (30 s with REPLAY_SOON) sends one replay job */
        if (!(gConfig & W64UMD_CFG_NO_REPLAY) && IsDwm()) {
            O.UptimeMs = UptimeMs;
            O.Build = Build;
            O.Mark = Mark;
            O.Describe = Describe;
            if (gConfig & W64UMD_CFG_DIRECT) {
                gBuilt = CreateEventW(NULL, FALSE, FALSE, NULL);
                O.BuiltSet = BuiltSet;
                O.BuiltWait = BuiltWait;
            }
            gTlsKm = TlsAlloc();
            if (gTlsKm != TLS_OUT_OF_INDEXES) {
                gNoteAllocs = TRUE;
                O.KmNote = KmNote;
            }
            if (gConfig & W64UMD_CFG_REPLAY_LOOP) {
                O.SendJob = SendJob;            /* step B0: every Nth frame, the whole boot */
            }
            O.ReplayAfterMs = (gConfig & W64UMD_CFG_REPLAY_SOON) ? 30000 : 120000;
        }
    }
    O.ModuleOf = ModuleOf;
    O.FrameOk = FrameOk;
    w64u_observe_init(&O);
    w64u_init(&gObserving);         /* before any device: CreateDevice is wrapped only after this returns */
    w64u_flag(W64UMD_F_OBSERVING);
}

__declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *a)
{
    D3D10_2DDI_ADAPTERFUNCS *F;
    HRESULT hr;
    ULONG i;

    if (a == NULL || !LoadRasterizer()) {
        return E_FAIL;              /* the runtime goes on with the next UserModeDriverName entry it may use */
    }
    w64u_count(W64UMD_SLOT_OPENADAPTER);
    w64u_note_open(a->Interface, a->Version);
    hr = gWarpOpen(a);
    F = a->pAdapterFuncs_2;
    if (FAILED(hr) || F == NULL) {
        return hr;
    }
    AcquireSRWLockExclusive(&gLoadLock);
    if (!gSetUp) {
        /* under the lock: no other adapter puts our CreateDevice in front before the observers are set up */
        gSetUp = TRUE;
        SetUp(a);
    }
    if (gWarpFuncs.pfnCreateDevice == NULL) {
        gWarpFuncs = *F;
    }
    for (i = 0; i < MAX_ADAPTERS; i++) {
        if (gAdapters[i].hDrv == NULL) {
            gAdapters[i].hDrv = a->hAdapter.pDrvPrivate;
            gAdapters[i].hRT = a->hRTAdapter.handle;
            break;
        }
    }
    ReleaseSRWLockExclusive(&gLoadLock);
    /* only functions the rasterizer gave are put in front of (a NULL stays NULL); one it gave differently from the
       first adapter is left alone */
    if (F->pfnCalcPrivateDeviceSize == gWarpFuncs.pfnCalcPrivateDeviceSize && F->pfnCalcPrivateDeviceSize != NULL) {
        F->pfnCalcPrivateDeviceSize = CalcPrivateDeviceSize;
    }
    if (F->pfnCreateDevice == gWarpFuncs.pfnCreateDevice && F->pfnCreateDevice != NULL) {
        F->pfnCreateDevice = CreateDevice;
    }
    if (F->pfnCloseAdapter == gWarpFuncs.pfnCloseAdapter && F->pfnCloseAdapter != NULL) {
        F->pfnCloseAdapter = CloseAdapter;
    }
    if (F->pfnGetSupportedVersions == gWarpFuncs.pfnGetSupportedVersions && F->pfnGetSupportedVersions != NULL) {
        F->pfnGetSupportedVersions = GetSupportedVersions;
    }
    if (F->pfnGetCaps == gWarpFuncs.pfnGetCaps && F->pfnGetCaps != NULL) {
        F->pfnGetCaps = GetCaps;
    }
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE Instance, DWORD Reason, LPVOID Reserved)
{
    (void)Reserved;
    if (Reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(Instance);
        (void)_set_invalid_parameter_handler(InvalidParameter);
    }
    return TRUE;
}
