#include "CKWebGPURasterizerContext.h"

CKWebGPURasterizerContext::~CKWebGPURasterizerContext()
{
    BeginShutdown();
}

CKBOOL CKWebGPURasterizerContext::Create(WIN_HANDLE Window,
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
    if (m_Device || !Window || Width <= 0 || Height <= 0 || !SDL_IsMainThread())
        return FALSE;
    m_SdlWindow = reinterpret_cast<SDL_Window *>(Window);
    m_OwnerThread = SDL_GetCurrentThreadID();
    m_ShuttingDown = FALSE;
    m_DeviceEvents = std::make_shared<CKWebGPUDeviceEvents>();
    SetContextDesc(Window, PosX, PosY, Width, Height, Bpp, Fullscreen, RefreshRate, Zbpp, StencilBpp);
    m_Caps.ShaderFormat = CKRST_SHADER_FORMAT_WGSL;
    m_Caps.ShaderProfile = CKRST_SHADER_PROFILE_WGSL;
    m_Caps.HomogeneousDepth = m_Caps.OriginBottomLeft = FALSE;
    m_Caps.RequiresIntermediateTarget = TRUE;
    m_Caps.MaxTextureBindings = CKFF_TEXTURE_SLOT_COUNT;
    m_Caps.MaxMSAASamples = 4;
    m_Caps.MaxPasses = CKRST_MAX_PASSES;
    m_Caps.Features = CKRST_DEVCAPS_VERTEX_SHADER | CKRST_DEVCAPS_PIXEL_SHADER | CKRST_DEVCAPS_PASSES |
                      CKRST_DEVCAPS_FRAMEBUFFER | CKRST_DEVCAPS_TRANSIENT_BUFFERS | CKRST_DEVCAPS_SCISSOR |
                      CKRST_DEVCAPS_TEXTURE_READBACK | CKRST_DEVCAPS_BUFFER_UPDATE |
                      CKRST_DEVCAPS_TEXTURE_UPDATE | CKRST_DEVCAPS_DEPTH_TEXTURE |
                      CKRST_DEVCAPS_BLEND_EQUATION | CKRST_DEVCAPS_BLIT | CKRST_DEVCAPS_INDEX32 |
                      CKRST_DEVCAPS_TEXTURE_CUBE | CKRST_DEVCAPS_TEXTURE_3D |
                      CKRST_DEVCAPS_STENCIL_WRITE_MASK;

    if (!InitDevice() ||
        !m_FFP.Init(m_Caps.Features, m_Caps.MaxTextureBindings,
                    CKRST_SHADER_TARGET_MANUAL_VOLUME_ANISO | CKRST_SHADER_TARGET_MANUAL_BORDER |
                        CKRST_SHADER_TARGET_MANUAL_COMPARE_BIAS |
                        CKRST_SHADER_TARGET_MANUAL_COMPARE_BORDER) ||
        !PrepareFrameTarget()) {
        BeginShutdown();
        return FALSE;
    }
    static_cast<CKWebGPURasterizerDriver *>(m_Driver)->Publish(m_Caps, m_MaxAnisotropy);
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

CKBOOL CKWebGPURasterizerContext::GetCaps(CKRasterizerCapsDesc *out) const
{
    if (!m_Created || !out || !CKFFGetContextCaps(m_Caps, m_Driver, out))
        return FALSE;
    out->MaxAnisotropy = m_MaxAnisotropy;
    out->Features |= CKRST_CAPS_TEXTURE_DXT | CKRST_CAPS_BORDER_COLOR | CKRST_CAPS_STENCIL_WRITE_MASK;
    if (m_Caps.MaxMSAASamples <= 1)
        out->Features &= ~CKRST_CAPS_MSAA;
    return TRUE;
}

CKERROR CKWebGPURasterizerContext::GetDeviceStatus() const
{
    return Ready() ? CK_OK : CKERR_INVALIDOPERATION;
}

CKBOOL CKWebGPURasterizerContext::IsIdle() const
{
    // Idle denotes a submitted frame. DumpToMemory synchronizes the read
    // itself, so in-flight GPU work must not make the size query fail.
    return !m_DeliveringReadbacks && !m_FrameState.Open && !m_FrameState.PassOpen;
}

CKBOOL CKWebGPURasterizerContext::BeginShutdown()
{
    if (m_OwnerThread && (m_OwnerThread != SDL_GetCurrentThreadID() || m_DeliveringReadbacks))
        return FALSE;
    if (m_ShuttingDown)
        return TRUE;
    m_ShuttingDown = TRUE;
    CancelReadbacks();
    EndPass();
    m_CommandEncoder.reset();
    m_Programs.clear();
    m_ScreenPipelines.clear();
    m_Samplers.clear();
    m_ScreenShader.reset();
    m_ConstantLayout.reset();
    m_Textures.clear();
    m_RenderTargets.clear();
    m_Buffers.clear();
    m_BackBuffer = {};
    m_SceneTarget = {};
    for (auto &page : m_UploadPages)
        page = {};
    m_FFP.Shutdown();
    m_PublicResources.Clear();
    m_BufferUses.Clear();
    m_FrameState.Reset();
    m_TargetState.Reset();
    m_ActiveTarget = nullptr;
    m_BackBufferTexture = 0;
    m_Submitted = 0;
    m_SurfaceConfig = WGPU_SURFACE_CONFIGURATION_INIT;
    m_Queue.reset();
    m_Device.reset();
    m_Adapter.reset();
    m_Surface.reset();
    m_Instance.reset();
#ifdef __APPLE__
    if (m_MetalView)
        SDL_Metal_DestroyView(m_MetalView);
    m_MetalView = nullptr;
#endif
    m_Created = FALSE;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::SetRenderState(VXRENDERSTATETYPE State, CKDWORD Value)
{
    return CKFFSetRenderState(m_FFP, m_Stats, State, Value);
}

CKBOOL CKWebGPURasterizerContext::GetRenderState(VXRENDERSTATETYPE State, CKDWORD *Value)
{
    return CKFFGetRenderState(m_FFP, m_Stats, State, Value);
}

CKBOOL
CKWebGPURasterizerContext::SetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD Value)
{
    return CKFFSetTextureStageState(m_FFP, m_Stats, Stage, Tss, Value);
}

CKBOOL CKWebGPURasterizerContext::ResetTextureStages(int FirstStage, int StageCount)
{
    return CKFFResetTextureStages(m_FFP, m_Stats, FirstStage, StageCount);
}

CKBOOL
CKWebGPURasterizerContext::GetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD *Value)
{
    return CKFFGetTextureStageState(m_FFP, m_Stats, Stage, Tss, Value);
}

CKBOOL CKWebGPURasterizerContext::SetTexture(CKDWORD Texture, int Stage)
{
    return CKFFSetTextureBinding(m_FFP, m_Stats, Texture, m_PublicResources.FindTexture(Texture), Stage);
}

CKBOOL CKWebGPURasterizerContext::GetTexture(int Stage, CKDWORD *Texture)
{
    return CKFFGetTextureBinding(m_FFP, m_Stats, Stage, Texture);
}

CKBOOL CKWebGPURasterizerContext::GetTransformMatrix(VXMATRIX_TYPE Type, VxMatrix &Mat)
{
    return CKFFGetTransform(m_FFP, m_Stats, Type, Mat);
}

CKBOOL CKWebGPURasterizerContext::SetTransformMatrix(VXMATRIX_TYPE Type, const VxMatrix &Mat)
{
    return CKFFSetTransform(m_FFP, m_Stats, Type, Mat);
}

CKBOOL CKWebGPURasterizerContext::SetLight(CKDWORD Index, const CKLightData *Data)
{
    return CKFFSetLight(m_FFP, m_Stats, Index, Data);
}

CKBOOL CKWebGPURasterizerContext::EnableLight(CKDWORD Index, CKBOOL Enable)
{
    return CKFFEnableLight(m_FFP, m_Stats, Index, Enable);
}

CKBOOL CKWebGPURasterizerContext::ApplyMaterial(const CKMaterialRenderState &State)
{
    return CKFFApplyMaterial(m_FFP, State);
}

CKBOOL CKWebGPURasterizerContext::SetMaterial(const CKMaterialData *Data)
{
    return CKFFSetMaterial(m_FFP, Data);
}

CKBOOL CKWebGPURasterizerContext::SetViewport(const CKViewportData *Data)
{
    return CKFFSetViewport(m_FFP, m_Stats, Data);
}

CKBOOL CKWebGPURasterizerContext::SetUserClipPlane(CKDWORD Index, const VxPlane &Plane)
{
    return CKFFSetUserClipPlane(m_FFP, m_Stats, Index, Plane);
}

CKBOOL CKWebGPURasterizerContext::GetUserClipPlane(CKDWORD Index, VxPlane &Plane)
{
    return CKFFGetUserClipPlane(m_FFP, m_Stats, Index, Plane);
}

void CKWebGPURasterizerContext::InitDefaultRenderStatesValue()
{
    m_FFP.InitDefaultStates();
}
