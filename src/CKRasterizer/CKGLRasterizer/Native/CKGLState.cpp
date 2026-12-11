#include "CKGLState.h"
#include <iterator>

void CKGLState::Save(const CKGLFunctions &gl)
{
    gl.GetIntegerv(GL_CURRENT_PROGRAM, &program);
    gl.GetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    gl.GetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    gl.GetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
    gl.GetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
    gl.GetIntegerv(GL_ARRAY_BUFFER_BINDING, &array);
    gl.GetIntegerv(GL_UNIFORM_BUFFER_BINDING, &uniform);
    gl.GetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack);
    gl.GetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
    gl.GetIntegerv(GL_ACTIVE_TEXTURE, &active);
    gl.GetIntegerv(GL_VIEWPORT, viewport);
    gl.GetIntegerv(GL_SCISSOR_BOX, scissor);
    gl.GetIntegerv(GL_POLYGON_MODE, polygon);
    gl.GetIntegerv(GL_FRONT_FACE, &front);
    gl.GetIntegerv(GL_CULL_FACE_MODE, &cull);
    gl.GetIntegerv(GL_PROVOKING_VERTEX, &provoking);
    gl.GetIntegerv(GL_DEPTH_FUNC, &depthFunc);
    gl.GetIntegerv(GL_BLEND_SRC_RGB, &sourceRGB);
    gl.GetIntegerv(GL_BLEND_DST_RGB, &destRGB);
    gl.GetIntegerv(GL_BLEND_SRC_ALPHA, &sourceAlpha);
    gl.GetIntegerv(GL_BLEND_DST_ALPHA, &destAlpha);
    gl.GetIntegerv(GL_BLEND_EQUATION_RGB, &blendRGB);
    gl.GetIntegerv(GL_BLEND_EQUATION_ALPHA, &blendAlpha);
    gl.GetBooleani_v(GL_COLOR_WRITEMASK, 0, color);
    blend = gl.IsEnabledi(GL_BLEND, 0);
    gl.GetBooleanv(GL_DEPTH_WRITEMASK, &depth);
    gl.GetFloatv(GL_DEPTH_RANGE, range);
    for (unsigned i = 0; i < std::size(Features); ++i)
        enabled[i] = gl.IsEnabled(Features[i]);
    for (unsigned i = 0; i < std::size(PixelStore); ++i)
        gl.GetIntegerv(PixelStore[i], &pixel[i]);
    for (unsigned i = 0; i < 2; ++i) {
        gl.GetIntegerv(i ? GL_STENCIL_BACK_FUNC : GL_STENCIL_FUNC, &stencil[i].func);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_REF : GL_STENCIL_REF, &stencil[i].ref);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_VALUE_MASK : GL_STENCIL_VALUE_MASK, &stencil[i].mask);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_WRITEMASK : GL_STENCIL_WRITEMASK, &stencil[i].write);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_FAIL : GL_STENCIL_FAIL, &stencil[i].fail);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_PASS_DEPTH_FAIL : GL_STENCIL_PASS_DEPTH_FAIL, &stencil[i].zfail);
        gl.GetIntegerv(i ? GL_STENCIL_BACK_PASS_DEPTH_PASS : GL_STENCIL_PASS_DEPTH_PASS, &stencil[i].pass);
    }
    for (unsigned i = 0; i < std::size(units); ++i) {
        gl.ActiveTexture(GL_TEXTURE0 + i);
        gl.GetIntegerv(GL_TEXTURE_BINDING_2D, &units[i].two);
        gl.GetIntegerv(GL_TEXTURE_BINDING_3D, &units[i].volume);
        gl.GetIntegerv(GL_TEXTURE_BINDING_CUBE_MAP, &units[i].cube);
        gl.GetIntegerv(GL_SAMPLER_BINDING, &units[i].sampler);
    }
    for (unsigned i = 0; i < std::size(blocks); ++i) {
        gl.GetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, i, &blocks[i].name);
        gl.GetInteger64i_v(GL_UNIFORM_BUFFER_START, i, &blocks[i].start);
        gl.GetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, i, &blocks[i].size);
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
    gl.UseProgram(program);
    gl.BindVertexArray(vao);
    gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, read);
    gl.BindRenderbuffer(GL_RENDERBUFFER, renderbuffer);
    gl.BindBuffer(GL_ARRAY_BUFFER, array);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack);
    for (unsigned i = 0; i < std::size(blocks); ++i) {
        const auto &block = blocks[i];
        if (block.name && block.size)
            gl.BindBufferRange(GL_UNIFORM_BUFFER, i, block.name, block.start, block.size);
        else
            gl.BindBufferBase(GL_UNIFORM_BUFFER, i, block.name);
    }
    gl.BindBuffer(GL_UNIFORM_BUFFER, uniform);
    for (unsigned i = 0; i < std::size(units); ++i) {
        gl.ActiveTexture(GL_TEXTURE0 + i);
        gl.BindTexture(GL_TEXTURE_2D, units[i].two);
        gl.BindTexture(GL_TEXTURE_3D, units[i].volume);
        gl.BindTexture(GL_TEXTURE_CUBE_MAP, units[i].cube);
        gl.BindSampler(i, units[i].sampler);
    }
    gl.ActiveTexture(active);
    for (unsigned i = 0; i < std::size(PixelStore); ++i)
        gl.PixelStorei(PixelStore[i], pixel[i]);
    for (unsigned i = 0; i < std::size(Features); ++i)
        gl.Toggle(Features[i], enabled[i]);
    gl.Viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    gl.Scissor(scissor[0], scissor[1], scissor[2], scissor[3]);
    gl.PolygonMode(GL_FRONT_AND_BACK, polygon[0]);
    gl.FrontFace(front);
    gl.CullFace(cull);
    gl.ProvokingVertex(provoking);
    gl.SetBlendEnabled(blend);
    gl.ColorMaski(0, color[0], color[1], color[2], color[3]);
    gl.DepthMask(depth);
    gl.DepthRange(range[0], range[1]);
    gl.DepthFunc(depthFunc);
    gl.SetBlendFactors(sourceRGB, destRGB, sourceAlpha, destAlpha);
    gl.SetBlendEquations(blendRGB, blendAlpha);
    for (unsigned i = 0; i < 2; ++i) {
        const auto &s = stencil[i];
        GLenum face = i ? GL_BACK : GL_FRONT;
        gl.StencilFuncSeparate(face, s.func, s.ref, s.mask);
        gl.StencilMaskSeparate(face, s.write);
        gl.StencilOpSeparate(face, s.fail, s.zfail, s.pass);
    }
}
