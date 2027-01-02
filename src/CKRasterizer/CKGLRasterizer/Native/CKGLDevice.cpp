#include "CKGLRasterizerContext.h"
#include "CKGLShaders.h"
#include "CKRenderDiagnosticsContext.h"
#include "CKRenderSettings.h"
#include "XUtil.h"

#include <cstdio>
#include <cstring>

bool CKGLRasterizerContext::Ready() const
{
    return m_GLContext && SDL_GetCurrentThreadID() == m_OwnerThread && !m_DeviceLost && !m_ShuttingDown;
}

bool CKGLRasterizerContext::Enter()
{
    return Ready() && BindContext();
}

bool CKGLRasterizerContext::BindContext()
{
    if (m_AccessDepth == 0) {
        m_PreviousContext = SDL_GL_GetCurrentContext();
        m_PreviousWindow = SDL_GL_GetCurrentWindow();
        if ((m_PreviousContext != m_GLContext || m_PreviousWindow != m_SdlWindow) &&
            !m_MakeCurrent(m_SdlWindow, m_GLContext))
            return false;
        if (m_BorrowedContext) {
            m_HostState.Save(m_GL);
            CKGLState::Prepare(m_GL);
            m_Bound = {};
        }
    } else if (SDL_GL_GetCurrentContext() != m_GLContext && !m_MakeCurrent(m_SdlWindow, m_GLContext)) {
        return false;
    }
    ++m_AccessDepth;
    return true;
}

void CKGLRasterizerContext::Leave()
{
    if (--m_AccessDepth)
        return;
    if (SDL_GL_GetCurrentContext() != m_GLContext && !m_MakeCurrent(m_SdlWindow, m_GLContext)) {
        m_DeviceLost = true;
        return;
    }
    if (m_BorrowedContext)
        m_HostState.Restore(m_GL);
    if (m_PreviousContext != m_GLContext || m_PreviousWindow != m_SdlWindow)
        m_MakeCurrent(m_PreviousWindow, m_PreviousContext);
}

bool CKGLRasterizerContext::Check(const char *operation)
{
    GLenum error = m_GL.GetError();
    if (error == GL_NO_ERROR)
        return true;
    if (error == GL_CONTEXT_LOST)
        m_DeviceLost = true;
    SDL_LogError(SDL_LOG_CATEGORY_RENDER, "OpenGL %s failed (0x%x)", operation, error);
    return SDL_SetError("OpenGL %s failed (0x%x)", operation, error);
}

bool CKGLRasterizerContext::InitDevice()
{
    GLint major, minor, profile;
    m_GL.GetIntegerv(GL_MAJOR_VERSION, &major);
    m_GL.GetIntegerv(GL_MINOR_VERSION, &minor);
    m_GL.GetIntegerv(GL_CONTEXT_PROFILE_MASK, &profile);
    const auto string = [&](GLenum name) {
        auto *value = m_GL.GetString(name);
        return value ? reinterpret_cast<const char *>(value) : "";
    };
    int glslMajor = 0, glslMinor = 0;
    std::sscanf(string(GL_SHADING_LANGUAGE_VERSION), "%d.%d", &glslMajor, &glslMinor);
    if (major * 10 + minor < 33 || !(profile & GL_CONTEXT_CORE_PROFILE_BIT) ||
        glslMajor * 100 + glslMinor < 330)
        return SDL_SetError("OpenGL 3.3 Core and GLSL 330 required, got %s", string(GL_VERSION));
    m_Fingerprint = XString(string(GL_VENDOR)) + "|" + string(GL_RENDERER) + "|" + string(GL_VERSION) +
                    "|" + string(GL_SHADING_LANGUAGE_VERSION);
    SDL_Log("OpenGL: %s", m_Fingerprint.CStr());
    m_AppleSoftwareRenderer = strcmp(string(GL_RENDERER), "Apple Software Renderer") == 0;

    static constexpr struct {
        GLenum Limit;
        GLint Minimum;
    } requirements[] = {
        {GL_MAX_TEXTURE_IMAGE_UNITS, 16},  {GL_MAX_VERTEX_ATTRIBS, 16},
        {GL_MAX_VERTEX_UNIFORM_BLOCKS, 9}, {GL_MAX_UNIFORM_BUFFER_BINDINGS, CKRST_BLOCK_COUNT},
        {GL_MAX_UNIFORM_BLOCK_SIZE, 896},  {GL_MAX_CLIP_DISTANCES, 6},
        {GL_MAX_COLOR_ATTACHMENTS, 1}};

    for (const auto &requirement : requirements) {
        const GLenum limit = requirement.Limit;
        const GLint minimum = requirement.Minimum;
        GLint actual = 0;
        m_GL.GetIntegerv(limit, &actual);
        if (actual < minimum)
            return SDL_SetError("OpenGL limit 0x%x is %d, need %d", limit, actual, minimum);
    }
    GLint maxTexture, samples;
    m_GL.GetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexture);
    m_GL.GetIntegerv(GL_MAX_CUBE_MAP_TEXTURE_SIZE, &m_MaxCubeSize);
    m_GL.GetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &m_MaxVolumeSize);
    m_GL.GetIntegerv(GL_MAX_SAMPLES, &samples);
    GLint viewportLimits[2] = {};
    m_GL.GetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &m_MaxTargetSize);
    m_GL.GetIntegerv(GL_MAX_VIEWPORT_DIMS, viewportLimits);
    m_MaxTargetSize = XMin(XMin(maxTexture, m_MaxTargetSize), XMin(viewportLimits[0], viewportLimits[1]));
    if (m_MaxTargetSize <= 0)
        return SDL_SetError("No usable OpenGL framebuffer size");
    m_GL.GetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &m_UniformAlignment);
    if (major * 10 + minor < 44 && !SDL_GL_ExtensionSupported("GL_ARB_buffer_storage"))
        m_GL.BufferStorage = nullptr;
    m_MaxAnisotropy = 1;
    if (SDL_GL_ExtensionSupported("GL_EXT_texture_filter_anisotropic") ||
        SDL_GL_ExtensionSupported("GL_ARB_texture_filter_anisotropic"))
        m_GL.GetIntegerv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &m_MaxAnisotropy);
    m_SupportsS3TC = SDL_GL_ExtensionSupported("GL_EXT_texture_compression_s3tc");
    m_SupportsLabels = m_GL.ObjectLabel && m_GL.PushDebugGroup && m_GL.PopDebugGroup &&
                       (major * 10 + minor >= 43 || SDL_GL_ExtensionSupported("GL_KHR_debug"));
    m_SupportsRobustness = m_GL.GetGraphicsResetStatus &&
                           (major * 10 + minor >= 45 || SDL_GL_ExtensionSupported("GL_KHR_robustness"));
    CKRenderDiagnosticScope scope(GetDiagnosticContext());
    const CKRenderSettingsView settings(CKRenderSettingsSection::OpenGL);
    m_DebugEnabled =
        settings.GetBool("Debug", CKRenderSettingsParseBool(SDL_getenv("CKRE_GL_DEBUG"), false));
    GLint formats = 0;
    if (m_GL.ProgramBinary && m_GL.GetProgramBinary && m_GL.ProgramParameteri &&
        (major * 10 + minor >= 41 || SDL_GL_ExtensionSupported("GL_ARB_get_program_binary")))
        m_GL.GetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    m_SupportsProgramBinaries =
        formats > 0 && settings.GetBool("ProgramCache", CKRenderSettingsParseBool(
                                                            SDL_getenv("CKRE_GL_PROGRAM_CACHE"), true));
    m_BinaryFormats.Clear();
    if (m_SupportsProgramBinaries) {
        m_BinaryFormats.Resize(formats);
        m_GL.GetIntegerv(GL_PROGRAM_BINARY_FORMATS, m_BinaryFormats.Begin());
        const auto path = CKRenderUserFile(&CKGLShaders::Screen, "CKGLCache");
        m_CacheDirectory = path.IsEmpty() ? "" : path.CStr();
        m_SupportsProgramBinaries =
            !m_CacheDirectory.IsEmpty() && SDL_CreateDirectory(m_CacheDirectory.CStr());
    }
    m_Caps.ShaderFormat = CKRST_SHADER_FORMAT_GLSL;
    m_Caps.ShaderProfile = CKRST_SHADER_PROFILE_GLSL;
    m_Caps.HomogeneousDepth = m_Caps.OriginBottomLeft = m_Caps.RequiresIntermediateTarget = TRUE;
    m_Caps.MaxTextureSize = maxTexture;
    m_Caps.MaxTextureBindings = CKFF_TEXTURE_SLOT_COUNT;
    if (!ProbeSamples(samples))
        return false;
    if (m_DebugEnabled)
        SDL_Log("OpenGL limits: 2D=%d cube=%d volume=%d target=%d MSAA=%u mask=0x%x anisotropy=%d DXT=%s "
                "labels=%d programCache=%d",
                maxTexture, m_MaxCubeSize, m_MaxVolumeSize, m_MaxTargetSize,
                unsigned(m_Caps.MaxMSAASamples), unsigned(m_SampleMask), m_MaxAnisotropy,
                m_SupportsS3TC ? "S3TC" : "CPU", m_SupportsLabels, m_SupportsProgramBinaries);
    if (!SupportsSamples(m_Options.MSAASamples))
        return SDL_SetError("Unsupported OpenGL sample count %u", unsigned(m_Options.MSAASamples));
    m_Caps.MaxPasses = CKRST_MAX_PASSES;
    m_Caps.Features = CKRST_DEVCAPS_VERTEX_SHADER | CKRST_DEVCAPS_PIXEL_SHADER | CKRST_DEVCAPS_PASSES |
                      CKRST_DEVCAPS_FRAMEBUFFER | CKRST_DEVCAPS_TRANSIENT_BUFFERS | CKRST_DEVCAPS_SCISSOR |
                      CKRST_DEVCAPS_TEXTURE_READBACK | CKRST_DEVCAPS_BUFFER_UPDATE |
                      CKRST_DEVCAPS_TEXTURE_UPDATE | CKRST_DEVCAPS_DEPTH_TEXTURE |
                      CKRST_DEVCAPS_BLEND_EQUATION | CKRST_DEVCAPS_BLIT | CKRST_DEVCAPS_INDEX32 |
                      CKRST_DEVCAPS_TEXTURE_CUBE | CKRST_DEVCAPS_TEXTURE_3D |
                      CKRST_DEVCAPS_VERTEX_ATTRIB_HALF | CKRST_DEVCAPS_STENCIL_WRITE_MASK;

    if (!m_FFP.Init(m_Caps.Features, m_Caps.MaxTextureBindings,
                    CKRST_SHADER_TARGET_NDC_MINUS_ONE_TO_ONE | CKRST_SHADER_TARGET_ORIGIN_BOTTOM_LEFT |
                        CKRST_SHADER_TARGET_OPTIONAL_NORMAL_MATRIX))
        return false;
    // Complete every unused sampler in a general program. Binding zero
    // leaves the result driver dependent on several desktop implementations.
    constexpr GLenum kinds[] = {GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D};
    const CKDWORD black = 0;
    for (int i = 0; i < 3; ++i) {
        auto &padding = m_Padding[i];
        padding.Target = kinds[i];
        m_GL.GenTextures(1, &padding.Name);
        m_GL.BindTexture(padding.Target, padding.Name);
        if (padding.Target == GL_TEXTURE_3D)
            m_GL.TexImage3D(padding.Target, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
        else
            for (int face = 0; face < (i == 1 ? 6 : 1); ++face)
                m_GL.TexImage2D(i == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + face : padding.Target, 0,
                                GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &black);
    }
    m_NeutralSampler = Sampler(CKFFTextureSlot{}.Sampler);
    m_GL.GenVertexArrays(1, &m_EmptyVAO);
    m_GL.GenBuffers(1, &m_Defaults);
    m_GL.BindBuffer(GL_ARRAY_BUFFER, m_Defaults);
    unsigned values[16][4] = {};
    const auto desc = CKFFBuildProgramInterface(1, 2);
    for (const auto &input : desc.VertexInputs)
        std::memcpy(values[input.Location], input.DefaultValue, 16);
    m_GL.BufferData(GL_ARRAY_BUFFER, sizeof(values), values, GL_STATIC_DRAW);
    const char *version = "#version 330 core\n";
    if (!Link(m_Post, {version, CKGLShaders::Screen}, {version, CKGLShaders::Post}))
        return false;
    m_PostParams = m_GL.GetUniformLocation(m_Post.Name, "u_postParams");
    CKFFTextureBindingSet basic;
    CKFFInitTextureBindingSet(&basic);
    if (!SelectProgram(false, false, basic) || !SelectProgram(true, false, basic))
        return false;
    if (!PrepareFrameTarget() || !Check("initialize framebuffer"))
        return false;
    static_cast<CKGLRasterizerDriver *>(m_Driver)->Publish(m_Caps, m_MaxAnisotropy);
    return true;
}

void CKGLRasterizerContext::DestroyDevice()
{
    for (auto it = m_Readbacks.Begin(); it != m_Readbacks.End(); ++it) {
        auto &item = *it;
        m_GL.DeleteSync(item.Fence);
        m_GL.DeleteBuffers(1, &item.Buffer);
    }
    m_Readbacks.Clear();
    for (auto it = m_RenderTargets.Begin(); it != m_RenderTargets.End(); ++it) {
        auto &layers = *it;
        for (auto layer = layers.Begin(); layer != layers.End(); ++layer)
            DeleteSurface(*layer);
    }
    m_RenderTargets.Clear();
    DeleteSurface(m_BackBuffer);
    DeleteSurface(m_SceneTarget);
    for (auto it = m_Textures.Begin(); it != m_Textures.End(); ++it) {
        auto &texture = *it;
        if (!texture.Borrowed)
            m_GL.DeleteTextures(1, &texture.Name);
    }
    m_Textures.Clear();
    for (auto &padding : m_Padding) {
        m_GL.DeleteTextures(1, &padding.Name);
        padding = {};
    }
    m_NeutralSampler = 0;
    for (auto it = m_Buffers.Begin(); it != m_Buffers.End(); ++it) {
        auto &buffer = *it;
        m_GL.DeleteBuffers(1, &buffer);
    }
    m_Buffers.Clear();
    for (auto it = m_VertexArrays.Begin(); it != m_VertexArrays.End(); ++it) {
        auto &vao = *it;
        m_GL.DeleteVertexArrays(1, &vao.Name);
    }
    m_VertexArrays.Clear();
    for (auto it = m_Samplers.Begin(); it != m_Samplers.End(); ++it) {
        auto &entry = *it;
        m_GL.DeleteSamplers(1, &entry.Name);
    }
    m_Samplers.Clear();
    for (auto it = m_Programs.Begin(); it != m_Programs.End(); ++it) {
        auto &program = *it;
        m_GL.DeleteProgram(program.Name);
    }
    m_Programs.Clear();
    DeleteSurface(m_Scratch);
    if (m_Dither.Name)
        m_GL.DeleteProgram(m_Dither.Name);
    m_Dither = {};
    if (m_Post.Name)
        m_GL.DeleteProgram(m_Post.Name);
    m_Post = {};
    m_GL.DeleteBuffers(1, &m_Defaults);
    m_GL.DeleteVertexArrays(1, &m_EmptyVAO);
    m_Defaults = m_EmptyVAO = 0;
    for (auto &page : m_UploadPages) {
        if (page.Fence)
            m_GL.DeleteSync(page.Fence);
        CKGLUploadStream *streams[] = {&page.Vertices, &page.Indices, &page.Constants};
        for (auto *stream : streams)
            m_GL.DeleteBuffers(1, &stream->Name);
        page = {};
    }
    m_Submitted = m_Completed = 0;
    m_FFP.Shutdown();
    m_PublicResources.Clear();
    m_BufferUses.Clear();
    m_FrameState.Reset();
    m_TargetState.Reset();
    m_ActiveTarget = nullptr;
    m_BackBufferTexture = 0;
    m_Bound = {};
    m_SwapInterval = -1;
}
