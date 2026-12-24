/*
 * w64ddi.h: the parts of the Direct3D 10/11 user-mode DDI the observers read (observe.c), as fixed-width mirrors, so
 * that the same code runs in the DLL and in the host test (LP64 Linux, where the Windows SDK headers do not exist and
 * `long` is 64 bits). umd.c checks every offset and size here against the 16299 SDK's d3d10umddi.h at compile time.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * Slot numbers are entries of the device function table (byte offset / 8). They are the same in the WDDM 1.3, 2.0,
 * 2.1 and 2.2 tables and in the rasterizer's level-9 table (a 2.2 table with entries appended): the tables differ
 * in their length and in a few argument structures whose leading fields (all the observers read) are the same.
 */
#ifndef W64DDI_H
#define W64DDI_H

#include <stdint.h>

/* device table entries the observers act on */
enum w64d_slot {
    W64D_VS_SET_CB = 1, W64D_PS_SET_SRV = 2, W64D_PS_SET_SHADER = 3, W64D_PS_SET_SAMPLERS = 4,
    W64D_VS_SET_SHADER = 5, W64D_DRAW_INDEXED = 6, W64D_DRAW = 7,
    W64D_DYN_IA_MAP_NOOVERWRITE = 8, W64D_DYN_IA_UNMAP = 9, W64D_DYN_CB_MAP_DISCARD = 10,
    W64D_DYN_IA_MAP_DISCARD = 11, W64D_DYN_CB_UNMAP = 12,
    W64D_PS_SET_CB = 13, W64D_IA_SET_LAYOUT = 14, W64D_IA_SET_VB = 15, W64D_IA_SET_IB = 16,
    W64D_DRAW_INDEXED_INSTANCED = 17, W64D_DRAW_INSTANCED = 18, W64D_DYN_RES_MAP_DISCARD = 19,
    W64D_DYN_RES_UNMAP = 20, W64D_GS_SET_SHADER = 22, W64D_IA_SET_TOPOLOGY = 23, W64D_STAGING_MAP = 24,
    W64D_STAGING_UNMAP = 25, W64D_VS_SET_SRV = 26, W64D_VS_SET_SAMPLERS = 27, W64D_RESOURCE_MAP = 52,
    W64D_RESOURCE_UNMAP = 53,
    W64D_SET_RENDER_TARGETS = 30, W64D_SET_BLEND = 33, W64D_SET_DEPTH = 34, W64D_SET_RASTER = 35,
    W64D_COPY_REGION = 38, W64D_UPDATE_UP = 39, W64D_SET_VIEWPORTS = 42, W64D_SET_SCISSORS = 43,
    W64D_CLEAR_RTV = 44, W64D_CLEAR_DSV = 45, W64D_COPY = 50,
    W64D_CREATE_RESOURCE = 58, W64D_OPEN_RESOURCE = 59, W64D_DESTROY_RESOURCE = 60,
    W64D_CREATE_SRV = 62, W64D_DESTROY_SRV = 63, W64D_CREATE_RTV = 65, W64D_DESTROY_RTV = 66,
    W64D_CREATE_DSV = 68, W64D_DESTROY_DSV = 69, W64D_CREATE_LAYOUT = 71, W64D_DESTROY_LAYOUT = 72,
    W64D_CREATE_BLEND = 74, W64D_DESTROY_BLEND = 75, W64D_CREATE_DEPTH = 77, W64D_DESTROY_DEPTH = 78,
    W64D_CREATE_RASTER = 80, W64D_DESTROY_RASTER = 81, W64D_CREATE_VS = 83, W64D_CREATE_GS = 84,
    W64D_CREATE_PS = 85, W64D_CREATE_GS_SO = 87, W64D_DESTROY_SHADER = 88, W64D_CREATE_SAMPLER = 90,
    W64D_DESTROY_SAMPLER = 91, W64D_CHECK_FORMAT = 95, W64D_CHECK_MSQL = 96, W64D_CHECK_COUNTER_INFO = 97,
    W64D_DESTROY_DEVICE = 99, W64D_HS_SET_SHADER = 107, W64D_DS_SET_SHADER = 111, W64D_CREATE_HS = 114,
    W64D_CREATE_DS = 115, W64D_CREATE_CS = 131, W64D_CS_SET_SHADER = 132, W64D_CREATE_UAV = 137,
    W64D_DESTROY_UAV = 138, W64D_DISCARD = 150,
    W64D_DRAW_AUTO = 41, W64D_GEN_MIPS = 49, W64D_RESOLVE = 51, W64D_CONVERT = 101, W64D_CONVERT_REGION = 102,
    W64D_DRAW_INDEXED_INDIRECT = 103, W64D_DRAW_INDIRECT = 104, W64D_CLEAR_VIEW = 154,
    W64D_SLOTS_OBSERVED = 164                   /* every slot above is below this: the shortest table (WDDM 1.3) */
};

/* DXGI base function table entries (DXGI1_3_DDI_BASE_FUNCTIONS): a present ends a frame */
enum w64d_dxgi_slot {
    W64D_DXGI_PRESENT = 0, W64D_DXGI_ROTATE = 5, W64D_DXGI_BLT = 6, W64D_DXGI_BLT1 = 8, W64D_DXGI_PRESENT1 = 16,
};

/* D3D10DDI_MIPINFO */
typedef struct W64D_MIPINFO {
    uint32_t TexelWidth, TexelHeight, TexelDepth, PhysicalWidth, PhysicalHeight, PhysicalDepth;
} W64D_MIPINFO;

/* D3D10_DDIARG_SUBRESOURCE_UP: CreateResource's initial data, one per subresource */
typedef struct W64D_SUBRESOURCE_UP {
    const void *pSysMem;
    uint32_t SysMemPitch, SysMemSlicePitch;
} W64D_SUBRESOURCE_UP;

/* D3D10DDI_MAPPED_SUBRESOURCE: what a Map fills (its last argument, after the call) */
typedef struct W64D_MAPPED {
    void *pData;
    uint32_t RowPitch, DepthPitch;
} W64D_MAPPED;

/* D3D10DDIARG_OPENRESOURCE: a shared resource of another process opened. The allocations' array is
   D3DDDI_OPENALLOCATIONINFO or ..INFO2 (WDDM 2): both begin with the allocation's kernel handle, all this reads */
typedef struct W64D_OPENRESOURCE {
    uint32_t NumAllocations;
    const uint32_t *pOpenAllocationInfo;    /* -> hAllocation of the first */
    uint32_t hKMResource;
    void *pPrivateDriverData;
    uint32_t PrivateDriverDataSize;
} W64D_OPENRESOURCE;

/* D3D10_DDI_BOX (UpdateSubresourceUP's destination, CopyRegion's source) */
typedef struct W64D_BOX {
    uint32_t left, top, front, right, bottom, back;
} W64D_BOX;

/* D3D11DDIARG_CREATERESOURCE */
typedef struct W64D_CREATERESOURCE {
    const W64D_MIPINFO *pMipInfoList;
    const void *pInitialDataUP;
    uint32_t ResourceDimension;         /* D3D10DDIRESOURCE_TYPE: 1 buffer, 2 tex1d, 3 tex2d, 4 tex3d, 5 cube */
    uint32_t Usage;                     /* D3D10_DDI_RESOURCE_USAGE: 0 default, 1 immutable, 2 dynamic, 3 staging */
    uint32_t BindFlags;
    uint32_t MapFlags;
    uint32_t MiscFlags;
    uint32_t Format;                    /* DXGI_FORMAT */
    uint32_t SampleCount, SampleQuality;
    uint32_t MipLevels;
    uint32_t ArraySize;
    const void *pPrimaryDesc;
    uint32_t ByteStride;
    uint32_t DecoderBufferType;
    uint32_t TextureLayout;
} W64D_CREATERESOURCE;

/* D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW / ..._CREATERENDERTARGETVIEW / D3D11DDIARG_CREATEUNORDEREDACCESSVIEW
   (the WDDM 1.3 versions share the leading fields): resource, format, dimension, then a union of per-dimension
   fields (first mip / mip count / first slice / slice count for textures) */
typedef struct W64D_CREATEVIEW {
    void *hDrvResource;
    uint32_t Format;
    uint32_t ResourceDimension;
    uint32_t U[4];
} W64D_CREATEVIEW;

/* D3D11DDIARG_CREATEDEPTHSTENCILVIEW: Flags before the union */
typedef struct W64D_CREATEDSV {
    void *hDrvResource;
    uint32_t Format;
    uint32_t ResourceDimension;
    uint32_t Flags;
    uint32_t U[3];
} W64D_CREATEDSV;

/* D3D10DDIARG_INPUT_ELEMENT_DESC, D3D10DDIARG_CREATEELEMENTLAYOUT */
typedef struct W64D_ELEMENT {
    uint32_t InputSlot, AlignedByteOffset, Format, InputSlotClass, InstanceDataStepRate, InputRegister;
} W64D_ELEMENT;

typedef struct W64D_CREATELAYOUT {
    const W64D_ELEMENT *pVertexElements;
    uint32_t NumElements;
} W64D_CREATELAYOUT;

/* D3D11_1_DDI_BLEND_DESC */
typedef struct W64D_RT_BLEND {
    int32_t BlendEnable, LogicOpEnable;
    uint32_t SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha, LogicOp;
    uint8_t RenderTargetWriteMask;
} W64D_RT_BLEND;

typedef struct W64D_BLEND_DESC {
    int32_t AlphaToCoverageEnable, IndependentBlendEnable;
    W64D_RT_BLEND RenderTarget[8];
} W64D_BLEND_DESC;

/* D3D10_DDI_DEPTH_STENCIL_DESC */
typedef struct W64D_STENCILOP {
    uint32_t StencilFailOp, StencilDepthFailOp, StencilPassOp, StencilFunc;
} W64D_STENCILOP;

typedef struct W64D_DEPTH_DESC {
    int32_t DepthEnable;
    uint32_t DepthWriteMask, DepthFunc;
    int32_t StencilEnable, FrontEnable, BackEnable;
    uint8_t StencilReadMask, StencilWriteMask;
    W64D_STENCILOP FrontFace, BackFace;
} W64D_DEPTH_DESC;

/* D3DWDDM2_0DDI_RASTERIZER_DESC (WDDM 1.3: D3D11_1_DDI_RASTERIZER_DESC, the same without the last field) */
typedef struct W64D_RASTER_DESC {
    uint32_t FillMode, CullMode;
    int32_t FrontCounterClockwise, DepthBias;
    float DepthBiasClamp, SlopeScaledDepthBias;
    int32_t DepthClipEnable, ScissorEnable, MultisampleEnable, AntialiasedLineEnable;
    uint32_t ForcedSampleCount;
} W64D_RASTER_DESC;

/* D3D10_DDI_SAMPLER_DESC */
typedef struct W64D_SAMPLER_DESC {
    uint32_t Filter, AddressU, AddressV, AddressW;
    float MipLODBias;
    uint32_t MaxAnisotropy, ComparisonFunc;
    float BorderColor[4];
    float MinLOD, MaxLOD;
} W64D_SAMPLER_DESC;

/* D3D11_1DDIARG_SIGNATURE_ENTRY2, D3D11_1DDIARG_STAGE_IO_SIGNATURES */
typedef struct W64D_SIGENTRY {
    uint32_t SystemValue;               /* D3D10_SB_NAME */
    uint32_t Register;
    uint8_t Mask;
    uint8_t Stream;
    uint32_t RegisterComponentType;     /* D3D10_SB_REGISTER_COMPONENT_TYPE: 1 uint, 2 sint, 3 float */
    uint32_t MinPrecision;
} W64D_SIGENTRY;

typedef struct W64D_SIGNATURES {
    const W64D_SIGENTRY *pInputSignature;
    uint32_t NumInputSignatureEntries;
    const W64D_SIGENTRY *pOutputSignature;
    uint32_t NumOutputSignatureEntries;
} W64D_SIGNATURES;

/* D3D10_DDI_VIEWPORT, D3D10_DDI_RECT (a RECT: 32-bit LONGs) */
typedef struct W64D_VIEWPORT {
    float TopLeftX, TopLeftY, Width, Height, MinDepth, MaxDepth;
} W64D_VIEWPORT;

typedef struct W64D_RECT {
    int32_t left, top, right, bottom;
} W64D_RECT;

#endif
