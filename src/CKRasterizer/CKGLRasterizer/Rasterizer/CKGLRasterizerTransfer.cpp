#include "CKGLRasterizerContext.h"
#include "CKFFImage.h"

CKBOOL CKGLRasterizerContext::CopyToTexture(CKDWORD handle,
                                            const VxRect *src,
                                            const VxRect *dst,
                                            CKRST_CUBEFACE face)
{
    Access access(*this);
    auto it = m_Textures.find(handle);
    if (!access || it == m_Textures.end() || !PrepareFrameTarget())
        return FALSE;
    auto &texture = it->second;
    if (m_BackBufferTexture && texture.Name == m_BackBuffer.Color) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    int layers = texture.Target == GL_TEXTURE_CUBE_MAP ? 6 : texture.Depth;
    if (unsigned(face) >= unsigned(layers) || texture.Format == GL_DEPTH_COMPONENT24)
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
    m_GL.Disable(GL_SCISSOR_TEST);
    m_Bound.ValidPipeline = false;
    CKGLSurface scratch;
    if (texture.Name == surface.Color) {
        if (!CreateSurface(scratch, surface.Width, surface.Height, 1))
            return FALSE;
        m_GL.BindFramebuffer(GL_READ_FRAMEBUFFER, surface.ReadFBO());
        m_GL.BlitFramebuffer(0, 0, surface.Width, surface.Height, 0, 0, surface.Width, surface.Height,
                             GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    GLuint copy;
    m_GL.GenFramebuffers(1, &copy);
    m_Bound.Framebuffer = 0;
    m_GL.BindFramebuffer(GL_FRAMEBUFFER, copy);
    Attach(GL_COLOR_ATTACHMENT0, texture, face);
    bool ok = m_GL.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        m_GL.BindFramebuffer(GL_READ_FRAMEBUFFER, scratch.FBO ? scratch.FBO : surface.ReadFBO());
        m_GL.BlitFramebuffer(from.left, from.top, from.right, from.bottom, to.left, to.top, to.right,
                             to.bottom, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        GenerateMips(texture);
        ok = Check("copy to texture");
    }
    m_GL.DeleteFramebuffers(1, &copy);
    DeleteSurface(scratch);
    return ok;
}

int CKGLRasterizerContext::CopyFromMemoryBuffer(const CKRECT *rect,
                                                VXBUFFER_TYPE buffer,
                                                const VxImageDescEx &image)
{
    Access access(*this);
    CKFFMemoryBufferCopy copy;
    if (!access || buffer != VXBUFFER_BACKBUFFER || !image.Image || !PrepareFrameTarget() ||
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
