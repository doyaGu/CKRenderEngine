#include "CKGLRasterizerContext.h"
#include "CKGLShaders.h"
#include "CKRenderDiagnosticsContext.h"
#include "CKRenderSettings.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

CKGLRasterizerContext::~CKGLRasterizerContext()
{
    // Bulk driver destruction may not be able to retry a failed bind.
    if (!BeginShutdown()) {
        CancelReadbacks();
        if (context && !borrowed && thread == SDL_GetCurrentThreadID())
            SDL_GL_DestroyContext(context);
    }
}

bool CKGLRasterizerContext::Ready() const
{
    return context && SDL_GetCurrentThreadID() == thread && !lost && !m_ShuttingDown;
}

bool CKGLRasterizerContext::Enter()
{
    return Ready() && BindContext();
}

bool CKGLRasterizerContext::BindContext()
{
    if (accessDepth == 0) {
        previousContext = SDL_GL_GetCurrentContext();
        previousWindow = SDL_GL_GetCurrentWindow();
        if ((previousContext != context || previousWindow != window) &&
            !makeCurrent(window, context)) return false;
        if (borrowed) {
            host.Save(gl);
            CKGLState::Prepare(gl);
            bound = {};
        }
    } else if (SDL_GL_GetCurrentContext() != context && !makeCurrent(window, context)) {
        return false;
    }
    ++accessDepth;
    return true;
}

void CKGLRasterizerContext::Leave()
{
    if (--accessDepth) return;
    if (SDL_GL_GetCurrentContext() != context &&
        !makeCurrent(window, context)) {
        lost = true;
        return;
    }
    if (borrowed) host.Restore(gl);
    if (previousContext != context || previousWindow != window)
        makeCurrent(previousWindow, previousContext);
}

bool CKGLRasterizerContext::Check(const char *operation)
{
    GLenum error = gl.GetError();
    if (error == GL_NO_ERROR) return true;
    if (error == GL_CONTEXT_LOST) lost = true;
    SDL_LogError(SDL_LOG_CATEGORY_RENDER, "OpenGL %s failed (0x%x)", operation, error);
    return SDL_SetError("OpenGL %s failed (0x%x)", operation, error);
}

bool CKGLRasterizerContext::InitDevice()
{
    GLint major, minor, profile;
    gl.GetIntegerv(GL_MAJOR_VERSION, &major);
    gl.GetIntegerv(GL_MINOR_VERSION, &minor);
    gl.GetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
    const auto string = [&](GLenum name) {
        auto *value = gl.GetString(name);
        return value ? reinterpret_cast<const char *>(value) : "";
    };
    int glslMajor = 0, glslMinor = 0;
    std::sscanf(string(GL_SHADING_LANGUAGE_VERSION), "%d.%d", &glslMajor, &glslMinor);
    if (major * 10 + minor < 33 || !(profile & GL_CONTEXT_CORE_PROFILE_BIT) ||
        glslMajor * 100 + glslMinor < 330)
        return SDL_SetError("OpenGL 3.3 Core and GLSL 330 required, got %s", string(GL_VERSION));
    fingerprint = std::string(string(GL_VENDOR)) + "|" + string(GL_RENDERER) + "|" +
                  string(GL_VERSION) + "|" + string(GL_SHADING_LANGUAGE_VERSION);
    SDL_Log("OpenGL: %s", fingerprint.c_str());
    appleSoftwareRenderer = strcmp(string(GL_RENDERER), "Apple Software Renderer") == 0;
    for (auto [limit, minimum] : {std::pair<GLenum, GLint>{GL_MAX_TEXTURE_IMAGE_UNITS, 16},
            {GL_MAX_VERTEX_ATTRIBS, 16}, {GL_MAX_VERTEX_UNIFORM_BLOCKS, 9},
            {GL_MAX_UNIFORM_BUFFER_BINDINGS, CKRST_BLOCK_COUNT}, {GL_MAX_UNIFORM_BLOCK_SIZE, 896},
            {GL_MAX_CLIP_DISTANCES, 6}, {GL_MAX_COLOR_ATTACHMENTS, 1}}) {
        GLint actual = 0;
        gl.GetIntegerv(limit, &actual);
        if (actual < minimum) return SDL_SetError("OpenGL limit 0x%x is %d, need %d", limit, actual, minimum);
    }
    GLint maxTexture, samples;
    gl.GetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
    gl.GetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &maxCube);
    gl.GetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &maxVolume);
    gl.GetIntegerv(GL_MAX_SAMPLES, &samples);
    GLint viewportLimits[2] = {};
    gl.GetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &maxTarget);
    gl.GetIntegerv(GL_MAX_VIEWPORT_DIMS, viewportLimits);
    maxTarget = std::min({maxTexture, maxTarget, viewportLimits[0], viewportLimits[1]});
    if (maxTarget <= 0) return SDL_SetError("No usable OpenGL framebuffer size");
    gl.GetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &alignment);
    anisotropy = 1;
    if (SDL_GL_ExtensionSupported("GL_EXT_texture_filter_anisotropic") ||
        SDL_GL_ExtensionSupported("GL_ARB_texture_filter_anisotropic"))
        gl.GetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &anisotropy);
    s3tc = SDL_GL_ExtensionSupported("GL_EXT_texture_compression_s3tc");
    labels = gl.ObjectLabel && gl.PushDebugGroup && gl.PopDebugGroup &&
             (major * 10 + minor >= 43 || SDL_GL_ExtensionSupported("GL_KHR_debug"));
    robust = gl.GetGraphicsResetStatus && (major * 10 + minor >= 45 || SDL_GL_ExtensionSupported("GL_KHR_robustness"));
    CKRenderDiagnosticScope scope(GetDiagnosticContext());
    const CKRenderSettingsView settings(CKRenderSettingsSection::OpenGL);
    debug = settings.GetBool("Debug", CKRenderSettingsParseBool(SDL_getenv("CKRE_GL_DEBUG"), false));
    GLint formats = 0;
    if (gl.ProgramBinary && gl.GetProgramBinary && gl.ProgramParameteri &&
        (major * 10 + minor >= 41 || SDL_GL_ExtensionSupported("GL_ARB_get_program_binary")))
        gl.GetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    binaries = formats > 0 && settings.GetBool("ProgramCache",
        CKRenderSettingsParseBool(SDL_getenv("CKRE_GL_PROGRAM_CACHE"), true));
    binaryFormats.clear();
    if (binaries) {
        binaryFormats.resize(formats);
        gl.GetIntegerv(GL_PROGRAM_BINARY_FORMATS, binaryFormats.data());
        const auto path = CKRenderUserFile(&CKGLShaders::Screen, "CKGLCache");
        cacheDirectory = path.IsEmpty() ? "" : path.CStr();
        binaries = !cacheDirectory.empty() && SDL_CreateDirectory(cacheDirectory.c_str());
    }
    caps.ShaderFormat = CKRST_SHADER_FORMAT_GLSL;
    caps.ShaderProfile = CKRST_SHADER_PROFILE_GLSL;
    caps.HomogeneousDepth = caps.OriginBottomLeft = caps.RequiresIntermediateTarget = TRUE;
    caps.MaxTextureSize = maxTexture;
    caps.MaxTextureBindings = CKFF_TEXTURE_SLOT_COUNT;
    if (!ProbeSamples(samples)) return false;
    if (debug)
        SDL_Log("OpenGL limits: 2D=%d cube=%d volume=%d target=%d MSAA=%u mask=0x%x anisotropy=%d DXT=%s labels=%d programCache=%d",
                maxTexture, maxCube, maxVolume, maxTarget, unsigned(caps.MaxMSAASamples), unsigned(sampleMask),
                anisotropy, s3tc ? "S3TC" : "CPU", labels, binaries);
    if (!SupportsSamples(m_Options.MSAASamples))
        return SDL_SetError("Unsupported OpenGL sample count %u", unsigned(m_Options.MSAASamples));
    caps.MaxPasses = CKRST_MAX_PASSES;
    caps.Features = CKRST_DEVCAPS_VERTEX_SHADER | CKRST_DEVCAPS_PIXEL_SHADER | CKRST_DEVCAPS_PASSES |
        CKRST_DEVCAPS_FRAMEBUFFER | CKRST_DEVCAPS_TRANSIENT_BUFFERS | CKRST_DEVCAPS_SCISSOR |
        CKRST_DEVCAPS_TEXTURE_READBACK | CKRST_DEVCAPS_BUFFER_UPDATE | CKRST_DEVCAPS_TEXTURE_UPDATE |
        CKRST_DEVCAPS_DEPTH_TEXTURE | CKRST_DEVCAPS_BLEND_EQUATION | CKRST_DEVCAPS_BLIT |
        CKRST_DEVCAPS_INDEX32 | CKRST_DEVCAPS_TEXTURE_CUBE | CKRST_DEVCAPS_TEXTURE_3D |
        CKRST_DEVCAPS_VERTEX_ATTRIB_HALF | CKRST_DEVCAPS_STENCIL_WRITE_MASK;

    if (!m_FFP.Init(caps.Features, caps.MaxTextureBindings,
                    CKRST_SHADER_TARGET_NDC_MINUS_ONE_TO_ONE | CKRST_SHADER_TARGET_ORIGIN_BOTTOM_LEFT))
        return false;
    // Complete every unused sampler in a general program. Binding zero
    // leaves the result driver dependent on several desktop implementations.
    constexpr GLenum kinds[] = {GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D};
    const CKDWORD black = 0;
    for (int i = 0; i < 3; ++i) {
        auto &t = padding[i];
        t.target = kinds[i];
        gl.GenTextures(1, &t.name);
        gl.BindTexture(t.target, t.name);
        if (t.target == GL_TEXTURE_3D)
            gl.TexImage3D(t.target, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
        else for (int face = 0; face < (i == 1 ? 6 : 1); ++face)
            gl.TexImage2D(i == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : t.target,
                          0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
    }
    neutralSampler = Sampler(CKFFTextureSlot{}.Sampler);
    gl.GenVertexArrays(1, &emptyVAO);
    gl.GenBuffers(1, &defaults);
    gl.BindBuffer(GL_ARRAY_BUFFER, defaults);
    unsigned values[16][4] = {};
    const auto desc = CKFFBuildProgramInterface(1, 2);
    for (const auto &input : desc.VertexInputs)
        std::memcpy(values[input.Location], input.DefaultValue, 16);
    gl.BufferData(GL_ARRAY_BUFFER, sizeof(values), values, GL_STATIC_DRAW);
    const std::string version = "#version 330 core\n";
    if (!Link(post, version + CKGLShaders::Screen, version + CKGLShaders::Post)) return false;
    postParams = gl.GetUniformLocation(post.name, "u_postParams");
    CKFFTextureBindingSet basic;
    CKFFInitTextureBindingSet(&basic);
    if (!SelectProgram(false, false, basic) || !SelectProgram(true, false, basic)) return false;
    if (!PrepareFrameTarget() || !Check("initialize framebuffer")) return false;
    static_cast<CKGLRasterizerDriver *>(m_Driver)->Publish(caps, anisotropy);
    return true;
}

CKBOOL CKGLRasterizerContext::Create(WIN_HANDLE Window, int PosX, int PosY, int Width, int Height,
                                     int Bpp, CKBOOL Fullscreen, int RefreshRate, int Zbpp, int StencilBpp)
{
    if (context || !Window || Width <= 0 || Height <= 0 || !SDL_IsMainThread()) return FALSE;
    window = reinterpret_cast<SDL_Window *>(Window);
    if (!(SDL_GetWindowFlags(window) & SDL_WINDOW_OPENGL))
        return SDL_SetError("CKGLRasterizer requires SDL_WINDOW_OPENGL");
    thread = SDL_GetCurrentThreadID();
    SDL_GLContext old = SDL_GL_GetCurrentContext();
    SDL_Window *oldWindow = SDL_GL_GetCurrentWindow();
    context = static_cast<SDL_GLContext>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), CKGL_CONTEXT_PROPERTY, nullptr));
    borrowed = context != nullptr;
    if (borrowed) {
        if (!makeCurrent(window, context)) {
            context = nullptr;
            return FALSE;
        }
    } else {
        context = SDL_GL_CreateContext(window);
        if (!context) return FALSE;
    }
    m_ShuttingDown = lost = false;
    SetContextDesc(Window, PosX, PosY, Width, Height, Bpp, Fullscreen, RefreshRate, Zbpp, StencilBpp);
    bool loaded = gl.Load();
    if (loaded) {
        if (borrowed) host.Save(gl);
        CKGLState::Prepare(gl);
        loaded = InitDevice();
        if (!loaded) DestroyDevice();
        if (borrowed) host.Restore(gl);
    }
    if (old != context || oldWindow != window) makeCurrent(oldWindow, old);
    if (!loaded) {
        if (!borrowed) SDL_GL_DestroyContext(context);
        context = nullptr;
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
    if (!m_Created || !out || !CKFFGetContextCaps(caps, m_Driver, out)) return FALSE;
    out->MaxAnisotropy = anisotropy;
    out->Features |= CKRST_CAPS_TEXTURE_DXT | CKRST_CAPS_BORDER_COLOR | CKRST_CAPS_STENCIL_WRITE_MASK;
    if (caps.MaxMSAASamples <= 1) out->Features &= ~CKRST_CAPS_MSAA;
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
    return !deliveringReadbacks && !m_FrameState.Open && !m_FrameState.PassOpen;
}

void CKGLRasterizerContext::DestroyDevice()
{
    for (const auto &item : readbacks) {
        gl.DeleteSync(item.fence);
        gl.DeleteBuffers(1, &item.buffer);
    }
    readbacks.clear();
    for (auto &[id, surface] : targets) DeleteSurface(surface);
    targets.clear();
    DeleteSurface(native);
    DeleteSurface(scene);
    for (auto &[id, texture] : textures)
        if (!texture.borrowed) gl.DeleteTextures(1, &texture.name);
    textures.clear();
    for (auto &t : padding) {
        gl.DeleteTextures(1, &t.name);
        t = {};
    }
    neutralSampler = 0;
    for (auto &[id, buffer] : buffers) gl.DeleteBuffers(1, &buffer);
    buffers.clear();
    for (auto &[id, vao] : vaos) gl.DeleteVertexArrays(1, &vao.name);
    vaos.clear();
    for (auto &entry : samplers) gl.DeleteSamplers(1, &entry.second);
    samplers.clear();
    for (auto &[key, program] : programs) gl.DeleteProgram(program.name);
    programs.clear();
    DeleteSurface(scratch);
    if (dither.name) gl.DeleteProgram(dither.name);
    dither = {};
    if (post.name) gl.DeleteProgram(post.name);
    post = {};
    gl.DeleteBuffers(1, &defaults);
    gl.DeleteVertexArrays(1, &emptyVAO);
    defaults = emptyVAO = 0;
    for (auto &page : pages) {
        if (page.fence) gl.DeleteSync(page.fence);
        for (auto *stream : {&page.vertices, &page.indices, &page.constants})
            gl.DeleteBuffers(1, &stream->name);
        page = {};
    }
    submitted = completed = 0;
    m_FFP.Shutdown();
    m_PublicResources.Clear();
    m_BufferUses.Clear();
    m_FrameState.Reset();
    m_TargetState.Reset();
    target = nullptr;
    m_BackBufferTexture = 0;
    bound = {};
    interval = -1;
}

CKBOOL CKGLRasterizerContext::BeginShutdown()
{
    if (!context) return TRUE;
    // DestroyContext may be called from either a success or a cancellation
    // callback. Its caller must retry after the outer dispatch returns.
    if (thread != SDL_GetCurrentThreadID() || deliveringReadbacks) return FALSE;
    m_ShuttingDown = TRUE;
    CancelReadbacks();
    if (!BindContext()) {
        lost = true;
        return FALSE;
    }
    DestroyDevice();
    while (accessDepth) Leave();
    if (!borrowed) SDL_GL_DestroyContext(context);
    context = nullptr;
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

CKBOOL CKGLRasterizerContext::SetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD Value)
{
    return CKFFSetTextureStageState(m_FFP, m_Stats, Stage, Tss, Value);
}

CKBOOL CKGLRasterizerContext::ResetTextureStages(int FirstStage, int StageCount)
{
    return CKFFResetTextureStages(m_FFP, m_Stats, FirstStage, StageCount);
}

CKBOOL CKGLRasterizerContext::GetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD *Value)
{
    return CKFFGetTextureStageState(m_FFP, m_Stats, Stage, Tss, Value);
}

CKBOOL CKGLRasterizerContext::SetTexture(CKDWORD Texture, int Stage)
{
    return CKFFSetTextureBinding(m_FFP, m_Stats, Texture,
                                 m_PublicResources.FindTexture(Texture), Stage);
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
