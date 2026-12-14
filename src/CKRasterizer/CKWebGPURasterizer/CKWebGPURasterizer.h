#pragma once
#include "CKRasterizer.h"
#include <webgpu/webgpu.h>

#define CKWEBGPU_DEVICE_PROPERTY "CKRasterizer.WebGPU.device"
#define CKWEBGPU_TEXTURE_GUID CKGUID(0x54738e45, 0xd92ef130)

struct CKWebGPUHostDevice {
    WGPUInstance Instance;
    WGPUAdapter Adapter;
    WGPUDevice Device;
};
struct CKWebGPUTextureImportData {
    WGPUDevice Device;
    WGPUTexture Texture;
};

inline CKBOOL CKWebGPUImportTexture(CKRasterizerContext *ctx, const CKTextureDesc *desc, WGPUDevice device,
                                    WGPUTexture texture, CKDWORD *out) {
    if (out)
        *out = 0;
    if (!ctx || !desc || !device || !texture || !out)
        return FALSE;
    CKWebGPUTextureImportData data{device, texture};
    CKTextureImportDesc source{CKWEBGPU_TEXTURE_GUID, &data, sizeof(data)};
    return ctx->ImportTexture(desc, &source, out);
}

#ifdef CKWEBGPU_RASTERIZER_STATIC
void CKWebGPURasterizerGetInfo(CKRasterizerInfo *info);
#endif
