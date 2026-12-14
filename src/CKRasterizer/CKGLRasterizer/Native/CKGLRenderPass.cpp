#include "CKGLRasterizerContext.h"
#include "CKGLShaders.h"

#include <algorithm>

bool CKGLRasterizerContext::ProbeSamples(int maximum)
{
    // GL_MAX_SAMPLES is an upper bound. A 3.3 driver may round a request
    // up to the next supported count, differently for color and depth.
    m_SampleMask = 0;
    m_Caps.MaxMSAASamples = 1;
    GLuint buffer = 0;
    m_GL.GenRenderbuffers(1, &buffer);
    if (!buffer)
        return SDL_SetError("Could not allocate OpenGL MSAA probe");
    m_GL.BindRenderbuffer(GL_RENDERBUFFER, buffer);
    for (int requested : {2, 4, 8, 16}) {
        if (requested > maximum)
            break;
        bool supported = true;
        for (GLenum format : {GL_RGBA8, GL_DEPTH24_STENCIL8}) {
            GLint actual = 0;
            m_GL.RenderbufferStorageMultisample(GL_RENDERBUFFER, requested, format, 1, 1);
            m_GL.GetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &actual);
            const GLenum error = m_GL.GetError();
            if (error == GL_CONTEXT_LOST || error == GL_OUT_OF_MEMORY) {
                m_DeviceLost = error == GL_CONTEXT_LOST;
                m_GL.DeleteRenderbuffers(1, &buffer);
                return SDL_SetError("OpenGL MSAA probe failed (0x%x)", error);
            }
            if (error != GL_NO_ERROR || actual != requested) {
                supported = false;
                break;
            }
        }
        if (supported) {
            m_SampleMask |= requested;
            m_Caps.MaxMSAASamples = requested;
        }
    }
    m_GL.DeleteRenderbuffers(1, &buffer);
    return Check("probe MSAA");
}

void CKGLRasterizerContext::Attach(GLenum attachment, const CKGLTexture &texture, int layer)
{
    if (texture.Target == GL_TEXTURE_3D)
        m_GL.FramebufferTextureLayer(GL_FRAMEBUFFER, attachment, texture.Name, 0, layer);
    else
        m_GL.FramebufferTexture2D(
            GL_FRAMEBUFFER, attachment,
            texture.Target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + layer : texture.Target,
            texture.Name, 0);
}

void CKGLRasterizerContext::DeleteSurface(CKGLSurface &surface)
{
    if (surface.FBO == m_Bound.Framebuffer)
        m_Bound.Framebuffer = 0;
    if (surface.Owned)
        m_GL.DeleteTextures(1, &surface.Color);
    m_GL.DeleteRenderbuffers(1, &surface.Depth);
    m_GL.DeleteRenderbuffers(1, &surface.Multisample);
    m_GL.DeleteFramebuffers(1, &surface.FBO);
    m_GL.DeleteFramebuffers(1, &surface.Resolve);
    surface = {};
}

bool CKGLRasterizerContext::CreateSurface(CKGLSurface &surface,
                                          int width,
                                          int height,
                                          int samples,
                                          const CKGLTexture *texture,
                                          int layer,
                                          bool backBuffer)
{
    if (width <= 0 || height <= 0 || width > m_MaxTargetSize || height > m_MaxTargetSize ||
        !SupportsSamples(samples))
        return false;
    CKGLSurface next;
    next.Width = width;
    next.Height = height;
    next.Samples = std::max(1, samples);
    next.Owned = !texture;
    bool depthOnly = texture && texture->Format == GL_DEPTH_COMPONENT24;
    m_GL.GenFramebuffers(1, &next.FBO);
    m_Bound.Framebuffer = 0;
    m_GL.BindFramebuffer(GL_FRAMEBUFFER, next.FBO);
    if (texture) {
        next.Color = texture->Name;
        Attach(depthOnly ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0, *texture, layer);
        if (depthOnly) {
            m_GL.DrawBuffer(GL_NONE);
            m_GL.ReadBuffer(GL_NONE);
        }
    } else {
        m_GL.GenTextures(1, &next.Color);
        m_GL.ActiveTexture(GL_TEXTURE0);
        m_Bound.Textures[0] = 0;
        m_GL.BindTexture(GL_TEXTURE_2D, next.Color);
        m_GL.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        m_GL.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        m_GL.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, next.Color, 0);
    }
    auto renderbuffer = [&](GLuint &name, GLenum format, GLenum attachment) {
        m_GL.GenRenderbuffers(1, &name);
        m_GL.BindRenderbuffer(GL_RENDERBUFFER, name);
        if (samples > 1)
            m_GL.RenderbufferStorageMultisample(GL_RENDERBUFFER, samples, format, width, height);
        else
            m_GL.RenderbufferStorage(GL_RENDERBUFFER, format, width, height);
        m_GL.FramebufferRenderbuffer(GL_FRAMEBUFFER, attachment, GL_RENDERBUFFER, name);
    };
    if (samples > 1) {
        if (m_GL.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            DeleteSurface(next);
            return false;
        }
        next.Resolve = next.FBO;
        m_GL.GenFramebuffers(1, &next.FBO);
        m_Bound.Framebuffer = 0;
        m_GL.BindFramebuffer(GL_FRAMEBUFFER, next.FBO);
        renderbuffer(next.Multisample, texture ? texture->Format : GL_RGBA8, GL_COLOR_ATTACHMENT0);
    }
    if (!depthOnly)
        renderbuffer(next.Depth, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT);
    if (!Check("allocate framebuffer") ||
        m_GL.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        DeleteSurface(next);
        return SDL_SetError("Incomplete OpenGL framebuffer (%dx%d, %dx)", width, height, samples);
    }
    if (next.Owned || backBuffer) {
        // Virtual window alpha stays opaque, including under a partial clear.
        m_GL.Disable(GL_SCISSOR_TEST);
        m_GL.ColorMaski(0, next.Owned, next.Owned, next.Owned, GL_TRUE);
        const GLfloat black[] = {0, 0, 0, 1};
        m_GL.ClearBufferfv(GL_COLOR, 0, black);
        m_Bound.ValidPipeline = false;
    }
    DeleteSurface(surface);
    surface = next;
    return true;
}

void CKGLRasterizerContext::Resolve(CKGLSurface &surface)
{
    if (!surface.Dirty)
        return;
    if (surface.Resolve) {
        m_GL.Disable(GL_SCISSOR_TEST);
        m_Bound.ValidPipeline = false;
        m_GL.BindFramebuffer(GL_READ_FRAMEBUFFER, surface.FBO);
        m_Bound.Framebuffer = 0;
        m_GL.BindFramebuffer(GL_DRAW_FRAMEBUFFER, surface.Resolve);
        m_GL.BlitFramebuffer(0, 0, surface.Width, surface.Height, 0, 0, surface.Width, surface.Height,
                             GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    surface.Dirty = false;
}

void CKGLRasterizerContext::ScreenPass(GLuint program, GLuint texture)
{
    m_GL.SetBlendEnabled(false);
    for (GLenum flag : {GL_DEPTH_TEST, GL_STENCIL_TEST, GL_SCISSOR_TEST, GL_CULL_FACE})
        m_GL.Disable(flag);
    for (int i = 0; i < 8; ++i)
        m_GL.Disable(GL_CLIP_DISTANCE0 + i);
    m_GL.PolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    BindProgram(program);
    m_GL.ActiveTexture(GL_TEXTURE0);
    m_GL.BindTexture(GL_TEXTURE_2D, texture);
    CKSamplerDesc linear = {CKRST_FILTER_LINEAR, CKRST_FILTER_LINEAR, CKRST_FILTER_NONE,
                            CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP};
    m_GL.BindSampler(0, Sampler(linear));
    m_GL.BindVertexArray(m_EmptyVAO);
    m_GL.DrawArrays(GL_TRIANGLES, 0, 3);
    m_Bound = {};
}

// Quantize the result of blending. Rounding the source fragment would give
// different values for translucent draws and separate alpha equations.
bool CKGLRasterizerContext::Quantize(CKFFColorTargetFormat format, bool enabled, unsigned writes)
{
    if (!m_Dither.Name) {
        const std::string version = "#version 330 core\n";
        if (!Link(m_Dither, version + CKGLShaders::Screen, version + CKGLShaders::Dither))
            return false;
    }
    auto &surface = CurrentSurface();
    if ((m_Scratch.Width != surface.Width || m_Scratch.Height != surface.Height) &&
        !CreateSurface(m_Scratch, surface.Width, surface.Height, 1))
        return false;
    m_GL.Disable(GL_SCISSOR_TEST);
    m_GL.BindFramebuffer(GL_READ_FRAMEBUFFER, surface.FBO);
    m_Bound.Framebuffer = 0;
    m_GL.BindFramebuffer(GL_DRAW_FRAMEBUFFER, m_Scratch.FBO);
    m_GL.BlitFramebuffer(0, 0, surface.Width, surface.Height, 0, 0, surface.Width, surface.Height,
                         GL_COLOR_BUFFER_BIT, GL_NEAREST);
    m_Bound.Framebuffer = 0;
    m_GL.BindFramebuffer(GL_FRAMEBUFFER, surface.FBO);
    m_GL.ColorMaski(0, writes & 1, !!(writes & 2), !!(writes & 4), (writes & 8) && m_ActiveTarget);
    BindProgram(m_Dither.Name);
    float levels = format == CKFF_COLOR_TARGET_RGBA4 ? 15.f : 31.f;
    m_GL.Uniform4f(m_Dither.Quantize, levels, format == CKFF_COLOR_TARGET_RGB565 ? 63.f : levels, levels,
                   enabled);
    ScreenPass(m_Dither.Name, m_Scratch.Color);
    ++m_FramePasses;
    return true;
}
