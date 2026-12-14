#include "CKWebGPURasterizerContext.h"
#include "CKFFImage.h"

CKBOOL CKWebGPURasterizerContext::CopyToTexture(CKDWORD handle,
                                                const VxRect *src,
                                                const VxRect *dst,
                                                CKRST_CUBEFACE face)
{
    auto it = m_Textures.find(handle);
    if (!Ready() || it == m_Textures.end() || !PrepareFrameTarget())
        return FALSE;
    auto &texture = it->second;
    if (m_BackBufferTexture && texture.Name == m_BackBuffer.Color) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    int layers = texture.Cube ? 6 : texture.Depth;
    if (unsigned(face) >= unsigned(layers) || texture.Format == WGPUTextureFormat_Depth32Float)
        return FALSE;
    const auto logical = LogicalTargetRect();
    CKRECT from = src ? CKRECT{int(src->left), int(src->top), int(src->right), int(src->bottom)} : logical;
    CKRECT to = dst ? CKRECT{int(dst->left), int(dst->top), int(dst->right), int(dst->bottom)}
                    : CKFFMakeRect(texture.Width, texture.Height);
    if (!CKFFValidateRect(&from, logical.right, logical.bottom) ||
        !CKFFValidateRect(&to, texture.Width, texture.Height))
        return FALSE;
    auto &surface = !m_ActiveTarget && !m_FrameState.Open && m_FrameState.NativePresented
                        ? m_BackBuffer
                        : CurrentSurface();
    from = CKFFScaleRect(from, logical, CKFFMakeRect(surface.Width, surface.Height));
    Resolve(surface);
    if (!surface.Color || !(wgpuTextureGetUsage(texture.Name.get()) & WGPUTextureUsage_RenderAttachment))
        return FALSE;
    CKWebGPUSurface output;
    if (!CreateSurface(output, texture.Width, texture.Height, 1, &texture, face))
        return FALSE;
    CKWebGPURef<WGPUTexture> tmp;
    WGPUTexture source = surface.Color.get();
    unsigned layer = m_ActiveTarget ? unsigned(m_TargetState.Face) : 0;
    if (source == texture.Name.get() || surface.Slice != WGPU_DEPTH_SLICE_UNDEFINED) {
        tmp = CreateNativeTexture(surface.Width, surface.Height, 1, 1, 1, surface.Format,
                                  WGPUTextureUsage_CopyDst | WGPUTextureUsage_TextureBinding);
        WGPUTexelCopyTextureInfo a = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT,
                                 b = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        a.texture = source;
        a.origin.z = layer;
        b.texture = tmp.get();
        WGPUExtent3D extent = {unsigned(surface.Width), unsigned(surface.Height), 1};
        wgpuCommandEncoderCopyTextureToTexture(GetCommandEncoder(), &a, &b, &extent);
        source = tmp.get();
        layer = 0;
    }
    CKWebGPUScreenParams params{
        {},
        {float(from.left), float(from.top), float(from.right - from.left), float(from.bottom - from.top)}};
    if (!DrawScreenPass(output, CreateTextureView(source, 0, layer).get(), "blit", params, to))
        return FALSE;
    GenerateMips(texture);
    return TRUE;
}

int CKWebGPURasterizerContext::CopyFromMemoryBuffer(const CKRECT *rect,
                                                    VXBUFFER_TYPE buffer,
                                                    const VxImageDescEx &image)
{
    CKFFMemoryBufferCopy copy;
    if (!Ready() || buffer != VXBUFFER_BACKBUFFER || !image.Image || !PrepareFrameTarget() ||
        !copy.Prepare(rect, LogicalTargetRect(), image))
        return 0;
    CKTextureDesc desc;
    desc.Flags = CKRST_TEXTURE_VALID | CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
    desc.Format = copy.GetTextureFormat();
    desc.MipMapCount = 1;
    CKDWORD handle = 0;
    if (!CreateTexture(&desc, &handle))
        return 0;
    bool ok =
        LoadTexture(handle, copy.GetUploadImage(), 0, CKRST_CUBEFACE_XPOS, nullptr) && EnsureDrawPass();
    if (ok) {
        CKFFStateGuard guard(m_FFP);
        copy.PrepareDraw(m_FFP, handle);
        ok = m_FFP.PreparePrimitive(VX_TRIANGLEFAN, nullptr, 4, copy.GetDrawData()) && SubmitPreparedDraw();
        if (ok)
            CountDraw(VX_TRIANGLEFAN, 4);
    }
    DeleteObject(handle, CKRST_OBJ_TEXTURE);
    return ok ? copy.GetImageSize() : 0;
}
