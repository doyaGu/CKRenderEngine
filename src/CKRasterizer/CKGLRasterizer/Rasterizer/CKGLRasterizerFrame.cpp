#include "CKGLRasterizerContext.h"

#include <algorithm>

CKBOOL CKGLRasterizerContext::Clear(CKDWORD flags,
                                    CKDWORD color,
                                    float z,
                                    CKDWORD stencil,
                                    int count,
                                    CKRECT *rects)
{
    Access access(*this);
    if (!access || (count > 0 && !rects) || !EnsureDrawPass())
        return FALSE;
    auto &surface = CurrentSurface();
    const auto logical = LogicalTargetRect();
    const auto &vp = m_FFP.GetViewport();
    const CKRECT viewport = {int(vp.ViewX), int(vp.ViewY), int(vp.ViewX + vp.ViewWidth),
                             int(vp.ViewY + vp.ViewHeight)};
    const GLfloat rgba[] = {((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f,
                            (color & 255) / 255.f, m_ActiveTarget ? (color >> 24) / 255.f : 1.f};
    m_GL.Enable(GL_SCISSOR_TEST);
    m_GL.ColorMaski(0, 1, 1, 1, 1);
    m_GL.DepthMask(GL_TRUE);
    m_GL.StencilMaskSeparate(GL_FRONT_AND_BACK, ~0u);
    m_Bound.ValidPipeline = false;
    for (int i = 0; i < std::max(count, 1); ++i) {
        CKRECT rect = count > 0 ? rects[i] : viewport;
        rect.left = std::max(0, rect.left);
        rect.top = std::max(0, rect.top);
        rect.right = std::min(logical.right, rect.right);
        rect.bottom = std::min(logical.bottom, rect.bottom);
        if (rect.left >= rect.right || rect.top >= rect.bottom)
            continue;
        rect = CKFFScaleRect(rect, logical, CKFFMakeRect(surface.Width, surface.Height));
        m_GL.Scissor(rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top);
        if (flags & CKRST_CTXCLEAR_COLOR)
            m_GL.ClearBufferfv(GL_COLOR, 0, rgba);
        if (flags & CKRST_CTXCLEAR_DEPTH)
            m_GL.ClearBufferfv(GL_DEPTH, 0, &z);
        const GLint mask = GLint(stencil);
        if (flags & CKRST_CTXCLEAR_STENCIL)
            m_GL.ClearBufferiv(GL_STENCIL, 0, &mask);
        surface.Dirty = true;
        ++m_FrameClears;
    }
    return true;
}

CKBOOL CKGLRasterizerContext::BeginScene()
{
    if (m_FrameState.Phase != CKFF_FRAME_IDLE || !Enter())
        return FALSE;
    if (!EnsureDrawPass()) {
        Leave();
        return FALSE;
    }
    m_FFP.BeginDebugFrame();
    m_FrameState.Phase = CKFF_FRAME_SCENE;
    return TRUE;
}

CKBOOL CKGLRasterizerContext::EndScene()
{
    if (!Ready() || !m_FrameState.IsSceneActive())
        return FALSE;
    m_FrameState.Phase = CKFF_FRAME_IDLE;
    Leave();
    return TRUE;
}

bool CKGLRasterizerContext::Composite()
{
    if (!m_SceneTarget.FBO || m_FrameState.Composited)
        return true;
    Resolve(m_SceneTarget);
    m_Bound.Framebuffer = 0;
    m_GL.BindFramebuffer(GL_FRAMEBUFFER, m_BackBuffer.FBO);
    m_GL.Viewport(0, 0, m_BackBuffer.Width, m_BackBuffer.Height);
    m_GL.ColorMaski(0, 1, 1, 1, 0);
    BindProgram(m_Post.Name);
    m_GL.Uniform4f(m_PostParams, 1.f / m_SceneTarget.Width, 1.f / m_SceneTarget.Height,
                   m_FrameOptions.FXAA ? 1.f : 0.f, m_FrameOptions.Sharpness);
    ScreenPass(m_Post.Name, m_SceneTarget.Color);
    ++m_FramePasses;
    m_FrameState.Composited = TRUE;
    UpdateTargetExtents();
    return Check("composite");
}

CKBOOL CKGLRasterizerContext::BeginOverlayPhase()
{
    if (!Ready())
        return FALSE;
    if (m_ActiveTarget) {
        RecordDiagnostic(CKRST_DIAG_OVERLAY_ON_TARGET);
        return FALSE;
    }
    if (m_FrameState.Phase != CKFF_FRAME_IDLE || !Enter())
        return FALSE;
    if (!PrepareFrameTarget() || !Composite()) {
        Leave();
        return FALSE;
    }
    m_FrameState.Phase = CKFF_FRAME_OVERLAY;
    BindTarget();
    return TRUE;
}

void CKGLRasterizerContext::FinishFrame()
{
    auto *page = PageForDraw();
    if (!page)
        return;
    page->Fence = m_GL.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!page->Fence) {
        m_DeviceLost = true;
        SDL_SetError("OpenGL frame fence creation failed");
        return;
    }
    page->Submission = ++m_Submitted;
    m_GL.Flush();
    m_BufferUses.MarkSubmitted(m_Submitted);
    m_BufferUses.Retire(GetCompletedSubmitId());
    if (m_DeviceLost)
        return;
    m_Bound.ValidBlocks = 0;
    m_FrameState.FinishFrame();
    m_FFP.SetFrameNumber(++m_FrameNumber);
    m_Stats.DrawCalls = m_FrameDrawCalls;
    m_Stats.Primitives = m_FramePrimitives;
    m_Stats.Passes = m_FramePasses;
    m_Stats.Clears = m_FrameClears;
    m_Stats.TextureUploads = m_FrameTextureUploads;
    m_Stats.BufferUploads = m_FrameBufferUploads;
    m_FrameDrawCalls = m_FramePrimitives = m_FramePasses = m_FrameClears = 0;
    m_FrameTextureUploads = m_FrameBufferUploads = 0;
    DeliverReadbacks();
}

CKBOOL CKGLRasterizerContext::BackToFront(CKBOOL vsync)
{
    Access access(*this);
    if (!access || m_FrameState.IsSceneActive())
        return FALSE;
    if (m_FrameState.IsOverlayActive())
        Leave();
    bool ok = true;
    if (m_ActiveTarget) {
        Resolve(*m_ActiveTarget);
        GenerateMips(m_Textures.at(m_TargetState.Texture));
    } else if (m_FrameState.Open) {
        ok = Composite();
        if (ok && !m_BackBufferTexture) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(m_SdlWindow, &w, &h);
            m_GL.Disable(GL_SCISSOR_TEST);
            m_Bound.ValidPipeline = false;
            m_GL.BindFramebuffer(GL_READ_FRAMEBUFFER, m_BackBuffer.FBO);
            m_Bound.Framebuffer = 0;
            m_GL.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            m_GL.BlitFramebuffer(0, 0, m_BackBuffer.Width, m_BackBuffer.Height, 0, h, w, 0,
                                 GL_COLOR_BUFFER_BIT, GL_LINEAR);
            m_Bound.Framebuffer = 0;
            m_GL.BindFramebuffer(GL_FRAMEBUFFER, 0);
            if (m_SwapInterval != int(!!vsync) && SDL_GL_SetSwapInterval(!!vsync))
                m_SwapInterval = !!vsync;
            ok = SDL_GL_SwapWindow(m_SdlWindow);
        }
        m_FrameState.NativePresented = ok;
    }
    FinishFrame();
    if (!Ready())
        return FALSE;
    if (m_SupportsRobustness && m_GL.GetGraphicsResetStatus() != GL_NO_ERROR) {
        m_DeviceLost = true;
        return SDL_SetError("OpenGL device reset");
    }
    return ok && Check("present");
}
