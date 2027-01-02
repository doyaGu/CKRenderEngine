#include "CKGLState.h"

constexpr GLenum CKGLState::Features[];
constexpr GLenum CKGLState::PixelStore[];

void CKGLState::Save(const CKGLFunctions &gl)
{
    gl.GetIntegerv(GL_CURRENT_PROGRAM, &Program);
    gl.GetIntegerv(GL_VERTEX_ARRAY_BINDING, &VAO);
    gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &DrawFramebuffer);
    gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &ReadFramebuffer);
    gl.GetIntegerv(GL_RENDERBUFFER_BINDING, &Renderbuffer);
    gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &ArrayBuffer);
    gl.GetIntegerv(GL_UNIFORM_BUFFER_BINDING, &UniformBuffer);
    gl.GetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &PixelPackBuffer);
    gl.GetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &PixelUnpackBuffer);
    gl.GetIntegerv(GL_ACTIVE_TEXTURE, &ActiveTexture);
    gl.GetIntegerv(GL_VIEWPORT, Viewport);
    gl.GetIntegerv(GL_SCISSOR_BOX, Scissor);
    gl.GetIntegerv(GL_POLYGON_MODE, Polygon);
    gl.GetIntegerv(GL_FRONT_FACE, &Front);
    gl.GetIntegerv(GL_CULL_FACE_MODE, &Cull);
    gl.GetIntegerv(GL_PROVOKING_VERTEX, &Provoking);
    gl.GetIntegerv(GL_DEPTH_FUNC, &DepthFunc);
    gl.GetIntegerv(GL_BLEND_SRC_RGB, &SourceRGB);
    gl.GetIntegerv(GL_BLEND_DST_RGB, &DestRGB);
    gl.GetIntegerv(GL_BLEND_SRC_ALPHA, &SourceAlpha);
    gl.GetIntegerv(GL_BLEND_DST_ALPHA, &DestAlpha);
    gl.GetIntegerv(GL_BLEND_EQUATION_RGB, &BlendRGB);
    gl.GetIntegerv(GL_BLEND_EQUATION_ALPHA, &BlendAlpha);
    gl.GetBooleani_v(GL_COLOR_WRITEMASK, 0, ColorMask);
    Blend = gl.IsEnabledi(GL_BLEND, 0);
    gl.GetBooleanv(GL_DEPTH_WRITEMASK, &DepthMask);
    gl.GetFloatv(GL_DEPTH_RANGE, Range);
    for (unsigned i = 0; i < SDL_arraysize(Features); ++i)
        Enabled[i] = gl.IsEnabled(Features[i]);
    for (unsigned i = 0; i < SDL_arraysize(PixelStore); ++i)
        gl.GetIntegerv(PixelStore[i], &Pixel[i]);
    for (unsigned i = 0; i < 2; ++i) {
        gl.GetIntegerv(i ? GL_STENCIL_BACK_FUNC : GL_STENCIL_FUNC, &StencilFaces[i].Func);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_REF : GL_STENCIL_REF, &StencilFaces[i].Ref);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_VALUE_MASK : GL_STENCIL_VALUE_MASK, &StencilFaces[i].Mask);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_WRITEMASK : GL_STENCIL_WRITEMASK, &StencilFaces[i].Write);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_FAIL : GL_STENCIL_FAIL, &StencilFaces[i].Fail);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_PASS_DEPTH_FAIL : GL_STENCIL_PASS_DEPTH_FAIL,
                       &StencilFaces[i].DepthFail);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_PASS_DEPTH_PASS : GL_STENCIL_PASS_DEPTH_PASS,
                       &StencilFaces[i].Pass);
    }
    for (unsigned i = 0; i < SDL_arraysize(Units); ++i) {
        gl.ActiveTexture(GL_TEXTURE0 + i);
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &Units[i].Texture2D);
        gl.GetIntegerv(GL_TEXTURE_BINDING_3D, &Units[i].Volume);
        gl.GetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &Units[i].Cube);
        gl.GetIntegerv(GL_SAMPLER_BINDING, &Units[i].Sampler);
    }
    for (unsigned i = 0; i < SDL_arraysize(Blocks); ++i) {
        gl.GetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, i, &Blocks[i].Name);
        gl.GetInteger64i_v(GL_UNIFORM_BUFFER_START, i, &Blocks[i].Start);
        gl.GetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, i, &Blocks[i].Size);
    }
}

void CKGLState::Prepare(const CKGLFunctions &gl)
{
    for (GLenum feature : Features)
        gl.Disable(feature);
    gl.SetBlendEnabled(false);
    gl.Enable(GL_MULTISAMPLE);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    for (GLenum param : PixelStore)
        gl.PixelStorei(param, param == GL_PACK_ALIGNMENT || param == GL_UNPACK_ALIGNMENT ? 1 : 0);
    gl.ActiveTexture(GL_TEXTURE0);
    gl.ProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
}

void CKGLState::Restore(const CKGLFunctions &gl) const
{
    gl.UseProgram(Program);
    gl.BindVertexArray(VAO);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, DrawFramebuffer);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, ReadFramebuffer);
    gl.BindRenderbuffer(GL_RENDERBUFFER, Renderbuffer);
    gl.BindBuffer(GL_ARRAY_BUFFER, ArrayBuffer);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, PixelPackBuffer);
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, PixelUnpackBuffer);
    for (unsigned i = 0; i < SDL_arraysize(Blocks); ++i) {
        const auto &block = Blocks[i];
        if (block.Name && block.Size)
            gl.BindBufferRange(GL_UNIFORM_BUFFER, i, block.Name, GLintptr(block.Start),
                               GLsizeiptr(block.Size));
        else
            gl.BindBufferBase(GL_UNIFORM_BUFFER, i, block.Name);
    }
    gl.BindBuffer(GL_UNIFORM_BUFFER, UniformBuffer);
    for (unsigned i = 0; i < SDL_arraysize(Units); ++i) {
        gl.ActiveTexture(GL_TEXTURE0 + i);
        gl.BindTexture(GL_TEXTURE_2D, Units[i].Texture2D);
        gl.BindTexture(GL_TEXTURE_3D, Units[i].Volume);
        gl.BindTexture(GL_TEXTURE_CUBE_MAP, Units[i].Cube);
        gl.BindSampler(i, Units[i].Sampler);
    }
    gl.ActiveTexture(ActiveTexture);
    for (unsigned i = 0; i < SDL_arraysize(PixelStore); ++i)
        gl.PixelStorei(PixelStore[i], Pixel[i]);
    for (unsigned i = 0; i < SDL_arraysize(Features); ++i)
        gl.Toggle(Features[i], Enabled[i]);
    gl.Viewport(Viewport[0], Viewport[1], Viewport[2], Viewport[3]);
    gl.Scissor(Scissor[0], Scissor[1], Scissor[2], Scissor[3]);
    gl.PolygonMode(GL_FRONT_AND_BACK, Polygon[0]);
    gl.FrontFace(Front);
    gl.CullFace(Cull);
    gl.ProvokingVertex(Provoking);
    gl.SetBlendEnabled(Blend);
    gl.ColorMaski(0, ColorMask[0], ColorMask[1], ColorMask[2], ColorMask[3]);
    gl.DepthMask(DepthMask);
    gl.DepthRange(Range[0], Range[1]);
    gl.DepthFunc(DepthFunc);
    gl.SetBlendFactors(SourceRGB, DestRGB, SourceAlpha, DestAlpha);
    gl.SetBlendEquations(BlendRGB, BlendAlpha);
    for (unsigned i = 0; i < 2; ++i) {
        const auto &stencil = StencilFaces[i];
        GLenum face = i ? GL_BACK : GL_FRONT;
        gl.StencilFuncSeparate(face, stencil.Func, stencil.Ref, stencil.Mask);
        gl.StencilMaskSeparate(face, stencil.Write);
        gl.StencilOpSeparate(face, stencil.Fail, stencil.DepthFail, stencil.Pass);
    }
}
