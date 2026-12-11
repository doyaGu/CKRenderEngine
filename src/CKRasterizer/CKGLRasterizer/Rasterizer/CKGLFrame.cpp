#include "CKGLRasterizerContext.h"
#include "CKGLShaders.h"
#include <algorithm>

void CKGLRasterizerContext::Attach(GLenum attachment, const Texture &t, int layer)
{
    if (t.target == GL_TEXTURE_3D)
        gl.FramebufferTextureLayer(GL_FRAMEBUFFER, attachment, t.name, 0, layer);
    else gl.FramebufferTexture2D(GL_FRAMEBUFFER, attachment,
        t.target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : t.target, t.name, 0);
}

void CKGLRasterizerContext::DeleteSurface(Surface &s)
{
    if (s.fbo == bound.framebuffer) bound.framebuffer = 0;
    if (s.owned) gl.DeleteTextures(1, &s.color);
    gl.DeleteRenderbuffers(1, &s.depth);
    gl.DeleteRenderbuffers(1, &s.multisample);
    gl.DeleteFramebuffers(1, &s.fbo);
    gl.DeleteFramebuffers(1, &s.resolve);
    s = {};
}

bool CKGLRasterizerContext::CreateSurface(Surface &surface, int width, int height, int samples,
                                           const Texture *texture, int layer)
{
    Surface s;
    s.width = width;
    s.height = height;
    s.samples = std::max(1, samples);
    s.owned = !texture;
    bool depthOnly = texture && texture->format == GL_DEPTH_COMPONENT24;
    gl.GenFramebuffers(1, &s.fbo);
    bound.framebuffer = 0;
    gl.BindFramebuffer(GL_FRAMEBUFFER, s.fbo);
    if (texture) {
        s.color = texture->name;
        Attach(depthOnly ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0, *texture, layer);
        if (depthOnly) {
            gl.DrawBuffer(GL_NONE);
            gl.ReadBuffer(GL_NONE);
        }
    } else {
        gl.GenTextures(1, &s.color);
        gl.ActiveTexture(GL_TEXTURE0);
        bound.textures[0] = 0;
        gl.BindTexture(GL_TEXTURE_2D, s.color);
        gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.color, 0);
    }
    auto renderbuffer = [&](GLuint &name, GLenum format, GLenum attachment) {
        gl.GenRenderbuffers(1, &name);
        gl.BindRenderbuffer(GL_RENDERBUFFER, name);
        if (samples > 1)
            gl.RenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, width, height);
        else gl.RenderbufferStorage(GL_RENDERBUFFER, format, width, height);
        gl.FramebufferRenderbuffer(GL_FRAMEBUFFER, attachment, GL_RENDERBUFFER, name);
    };
    if (samples > 1) {
        if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            DeleteSurface(s);
            return false;
        }
        s.resolve = s.fbo;
        gl.GenFramebuffers(1, &s.fbo);
        bound.framebuffer = 0;
        gl.BindFramebuffer(GL_FRAMEBUFFER, s.fbo);
        renderbuffer(s.multisample, texture ? texture->format : GL_RGBA8, GL_COLOR_ATTACHMENT0);
    }
    if (!depthOnly) renderbuffer(s.depth, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT);
    if (!Check("allocate framebuffer") || gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        DeleteSurface(s);
        return SDL_SetError("Incomplete OpenGL framebuffer (%dx%d, %dx)", width, height, samples);
    }
    if (s.owned || texture == (m_BackBufferTexture ? &textures.at(m_BackBufferTexture) : nullptr)) {
        // Virtual window alpha stays opaque, including under a partial clear.
        gl.Disable(GL_SCISSOR_TEST);
        gl.ColorMask(s.owned, s.owned, s.owned, GL_TRUE);
        const GLfloat black[] = {0, 0, 0, 1};
        gl.ClearBufferfv(GL_COLOR, 0, black);
        bound.validPipeline = false;
    }
    DeleteSurface(surface);
    surface = s;
    return true;
}

void CKGLRasterizerContext::Resolve(Surface &s)
{
    if (!s.dirty) return;
    if (s.resolve) {
        gl.Disable(GL_SCISSOR_TEST);
        bound.validPipeline = false;
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo);
        bound.framebuffer = 0;
        gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, s.resolve);
        gl.BlitFramebuffer(0, 0, s.width, s.height, 0, 0, s.width, s.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    s.dirty = false;
}

CKGLRasterizerContext::Surface &CKGLRasterizerContext::Current()
{
    if (target) return *target;
    return scene.fbo && !m_FrameState.Composited ? scene : native;
}

CKRECT CKGLRasterizerContext::LogicalTargetRect() const
{
    return target ? CKFFMakeRect(target->width, target->height) : CKFFMakeRect(m_Width, m_Height);
}

void CKGLRasterizerContext::UpdateTargetExtents()
{
    auto &s = Current();
    const CKRECT logical = LogicalTargetRect();
    const CKTextureDesc *desc = m_PublicResources.FindTexture(m_TargetState.Texture);
    m_FFP.SetTargetExtents(logical.right, logical.bottom, s.width, s.height);
    // Every draw goes to texture storage. CK row zero maps to GL row zero.
    // The window blit is the only place where rows change order.
    m_FFP.SetRenderTargetActive(TRUE);
    m_FFP.SetMultisampledTarget(s.samples > 1);
    m_FFP.SetDepthBiasFormat(CKRST_DEPTHFMT_D24S8);
    m_FFP.SetAlphaTestPrecision(CKFFTargetAlphaTestPrecision(desc, m_Bpp));
    m_FFP.SetColorTargetFormat(CKFFTargetColorFormat(desc, m_Bpp));
    bound.validPipeline = false;
}

bool CKGLRasterizerContext::PrepareFrameTarget()
{
    if (target || m_FrameState.TargetDecided) return true;
    if (!CKFFSupportedMSAASamples(m_Options.MSAASamples, caps.MaxMSAASamples) ||
        m_Width > caps.MaxTextureSize || m_Height > caps.MaxTextureSize) return false;
    const int w = CKFFScaledDimension(m_Width, m_Options.RenderScale, caps.MaxTextureSize);
    const int h = CKFFScaledDimension(m_Height, m_Options.RenderScale, caps.MaxTextureSize);
    const int samples = std::max(1, int(m_Options.MSAASamples));
    const bool separate = samples > 1 || m_Options.FXAA || m_Options.Sharpness > 0 ||
                          w != int(m_Width) || h != int(m_Height);
    if (separate && (scene.width != w || scene.height != h || scene.samples != samples) &&
        !CreateSurface(scene, w, h, samples)) return false;
    if (!separate && scene.fbo) DeleteSurface(scene);
    const auto *external = m_BackBufferTexture ? &textures.at(m_BackBufferTexture) : nullptr;
    if ((native.width != int(m_Width) || native.height != int(m_Height) ||
         (external ? native.color != external->name : !native.owned)) &&
        !CreateSurface(native, m_Width, m_Height, 1, external)) return false;
    frameOptions = m_Options;
    m_FrameState.TargetDecided = TRUE;
    UpdateTargetExtents();
    return true;
}

void CKGLRasterizerContext::BindTarget()
{
    auto &s = Current();
    if (bound.framebuffer != s.fbo) {
        gl.BindFramebuffer(GL_FRAMEBUFFER, s.fbo);
        gl.Viewport(0, 0, s.width, s.height);
        bound.framebuffer = s.fbo;
    }
    m_FrameState.Open = TRUE;
    if (!m_FrameState.PassOpen) ++m_FramePasses;
    m_FrameState.PassOpen = TRUE;
}

void CKGLRasterizerContext::Scissor(CKRECT r)
{
    gl.Scissor(r.left, Current().height - r.bottom, r.right - r.left, r.bottom - r.top);
}

bool CKGLRasterizerContext::EnsureDrawPass()
{
    if (!PrepareFrameTarget()) return false;
    BindTarget();
    return true;
}

CKBOOL CKGLRasterizerContext::Resize(int x, int y, int width, int height, CKDWORD)
{
    Access access(*this);
    if (!access || width <= 0 || height <= 0 || unsigned(width) > caps.MaxTextureSize ||
        unsigned(height) > caps.MaxTextureSize || m_FrameState.Phase != CKFF_FRAME_IDLE) return FALSE;
    m_PosX = x;
    m_PosY = y;
    if (width == int(m_Width) && height == int(m_Height) && !m_BackBufferTexture) return TRUE;
    m_Width = width;
    m_Height = height;
    m_BackBufferTexture = 0;
    m_FrameState.Reset();
    CKViewportData viewport = m_FFP.GetViewport();
    viewport.ViewX = viewport.ViewY = 0;
    viewport.ViewWidth = width;
    viewport.ViewHeight = height;
    m_FFP.SetViewport(viewport);
    return PrepareFrameTarget();
}

CKBOOL CKGLRasterizerContext::SetOptions(const CKRasterizerOptions *options)
{
    if (!options || !CKFFSupportedMSAASamples(options->MSAASamples, m_Created ? caps.MaxMSAASamples : 16))
        return FALSE;
    SetContextOptions(*options);
    if (m_Created) {
        if (!m_FrameState.Open) m_FrameState.TargetDecided = FALSE;
        m_FFP.SetRenderOptions(m_Options.DisableTextureFiltering, m_Options.DisableMipmaps,
                               m_Options.ForceAnisotropicFiltering);
    }
    return TRUE;
}

CKBOOL CKGLRasterizerContext::SetBackBufferTexture(CKDWORD handle)
{
    Access access(*this);
    if (!access || m_FrameState.Open || target) return FALSE;
    if (m_BackBufferTexture == handle) return TRUE;
    if (handle) {
        const auto *desc = m_PublicResources.FindTexture(handle);
        if (!desc || !(desc->Flags & CKRST_TEXTURE_RENDERTARGET) ||
            desc->Flags & (CKRST_TEXTURE_DEPTHSTENCIL | CKRST_TEXTURE_CUBEMAP | CKRST_TEXTURE_VOLUMEMAP) ||
            desc->MipMapCount != 1 || CKRSTTextureMSAASamples(desc->Flags) > 1 ||
            desc->Format.Width != int(m_Width) || desc->Format.Height != int(m_Height)) return FALSE;
    }
    CKDWORD previous = m_BackBufferTexture;
    m_BackBufferTexture = handle;
    m_FrameState.TargetDecided = FALSE;
    if (PrepareFrameTarget()) return TRUE;
    m_BackBufferTexture = previous;
    return FALSE;
}

CKBOOL CKGLRasterizerContext::SetTargetTexture(CKDWORD handle, int width, int height, CKRST_CUBEFACE face)
{
    Access access(*this);
    if (!access || m_FrameState.IsOverlayActive() || (handle && handle == m_BackBufferTexture)) return FALSE;
    CKFFRenderTargetState next;
    Surface *surface = nullptr;
    if (handle) {
        const auto *desc = m_PublicResources.FindTexture(handle);
        if (!desc) return FALSE;
        bool volume = desc->Flags & CKRST_TEXTURE_VOLUMEMAP;
        if ((volume && unsigned(face) >= desc->Depth) ||
            !next.Set(handle, *desc, width, height, volume ? CKRST_CUBEFACE_XPOS : face)) {
            Diag(CKRST_DIAG_INVALID_TARGET);
            return FALSE;
        }
        next.Face = face;
        surface = &targets[{handle, int(face)}];
        if (!surface->fbo && !CreateSurface(*surface, next.Width, next.Height,
            CKRSTTextureMSAASamples(desc->Flags), &textures.at(handle), face)) return FALSE;
    }
    if (target) {
        Resolve(*target);
        GenerateMips(textures.at(m_TargetState.Texture));
    }
    target = surface;
    m_TargetState = next;
    m_FrameState.PassOpen = FALSE;
    if (!PrepareFrameTarget()) return FALSE;
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKGLRasterizerContext::Clear(CKDWORD flags, CKDWORD color, float z, CKDWORD stencil, int count, CKRECT *rects)
{
    Access access(*this);
    if (!access || (count > 0 && !rects) || !EnsureDrawPass()) return FALSE;
    auto &s = Current();
    const auto logical = LogicalTargetRect();
    const auto &vp = m_FFP.GetViewport();
    const CKRECT viewport = {int(vp.ViewX), int(vp.ViewY), int(vp.ViewX+vp.ViewWidth), int(vp.ViewY+vp.ViewHeight)};
    const GLfloat rgba[] = {((color >> 16)&255)/255.f, ((color >> 8)&255)/255.f, (color&255)/255.f,
                            target ? (color >> 24)/255.f : 1.f};
    gl.Enable(GL_SCISSOR_TEST);
    gl.ColorMask(1, 1, 1, 1);
    gl.DepthMask(GL_TRUE);
    gl.StencilMaskSeparate(GL_FRONT_AND_BACK, ~0u);
    bound.validPipeline = false;
    for (int i = 0; i < std::max(count, 1); ++i) {
        CKRECT r = count > 0 ? rects[i] : viewport;
        r.left = std::max(0, r.left);
        r.top = std::max(0, r.top);
        r.right = std::min(logical.right, r.right);
        r.bottom = std::min(logical.bottom, r.bottom);
        if (r.left >= r.right || r.top >= r.bottom) continue;
        r = CKFFScaleRect(r, logical, CKFFMakeRect(s.width, s.height));
        gl.Scissor(r.left, r.top, r.right-r.left, r.bottom-r.top);
        if (flags & CKRST_CTXCLEAR_COLOR) gl.ClearBufferfv(GL_COLOR, 0, rgba);
        if (flags & CKRST_CTXCLEAR_DEPTH) gl.ClearBufferfv(GL_DEPTH, 0, &z);
        const GLint mask = GLint(stencil);
        if (flags & CKRST_CTXCLEAR_STENCIL) gl.ClearBufferiv(GL_STENCIL, 0, &mask);
        s.dirty = true;
        ++m_FrameClears;
    }
    return true;
}

CKBOOL CKGLRasterizerContext::BeginScene()
{
    if (m_FrameState.Phase != CKFF_FRAME_IDLE || !Enter()) return FALSE;
    if (!EnsureDrawPass()) { Leave(); return FALSE; }
    m_FFP.BeginDebugFrame();
    m_FrameState.Phase = CKFF_FRAME_SCENE;
    return TRUE;
}

CKBOOL CKGLRasterizerContext::EndScene()
{
    if (!Ready() || !m_FrameState.IsSceneActive()) return FALSE;
    m_FrameState.Phase = CKFF_FRAME_IDLE;
    Leave();
    return TRUE;
}

bool CKGLRasterizerContext::Composite()
{
    if (!scene.fbo || m_FrameState.Composited) return true;
    Resolve(scene);
    bound.framebuffer = 0;
    gl.BindFramebuffer(GL_FRAMEBUFFER, native.fbo);
    gl.Viewport(0, 0, native.width, native.height);
    gl.ColorMask(1, 1, 1, 0);
    BindProgram(post.name);
    gl.Uniform4f(postParams, 1.f/scene.width, 1.f/scene.height,
                 frameOptions.FXAA ? 1.f : 0.f, frameOptions.Sharpness);
    ScreenPass(post.name, scene.color);
    ++m_FramePasses;
    m_FrameState.Composited = TRUE;
    UpdateTargetExtents();
    return Check("composite");
}

CKBOOL CKGLRasterizerContext::BeginOverlayPhase()
{
    if (target || m_FrameState.Phase != CKFF_FRAME_IDLE || !Enter()) return FALSE;
    if (!PrepareFrameTarget() || !Composite()) { Leave(); return FALSE; }
    m_FrameState.Phase = CKFF_FRAME_OVERLAY;
    BindTarget();
    return TRUE;
}

void CKGLRasterizerContext::FinishFrame()
{
    auto &page = PageForDraw();
    page.fence = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    page.submission = ++submitted;
    gl.Flush();
    m_BufferUses.MarkSubmitted(submitted);
    m_BufferUses.Retire(GetCompletedSubmitId());
    bound.validBlocks = 0;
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
    DeliverReadbacks(false);
}

CKBOOL CKGLRasterizerContext::BackToFront(CKBOOL vsync)
{
    Access access(*this);
    if (!access || m_FrameState.IsSceneActive()) return FALSE;
    if (m_FrameState.IsOverlayActive()) Leave();
    bool ok = true;
    if (target) {
        Resolve(*target);
        GenerateMips(textures.at(m_TargetState.Texture));
    } else if (m_FrameState.Open) {
        ok = Composite();
        if (ok && !m_BackBufferTexture) {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            gl.Disable(GL_SCISSOR_TEST);
            bound.validPipeline = false;
            gl.BindFramebuffer(GL_READ_FRAMEBUFFER, native.fbo);
            bound.framebuffer = 0;
            gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            gl.BlitFramebuffer(0, 0, native.width, native.height, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            bound.framebuffer = 0;
            gl.BindFramebuffer(GL_FRAMEBUFFER, 0);
            if (interval != int(!!vsync) && SDL_GL_SetSwapInterval(!!vsync)) interval = !!vsync;
            ok = SDL_GL_SwapWindow(window);
        }
        m_FrameState.NativePresented = ok;
    }
    FinishFrame();
    // A readback callback may have shut down the device.
    if (!Ready()) return FALSE;
    if (robust && gl.GetGraphicsResetStatus() != GL_NO_ERROR) {
        lost = true;
        return SDL_SetError("OpenGL device reset");
    }
    return ok && Check("present");
}

void CKGLRasterizerContext::ScreenPass(GLuint program, GLuint texture)
{
    for (GLenum flag : {GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE, GL_BLEND})
        gl.Disable(flag);
    for (int i = 0; i < 8; ++i) gl.Disable(GL_CLIP_DISTANCE0 + i);
    gl.PolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    BindProgram(program);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.BindTexture(GL_TEXTURE_2D, texture);
    CKSamplerDesc linear = {CKRST_FILTER_LINEAR, CKRST_FILTER_LINEAR, CKRST_FILTER_NONE,
                            CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP};
    gl.BindSampler(0, Sampler(linear));
    gl.BindVertexArray(emptyVAO);
    gl.DrawArrays(GL_TRIANGLES, 0, 3);
    bound = {};
}

// Quantize the result of blending. Rounding the source fragment would give
// different values for translucent draws and separate alpha equations.
bool CKGLRasterizerContext::Quantize(CKFFColorTargetFormat format, bool enabled, unsigned writes)
{
    if (!dither.name) {
        const std::string version = "#version 330 core\n";
        if (!Link(dither, version + CKGLShaders::Screen, version + CKGLShaders::Dither)) return false;
    }
    auto &s = Current();
    if ((scratch.width != s.width || scratch.height != s.height) &&
        !CreateSurface(scratch, s.width, s.height, 1)) return false;
    gl.Disable(GL_SCISSOR_TEST);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, s.fbo);
    bound.framebuffer = 0;
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, scratch.fbo);
    gl.BlitFramebuffer(0, 0, s.width, s.height, 0, 0, s.width, s.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    bound.framebuffer = 0;
    gl.BindFramebuffer(GL_FRAMEBUFFER, s.fbo);
    gl.ColorMask(writes & 1, !!(writes & 2), !!(writes & 4), (writes & 8) && target);
    BindProgram(dither.name);
    float levels = format == CKFF_COLOR_TARGET_RGBA4 ? 15.f : 31.f;
    gl.Uniform4f(dither.quantize, levels, format == CKFF_COLOR_TARGET_RGB565 ? 63.f : levels, levels, enabled);
    ScreenPass(dither.name, scratch.color);
    ++m_FramePasses;
    return true;
}
