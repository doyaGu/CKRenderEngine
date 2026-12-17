#include "CKWebGPURasterizerContext.h"
#include "XUtil.h"

CKBOOL CKWebGPURasterizerContext::Clear(CKDWORD flags, CKDWORD color, float z, CKDWORD stencil, int count,
                                        CKRECT *rects)
{
    if (!Ready() || (count > 0 && !rects) || !EnsureDrawPass())
        return FALSE;
    auto &surface = CurrentSurface();
    const auto logical = LogicalTargetRect();
    const auto &vp = m_FFP.GetViewport();
    const CKRECT viewport = {int(vp.ViewX), int(vp.ViewY), int(vp.ViewX + vp.ViewWidth),
                             int(vp.ViewY + vp.ViewHeight)};
    const float rgba[] = {((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f,
                          (color & 255) / 255.f, m_ActiveTarget ? (color >> 24) / 255.f : 1.f};
    for (int i = 0; i < XMax(count, 1); ++i) {
        CKRECT rect = count > 0 ? rects[i] : viewport;
        rect.left = XMax(0, rect.left);
        rect.top = XMax(0, rect.top);
        rect.right = XMin(logical.right, rect.right);
        rect.bottom = XMin(logical.bottom, rect.bottom);
        if (rect.left >= rect.right || rect.top >= rect.bottom)
            continue;
        rect = CKFFScaleRect(rect, logical, CKFFMakeRect(surface.Width, surface.Height));
        // A load operation covers the whole attachment. Keep this pass open
        // for scene draws, but retain the shader for rectangles and 3D slices.
        if (!rect.left && !rect.top && rect.right == surface.Width && rect.bottom == surface.Height &&
            surface.Slice == WGPU_DEPTH_SLICE_UNDEFINED) {
            const CKWebGPUClear clear{flags, {rgba[0], rgba[1], rgba[2], rgba[3]}, z, stencil};
            if (!BeginPass(surface, &clear))
                return FALSE;
        } else {
            CKWebGPUScreenParams params{};
            memcpy(params.Color, rgba, sizeof(rgba));
            params.Extra[0] = z;
            if (!DrawScreenPass(surface, nullptr, surface.DepthOnly ? "clearZ" : "clear", params, rect,
                                flags, stencil))
                return FALSE;
        }
        ++m_FrameClears;
    }
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::BeginScene()
{
    if (m_FrameState.Phase != CKFF_FRAME_IDLE)
        return FALSE;
    if (!EnsureDrawPass()) {
        EndPass();
        return FALSE;
    }
    m_FFP.BeginDebugFrame();
    m_FrameState.Phase = CKFF_FRAME_SCENE;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::EndScene()
{
    if (!Ready() || !m_FrameState.IsSceneActive())
        return FALSE;
    m_FrameState.Phase = CKFF_FRAME_IDLE;
    EndPass();
    return TRUE;
}

bool CKWebGPURasterizerContext::Composite()
{
    if (!m_SceneTarget.View || m_FrameState.Composited)
        return true;
    Resolve(m_SceneTarget);
    CKWebGPUScreenParams params{};
    params.Extra[0] = m_FrameOptions.FXAA ? 1.f : 0.f;
    params.Extra[1] = m_FrameOptions.Sharpness;
    if (!DrawScreenPass(m_BackBuffer,
                        (m_SceneTarget.Resolve ? m_SceneTarget.Resolve : m_SceneTarget.View).get(), "post",
                        params, CKFFMakeRect(m_BackBuffer.Width, m_BackBuffer.Height)))
        return false;
    m_FrameState.Composited = TRUE;
    UpdateTargetExtents();
    return true;
}

CKBOOL CKWebGPURasterizerContext::BeginOverlayPhase()
{
    if (!Ready())
        return FALSE;
    if (m_ActiveTarget) {
        RecordDiagnostic(CKRST_DIAG_OVERLAY_ON_TARGET);
        return FALSE;
    }
    if (m_FrameState.Phase != CKFF_FRAME_IDLE)
        return FALSE;
    if (!PrepareFrameTarget() || !Composite()) {
        EndPass();
        return FALSE;
    }
    m_FrameState.Phase = CKFF_FRAME_OVERLAY;
    BindTarget();
    return TRUE;
}

void CKWebGPURasterizerContext::FinishFrame()
{
    Submit();
    ProcessDeviceEvents();
    m_BufferUses.Retire(GetCompletedSubmitId());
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

CKBOOL CKWebGPURasterizerContext::BackToFront(CKBOOL vsync)
{
    if (!Ready() || m_FrameState.IsSceneActive())
        return FALSE;
    bool ok = true;
    if (m_ActiveTarget) {
        Resolve(*m_ActiveTarget);
        if (auto *texture = m_Textures.FindPtr(m_TargetState.Texture))
            GenerateMips(*texture);
    } else if (m_FrameState.Open) {
        ok = Composite();
        if (ok && !m_BackBufferTexture)
            ok = Present(vsync);
        m_FrameState.NativePresented = ok;
    }
    FinishFrame();
    return ok && Ready();
}
