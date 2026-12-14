#include "CKGLRasterizerContext.h"
#include "CKRenderDiagnosticsContext.h"

CKGLRasterizerContext::~CKGLRasterizerContext()
{
    // Bulk driver destruction may not be able to retry a failed bind.
    if (!BeginShutdown()) {
        CancelReadbacks();
        if (m_GLContext && !m_BorrowedContext && m_OwnerThread == SDL_GetCurrentThreadID())
            SDL_GL_DestroyContext(m_GLContext);
    }
}

CKBOOL CKGLRasterizerContext::Create(WIN_HANDLE Window,
                                     int PosX,
                                     int PosY,
                                     int Width,
                                     int Height,
                                     int Bpp,
                                     CKBOOL Fullscreen,
                                     int RefreshRate,
                                     int Zbpp,
                                     int StencilBpp)
{
    if (m_GLContext || !Window || Width <= 0 || Height <= 0 || !SDL_IsMainThread())
        return FALSE;
    m_SdlWindow = reinterpret_cast<SDL_Window *>(Window);
    if (!(SDL_GetWindowFlags(m_SdlWindow) & SDL_WINDOW_OPENGL))
        return SDL_SetError("CKGLRasterizer requires SDL_WINDOW_OPENGL");
    m_OwnerThread = SDL_GetCurrentThreadID();
    SDL_GLContext old = SDL_GL_GetCurrentContext();
    SDL_Window *oldWindow = SDL_GL_GetCurrentWindow();
    m_GLContext = static_cast<SDL_GLContext>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(m_SdlWindow), CKGL_CONTEXT_PROPERTY, nullptr));
    m_BorrowedContext = m_GLContext != nullptr;
    if (m_BorrowedContext) {
        if (!m_MakeCurrent(m_SdlWindow, m_GLContext)) {
            m_GLContext = nullptr;
            return FALSE;
        }
    } else {
        m_GLContext = SDL_GL_CreateContext(m_SdlWindow);
        if (!m_GLContext)
            return FALSE;
    }
    m_ShuttingDown = m_DeviceLost = false;
    SetContextDesc(Window, PosX, PosY, Width, Height, Bpp, Fullscreen, RefreshRate, Zbpp, StencilBpp);
    bool loaded = m_GL.Load();
    if (loaded) {
        if (m_BorrowedContext)
            m_HostState.Save(m_GL);
        CKGLState::Prepare(m_GL);
        loaded = InitDevice();
        if (!loaded)
            DestroyDevice();
        if (m_BorrowedContext)
            m_HostState.Restore(m_GL);
    }
    if (old != m_GLContext || oldWindow != m_SdlWindow)
        m_MakeCurrent(oldWindow, old);
    if (!loaded) {
        if (!m_BorrowedContext)
            SDL_GL_DestroyContext(m_GLContext);
        m_GLContext = nullptr;
        return FALSE;
    }
    m_Created = TRUE;
    m_FrameNumber = 0;
    m_FrameDrawCalls = m_FramePrimitives = m_FramePasses = m_FrameClears = 0;
    m_FrameTextureUploads = m_FrameBufferUploads = 0;
    m_Marker = "";
    m_Stats = {};
    CKViewportData viewport;
    viewport.ViewWidth = Width;
    viewport.ViewHeight = Height;
    viewport.ViewZMin = 0.0f;
    viewport.ViewZMax = 1.0f;
    m_FFP.SetViewport(viewport);

    VxMatrix identity;
    Vx3DMatrixIdentity(identity);
    SetTransformMatrix(VXMATRIX_WORLD, identity);
    SetTransformMatrix(VXMATRIX_VIEW, identity);
    SetTransformMatrix(VXMATRIX_PROJECTION, identity);
    for (int i = 0; i < CKRST_MAX_TEXTURE_STAGES; ++i)
        SetTransformMatrix(VXMATRIX_TEXTURE(i), identity);
    for (int i = 0; i < CKRST_MAX_LIGHTS; ++i)
        EnableLight((CKDWORD)i, FALSE);
    m_FFP.SetRenderOptions(m_Options.DisableTextureFiltering, m_Options.DisableMipmaps,
                           m_Options.ForceAnisotropicFiltering);
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKGLRasterizerContext::GetCaps(CKRasterizerCapsDesc *out) const
{
    if (!m_Created || !out || !CKFFGetContextCaps(m_Caps, m_Driver, out))
        return FALSE;
    out->MaxAnisotropy = m_MaxAnisotropy;
    out->Features |= CKRST_CAPS_TEXTURE_DXT | CKRST_CAPS_BORDER_COLOR | CKRST_CAPS_STENCIL_WRITE_MASK;
    if (m_Caps.MaxMSAASamples <= 1)
        out->Features &= ~CKRST_CAPS_MSAA;
    return TRUE;
}

CKERROR CKGLRasterizerContext::GetDeviceStatus() const
{
    return Ready() ? CK_OK : CKERR_INVALIDOPERATION;
}

CKBOOL CKGLRasterizerContext::IsIdle() const
{
    // Idle denotes a submitted frame. DumpToMemory synchronizes the read
    // itself, so in-flight GPU work must not make the size query fail.
    return !m_DeliveringReadbacks && !m_FrameState.Open && !m_FrameState.PassOpen;
}

CKBOOL CKGLRasterizerContext::BeginShutdown()
{
    if (!m_GLContext)
        return TRUE;
    // DestroyContext may be called from either a success or a cancellation
    // callback. Its caller must retry after the outer dispatch returns.
    if (m_OwnerThread != SDL_GetCurrentThreadID() || m_DeliveringReadbacks)
        return FALSE;
    m_ShuttingDown = TRUE;
    CancelReadbacks();
    if (!BindContext()) {
        m_DeviceLost = true;
        return FALSE;
    }
    DestroyDevice();
    while (m_AccessDepth)
        Leave();
    if (!m_BorrowedContext)
        SDL_GL_DestroyContext(m_GLContext);
    m_GLContext = nullptr;
    m_Created = FALSE;
    return TRUE;
}

CKBOOL CKGLRasterizerContext::SetRenderState(VXRENDERSTATETYPE State, CKDWORD Value)
{
    return CKFFSetRenderState(m_FFP, m_Stats, State, Value);
}

CKBOOL CKGLRasterizerContext::GetRenderState(VXRENDERSTATETYPE State, CKDWORD *Value)
{
    return CKFFGetRenderState(m_FFP, m_Stats, State, Value);
}

CKBOOL
CKGLRasterizerContext::SetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD Value)
{
    return CKFFSetTextureStageState(m_FFP, m_Stats, Stage, Tss, Value);
}

CKBOOL CKGLRasterizerContext::ResetTextureStages(int FirstStage, int StageCount)
{
    return CKFFResetTextureStages(m_FFP, m_Stats, FirstStage, StageCount);
}

CKBOOL
CKGLRasterizerContext::GetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD *Value)
{
    return CKFFGetTextureStageState(m_FFP, m_Stats, Stage, Tss, Value);
}

CKBOOL CKGLRasterizerContext::SetTexture(CKDWORD Texture, int Stage)
{
    return CKFFSetTextureBinding(m_FFP, m_Stats, Texture, m_PublicResources.FindTexture(Texture), Stage);
}

CKBOOL CKGLRasterizerContext::GetTexture(int Stage, CKDWORD *Texture)
{
    return CKFFGetTextureBinding(m_FFP, m_Stats, Stage, Texture);
}

CKBOOL CKGLRasterizerContext::GetTransformMatrix(VXMATRIX_TYPE Type, VxMatrix &Mat)
{
    return CKFFGetTransform(m_FFP, m_Stats, Type, Mat);
}

CKBOOL CKGLRasterizerContext::SetTransformMatrix(VXMATRIX_TYPE Type, const VxMatrix &Mat)
{
    return CKFFSetTransform(m_FFP, m_Stats, Type, Mat);
}

CKBOOL CKGLRasterizerContext::SetLight(CKDWORD Index, const CKLightData *Data)
{
    return CKFFSetLight(m_FFP, m_Stats, Index, Data);
}

CKBOOL CKGLRasterizerContext::EnableLight(CKDWORD Index, CKBOOL Enable)
{
    return CKFFEnableLight(m_FFP, m_Stats, Index, Enable);
}

CKBOOL CKGLRasterizerContext::ApplyMaterial(const CKMaterialRenderState &State)
{
    return CKFFApplyMaterial(m_FFP, State);
}

CKBOOL CKGLRasterizerContext::SetMaterial(const CKMaterialData *Data)
{
    return CKFFSetMaterial(m_FFP, Data);
}

CKBOOL CKGLRasterizerContext::SetViewport(const CKViewportData *Data)
{
    return CKFFSetViewport(m_FFP, m_Stats, Data);
}

CKBOOL CKGLRasterizerContext::SetUserClipPlane(CKDWORD Index, const VxPlane &Plane)
{
    return CKFFSetUserClipPlane(m_FFP, m_Stats, Index, Plane);
}

CKBOOL CKGLRasterizerContext::GetUserClipPlane(CKDWORD Index, VxPlane &Plane)
{
    return CKFFGetUserClipPlane(m_FFP, m_Stats, Index, Plane);
}

void CKGLRasterizerContext::InitDefaultRenderStatesValue()
{
    m_FFP.InitDefaultStates();
}
