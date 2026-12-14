#include "CKGLRasterizerContext.h"
#include "XUtil.h"

CKGLSurface &CKGLRasterizerContext::CurrentSurface()
{
    if (m_ActiveTarget)
        return *m_ActiveTarget;
    return m_SceneTarget.FBO && !m_FrameState.Composited ? m_SceneTarget : m_BackBuffer;
}

CKRECT CKGLRasterizerContext::LogicalTargetRect() const
{
    return m_ActiveTarget ? CKFFMakeRect(m_ActiveTarget->Width, m_ActiveTarget->Height)
                          : CKFFMakeRect(m_Width, m_Height);
}

void CKGLRasterizerContext::UpdateTargetExtents()
{
    auto &surface = CurrentSurface();
    const CKRECT logical = LogicalTargetRect();
    const CKTextureDesc *desc = m_PublicResources.FindTexture(m_TargetState.Texture);
    m_FFP.SetTargetExtents(logical.right, logical.bottom, surface.Width, surface.Height);
    // Every draw goes to texture storage. CK row zero maps to GL row zero.
    // The window blit is the only place where rows change order.
    m_FFP.SetRenderTargetActive(TRUE);
    m_FFP.SetMultisampledTarget(surface.Samples > 1);
    m_FFP.SetDepthBiasFormat(CKRST_DEPTHFMT_D24S8);
    m_FFP.SetAlphaTestPrecision(CKFFTargetAlphaTestPrecision(desc, m_Bpp));
    m_FFP.SetColorTargetFormat(CKFFTargetColorFormat(desc, m_Bpp));
    m_Bound.ValidPipeline = false;
}

bool CKGLRasterizerContext::ConfigureWindowTargets(int width, int height, CKDWORD backBuffer)
{
    if (width <= 0 || height <= 0 || width > m_MaxTargetSize || height > m_MaxTargetSize ||
        !SupportsSamples(m_Options.MSAASamples))
        return false;
    const int w = CKFFScaledDimension(width, m_Options.RenderScale, m_MaxTargetSize);
    const int h = CKFFScaledDimension(height, m_Options.RenderScale, m_MaxTargetSize);
    const int samples = XMax(1, int(m_Options.MSAASamples));
    const bool separate =
        samples > 1 || m_Options.FXAA || m_Options.Sharpness > 0 || w != width || h != height;
    const auto *external = backBuffer ? m_Textures.FindPtr(backBuffer) : nullptr;
    const bool replaceNative = m_BackBuffer.Width != width || m_BackBuffer.Height != height ||
                               (external ? m_BackBuffer.Color != external->Name : !m_BackBuffer.Owned);
    const bool replaceScene = separate && (m_SceneTarget.Width != w || m_SceneTarget.Height != h ||
                                           m_SceneTarget.Samples != samples);

    // Allocate both candidates before replacing a working presentation path.
    CKGLSurface nextScene, nextNative;
    if (replaceScene && !CreateSurface(nextScene, w, h, samples))
        return false;
    if (replaceNative && !CreateSurface(nextNative, width, height, 1, external, 0, true)) {
        if (replaceScene)
            DeleteSurface(nextScene);
        return false;
    }
    if (replaceScene || (!separate && m_SceneTarget.FBO)) {
        DeleteSurface(m_SceneTarget);
        m_SceneTarget = nextScene;
    }
    if (replaceNative) {
        DeleteSurface(m_BackBuffer);
        m_BackBuffer = nextNative;
        m_FrameState.NativePresented = FALSE;
    }
    m_BackBufferTexture = backBuffer;
    m_FrameOptions = m_Options;
    m_FrameState.TargetDecided = TRUE;
    return true;
}

bool CKGLRasterizerContext::PrepareFrameTarget()
{
    if (m_ActiveTarget || m_FrameState.TargetDecided)
        return true;
    if (!ConfigureWindowTargets(m_Width, m_Height, m_BackBufferTexture))
        return false;
    UpdateTargetExtents();
    return true;
}

void CKGLRasterizerContext::BindTarget()
{
    auto &surface = CurrentSurface();
    if (m_Bound.Framebuffer != surface.FBO) {
        m_GL.BindFramebuffer(GL_FRAMEBUFFER, surface.FBO);
        m_GL.Viewport(0, 0, surface.Width, surface.Height);
        m_Bound.Framebuffer = surface.FBO;
    }
    m_FrameState.Open = TRUE;
    if (!m_FrameState.PassOpen)
        ++m_FramePasses;
    m_FrameState.PassOpen = TRUE;
}

void CKGLRasterizerContext::Scissor(CKRECT r)
{
    m_GL.Scissor(r.left, CurrentSurface().Height - r.bottom, r.right - r.left, r.bottom - r.top);
}

bool CKGLRasterizerContext::EnsureDrawPass()
{
    if (!PrepareFrameTarget())
        return false;
    BindTarget();
    return true;
}

CKBOOL CKGLRasterizerContext::Resize(int x, int y, int width, int height, CKDWORD flags)
{
    Access access(*this);
    if (!access || m_FrameState.Open || m_FrameState.Phase != CKFF_FRAME_IDLE ||
        !ResolveResize(x, y, width, height, flags))
        return FALSE;
    const bool reset = width != int(m_Width) || height != int(m_Height) ||
                       (m_BackBufferTexture && !(flags & VX_RESIZE_NOSIZE));
    if (reset && !ConfigureWindowTargets(width, height, 0))
        return FALSE;
    m_PosX = x;
    m_PosY = y;
    if (!reset)
        return TRUE;
    m_Width = width;
    m_Height = height;
    m_FrameState.NativePresented = FALSE;
    CKViewportData viewport = m_FFP.GetViewport();
    viewport.ViewX = viewport.ViewY = 0;
    viewport.ViewWidth = width;
    viewport.ViewHeight = height;
    m_FFP.SetViewport(viewport);
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKGLRasterizerContext::SetOptions(const CKRasterizerOptions *options)
{
    if (m_GLContext && !Ready())
        return FALSE;
    if (!options || !(m_Created ? SupportsSamples(options->MSAASamples)
                                : CKFFSupportedMSAASamples(options->MSAASamples, 16)))
        return FALSE;
    SetContextOptions(*options);
    if (m_Created) {
        if (!m_FrameState.Open)
            m_FrameState.TargetDecided = FALSE;
        m_FFP.SetRenderOptions(m_Options.DisableTextureFiltering, m_Options.DisableMipmaps,
                               m_Options.ForceAnisotropicFiltering);
    }
    return TRUE;
}

CKBOOL CKGLRasterizerContext::SetBackBufferTexture(CKDWORD handle)
{
    Access access(*this);
    if (!access)
        return FALSE;
    if (m_FrameState.Open || m_FrameState.Phase != CKFF_FRAME_IDLE) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    if (m_BackBufferTexture == handle)
        return TRUE;
    if (handle) {
        const auto *desc = m_PublicResources.FindTexture(handle);
        const auto *texture = m_Textures.FindPtr(handle);
        if (!desc || !texture || !(desc->Flags & CKRST_TEXTURE_RENDERTARGET) ||
            (desc->Flags &
             (CKRST_TEXTURE_DEPTHSTENCIL | CKRST_TEXTURE_CUBEMAP | CKRST_TEXTURE_VOLUMEMAP)) ||
            desc->Depth > 1 || desc->MipMapCount != 1 || CKRSTTextureMSAASamples(desc->Flags) > 1 ||
            desc->Format.Width != int(m_Width) || desc->Format.Height != int(m_Height) ||
            (m_ActiveTarget && m_ActiveTarget->Color == texture->Name)) {
            RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
            return FALSE;
        }
    }
    if (!ConfigureWindowTargets(m_Width, m_Height, handle)) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKGLRasterizerContext::SetTargetTexture(CKDWORD handle, int width, int height, CKRST_CUBEFACE face)
{
    Access access(*this);
    if (!access)
        return FALSE;
    const auto invalid = [&]() -> CKBOOL {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    };
    if (m_FrameState.Phase != CKFF_FRAME_IDLE)
        return invalid();
    CKFFRenderTargetState next;
    CKGLSurface *surface = nullptr;
    if (handle) {
        const auto *desc = m_PublicResources.FindTexture(handle);
        const auto *texture = m_Textures.FindPtr(handle);
        if (!desc || !texture || (m_BackBufferTexture && texture->Name == m_BackBuffer.Color))
            return invalid();
        bool volume = desc->Flags & CKRST_TEXTURE_VOLUMEMAP;
        if ((volume && unsigned(face) >= desc->Depth) ||
            !next.Set(handle, *desc, width, height, volume ? CKRST_CUBEFACE_XPOS : face)) {
            return invalid();
        }
        next.Face = face;
        surface = &m_RenderTargets[handle][int(face)];
        if (!surface->FBO && !CreateSurface(*surface, next.Width, next.Height,
                                            CKRSTTextureMSAASamples(desc->Flags), texture, face))
            return invalid();
    } else if (!m_FrameState.TargetDecided &&
               !ConfigureWindowTargets(m_Width, m_Height, m_BackBufferTexture)) {
        return invalid();
    }
    if (m_ActiveTarget) {
        Resolve(*m_ActiveTarget);
        if (auto *previous = m_Textures.FindPtr(m_TargetState.Texture))
            GenerateMips(*previous);
    }
    m_ActiveTarget = surface;
    m_TargetState = next;
    m_FrameState.PassOpen = FALSE;
    UpdateTargetExtents();
    return TRUE;
}
