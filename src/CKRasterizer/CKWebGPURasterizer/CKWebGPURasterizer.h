#ifndef CKWEBGPURASTERIZER_H
#define CKWEBGPURASTERIZER_H

#include "CKRasterizer.h"

#include <webgpu/webgpu.h>

// Set this window property to a CKWebGPUHostDevice before creating the Context.
// The Context retains its own references to the host objects.
#define CKWEBGPU_DEVICE_PROPERTY "CKRasterizer.WebGPU.device"

// Imported textures are caller-owned and must belong to the Context device.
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

inline CKBOOL CKWebGPUImportTexture(CKRasterizerContext *Context,
                                    const CKTextureDesc *Desc,
                                    WGPUDevice Device,
                                    WGPUTexture Texture,
                                    CKDWORD *OutTexture)
{
    if (OutTexture)
        *OutTexture = 0;
    if (!Context || !Desc || !Device || !Texture || !OutTexture)
        return FALSE;
    CKWebGPUTextureImportData data{Device, Texture};
    CKTextureImportDesc importDesc{CKWEBGPU_TEXTURE_GUID, &data, sizeof(data)};
    return Context->ImportTexture(Desc, &importDesc, OutTexture);
}

#if defined(CKWEBGPU_RASTERIZER_STATIC)
void CKWebGPURasterizerGetInfo(CKRasterizerInfo *Info);
#endif

#endif // CKWEBGPURASTERIZER_H
