#include "CKGLRasterizerContext.h"
#include "CKVertexLayoutCache.h"
#include "XUtil.h"

#include <cstring>

static GLenum Primitive(unsigned type)
{
    switch (type) {
    case VX_POINTLIST:
        return GL_POINTS;
    case VX_LINELIST:
        return GL_LINES;
    case VX_LINESTRIP:
        return GL_LINE_STRIP;
    case VX_TRIANGLESTRIP:
        return GL_TRIANGLE_STRIP;
    case VX_TRIANGLEFAN:
        return GL_TRIANGLE_FAN;
    default:
        return GL_TRIANGLES;
    }
}

static GLenum AttributeType(CK_VERTEX_ATTRIB_TYPE type)
{
    switch (type) {
    case CKRST_ATTRIBTYPE_UINT8:
        return GL_UNSIGNED_BYTE;
    case CKRST_ATTRIBTYPE_INT8:
        return GL_BYTE;
    case CKRST_ATTRIBTYPE_UINT16:
        return GL_UNSIGNED_SHORT;
    case CKRST_ATTRIBTYPE_INT16:
        return GL_SHORT;
    case CKRST_ATTRIBTYPE_HALF:
        return GL_HALF_FLOAT;
    default:
        return GL_FLOAT;
    }
}

static GLenum Compare(unsigned code)
{
    return code >= VXCMP_NEVER && code <= VXCMP_ALWAYS ? GL_NEVER + code - 1 : GL_ALWAYS;
}

static GLenum StencilOp(unsigned code)
{
    constexpr GLenum modes[] = {GL_KEEP, GL_KEEP,   GL_ZERO,      GL_REPLACE,  GL_INCR,
                                GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return code < SDL_arraysize(modes) ? modes[code] : GL_KEEP;
}

static GLenum Factor(unsigned code)
{
    constexpr GLenum modes[] = {GL_ONE,
                                GL_ZERO,
                                GL_ONE,
                                GL_SRC_COLOR,
                                GL_ONE_MINUS_SRC_COLOR,
                                GL_SRC_ALPHA,
                                GL_ONE_MINUS_SRC_ALPHA,
                                GL_DST_ALPHA,
                                GL_ONE_MINUS_DST_ALPHA,
                                GL_DST_COLOR,
                                GL_ONE_MINUS_DST_COLOR,
                                GL_SRC_ALPHA_SATURATE};
    return code < SDL_arraysize(modes) ? modes[code] : GL_ONE;
}

static GLenum Equation(unsigned code)
{
    constexpr GLenum modes[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT,
                                GL_MIN,      GL_MAX};
    return code < SDL_arraysize(modes) ? modes[code] : GL_FUNC_ADD;
}

void CKGLRasterizerContext::ApplyPipeline(const CKFFPipelineState &pipeline)
{
    if (m_Bound.ValidPipeline && !std::memcmp(&m_Bound.Pipeline, &pipeline, sizeof(pipeline)))
        return;
    const uint32_t lo = pipeline.State.Lo, mid = pipeline.State.Mid, hi = pipeline.State.Hi;
    const unsigned cull = (lo >> 10) & 3, fill = (lo >> 12) & 3;
    m_GL.Toggle(GL_CULL_FACE, cull != 0);
    m_GL.CullFace(cull == 1 ? GL_FRONT : GL_BACK);
    m_GL.FrontFace(hi & CKRST_STATE_FRONT_CCW ? GL_CCW : GL_CW);
    m_GL.PolygonMode(GL_FRONT_AND_BACK, fill == 1 ? GL_LINE : GL_FILL);
    m_GL.Toggle(GL_DEPTH_CLAMP, !pipeline.DepthClipEnabled);
    m_GL.Toggle(GL_SAMPLE_ALPHA_TO_COVERAGE, (lo & CKRST_STATE_ALPHA_COVERAGE) != 0);
    m_GL.Toggle(GL_DEPTH_TEST, (lo & CKRST_STATE_DEPTH_TEST) != 0);
    m_GL.DepthMask((lo & CKRST_STATE_DEPTH_WRITE) != 0);
    m_GL.DepthFunc(Compare((lo >> 6) & 15));
    m_GL.Toggle(GL_STENCIL_TEST, (mid & CKRST_STENCIL_ENABLE) != 0);
    constexpr GLenum faces[] = {GL_FRONT, GL_BACK};
    for (GLenum face : faces) {
        const auto ops = face == GL_BACK && (hi & 0xffff) ? hi : mid >> 10;
        m_GL.StencilFuncSeparate(face, Compare(ops & 15), pipeline.StencilRef, pipeline.StencilReadMask);
        m_GL.StencilMaskSeparate(face, pipeline.StencilWriteMask);
        m_GL.StencilOpSeparate(face, StencilOp((ops >> 4) & 15), StencilOp((ops >> 8) & 15),
                               StencilOp((ops >> 12) & 15));
    }
    m_GL.ColorMaski(0, lo & 1, !!(lo & 2), !!(lo & 4), (lo & 8) && m_ActiveTarget);
    const unsigned src = (lo >> 16) & 15, dst = (lo >> 20) & 15;
    const unsigned srcA = (lo >> 24) & 15, dstA = lo >> 28;
    m_GL.SetBlendEnabled(src != 0);
    m_GL.SetBlendFactors(Factor(src), Factor(dst), Factor(srcA ? srcA : src), Factor(srcA ? dstA : dst));
    const unsigned eq = mid & 7, eqA = (mid >> 3) & 7;
    m_GL.SetBlendEquations(Equation(eq), Equation(eqA ? eqA : eq));
    m_GL.Toggle(GL_SCISSOR_TEST, pipeline.ScissorEnabled);
    if (pipeline.ScissorEnabled)
        Scissor(pipeline.Scissor);
    m_Bound.Pipeline = pipeline;
    m_Bound.ValidPipeline = true;
}

bool CKGLRasterizerContext::WaitForPage(CKGLUploadPage &page, bool block)
{
    if (!page.Fence)
        return true;
    // Poll for retirement. Only block when reusing the oldest of three pages.
    GLenum status;
    do {
        status =
            m_GL.ClientWaitSync(page.Fence, block ? GL_SYNC_FLUSH_COMMANDS_BIT : 0, block ? 1000000 : 0);
    } while (block && status == GL_TIMEOUT_EXPIRED);
    if (status == GL_TIMEOUT_EXPIRED)
        return true;
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
        m_DeviceLost = true;
        return SDL_SetError("OpenGL frame fence wait failed (0x%x)", status);
    }
    m_Completed = XMax(m_Completed, page.Submission);
    m_GL.DeleteSync(page.Fence);
    page.Fence = nullptr;
    return true;
}

CKQWORD CKGLRasterizerContext::GetCompletedSubmitId()
{
    for (auto &page : m_UploadPages)
        if (!WaitForPage(page, false))
            break;
    return m_Completed;
}

CKGLUploadPage *CKGLRasterizerContext::PageForDraw()
{
    auto &page = m_UploadPages[m_Submitted % SDL_arraysize(m_UploadPages)];
    if (page.Submission) {
        if (!WaitForPage(page, true))
            return nullptr;
        page.Submission = 0;
        page.Constants.Used = page.Vertices.Used = page.Indices.Used = 0;
    }
    return &page;
}

size_t CKGLRasterizerContext::Upload(CKGLUploadStream &stream, const void *data, size_t size, size_t align)
{
    if (!stream.Name)
        m_GL.GenBuffers(1, &stream.Name);
    m_GL.BindBuffer(GL_ARRAY_BUFFER, stream.Name);
    size_t offset = (stream.Used + align - 1) / align * align;
    if (offset + size > stream.Capacity) {
        stream.Capacity = XMax<size_t>(256 * 1024, stream.Capacity * 2, size);
        m_GL.BufferData(GL_ARRAY_BUFFER, stream.Capacity, nullptr, GL_STREAM_DRAW);
        offset = 0;
    }
    m_GL.BufferSubData(GL_ARRAY_BUFFER, offset, size, data);
    stream.Used = offset + size;
    return offset;
}

bool CKGLRasterizerContext::PrepareGeometry(const CKFFDraw &draw, size_t &indexOffset)
{
    auto *page = PageForDraw();
    if (!page)
        return false;
    auto &vao = m_VertexArrays[draw.VertexFormat];
    const bool create = !vao.Name;
    if (create) {
        if (!CKFFVertexLayout::BuildLayout(draw.VertexFormat, vao.Elements, SDL_arraysize(vao.Elements),
                                           vao.Layout))
            return false;
        m_GL.GenVertexArrays(1, &vao.Name);
        if (!vao.Name)
            return false;
    }
    if (m_Bound.VAO != vao.Name) {
        m_GL.BindVertexArray(vao.Name);
        m_Bound.VAO = vao.Name;
    }
    const auto &layout = vao.Layout;
    if (create) {
        unsigned mask = 0;
        for (unsigned i = 0; i < layout.ElementCount; ++i) {
            unsigned loc = vao.Elements[i].Attrib;
            if (loc >= CKRST_ATTRIB_INDICES)
                loc -= 2;
            if (loc >= 16)
                return false;
            mask |= 1u << loc;
        }
        m_GL.BindBuffer(GL_ARRAY_BUFFER, m_Defaults);
        for (unsigned i = 0; i < 16; ++i) {
            m_GL.EnableVertexAttribArray(i);
            if (mask & (1u << i))
                continue;
            const auto ptr = reinterpret_cast<const void *>(uintptr_t(i * 16));
            m_GL.VertexAttribDivisor(i, 1);
            if (i == 6)
                m_GL.VertexAttribIPointer(i, 4, GL_UNSIGNED_INT, 0, ptr);
            else
                m_GL.VertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 0, ptr);
        }
    }
    size_t offset = 0;
    GLuint vertexBuffer;
    if (draw.Vertices) {
        if (draw.VertexStride != layout.Stride)
            return false;
        offset = Upload(page->Vertices, draw.Vertices, size_t(draw.VertexCount) * layout.Stride, 4);
        vertexBuffer = page->Vertices.Name;
    } else {
        const auto it = m_Buffers.Find(draw.VertexBuffer);
        if (it == m_Buffers.End())
            return false;
        vertexBuffer = *it;
    }
    if (vao.VertexBuffer != vertexBuffer || vao.Offset != offset) {
        if (!draw.Vertices)
            m_GL.BindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
        for (unsigned i = 0; i < layout.ElementCount; ++i) {
            const auto &element = vao.Elements[i];
            unsigned loc = element.Attrib;
            if (loc >= CKRST_ATTRIB_INDICES)
                loc -= 2;
            const auto ptr = reinterpret_cast<const void *>(offset + element.Offset);
            if (element.AsInt)
                m_GL.VertexAttribIPointer(loc, element.Count, AttributeType(element.Type), layout.Stride,
                                          ptr);
            else
                m_GL.VertexAttribPointer(loc, element.Count, AttributeType(element.Type),
                                         element.Normalized, layout.Stride, ptr);
        }
        vao.VertexBuffer = vertexBuffer;
        vao.Offset = offset;
    }
    const unsigned bytes = draw.Index32 ? 4 : 2;
    GLuint indexBuffer = 0;
    if (draw.Indices) {
        indexOffset = Upload(page->Indices, draw.Indices, size_t(draw.IndexCount) * bytes, bytes);
        indexBuffer = page->Indices.Name;
    } else if (draw.IndexBuffer) {
        const auto it = m_Buffers.Find(draw.IndexBuffer);
        if (it == m_Buffers.End())
            return false;
        indexOffset = size_t(draw.StartIndex) * bytes;
        indexBuffer = *it;
    }
    if (indexBuffer && indexBuffer != vao.IndexBuffer) {
        m_GL.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, indexBuffer);
        vao.IndexBuffer = indexBuffer;
    }
    return true;
}

bool CKGLRasterizerContext::Draw(const CKFFDraw &draw)
{
    if (!draw.ProgramContext || !draw.Textures || !draw.Constants)
        return false;
    const auto &key = draw.ProgramContext->ShaderKey;
    const bool clip = key.VS.GetVertexClipping();
    const bool shaderLineClip = m_AppleSoftwareRenderer && (draw.VertexFormat & CKFF_VF_LINEPATTERN) &&
                                (draw.VertexFormat & CKFF_VF_EDGEANTIALIAS);
    const unsigned fill = (draw.Pipeline.State.Lo >> 12) & 3;
    const GLenum mode = fill == 2 ? GL_POINTS : Primitive((draw.Pipeline.State.Mid >> 6) & 7);
    const bool positionT = key.VS.GetHasPositionT();
    const bool shaderTriangleClip =
        m_AppleSoftwareRenderer && !positionT && fill != 1 && mode == GL_TRIANGLES;
    const bool shaderScissor = shaderLineClip || (shaderTriangleClip && draw.Pipeline.ScissorEnabled);
    auto *program = SelectProgram(positionT, clip, *draw.Textures, &key, shaderScissor, shaderTriangleClip);
    if (!program)
        return false;
    BindProgram(program->Name);
    if (m_Bound.Clips != int(clip)) {
        for (int i = 0; i < 6; ++i)
            m_GL.Toggle(GL_CLIP_DISTANCE0 + i, clip);
        m_Bound.Clips = clip;
    }
    if (!BindConstants(*program, *draw.Constants))
        return false;
    const auto format = key.FS.ColorTargetFormat;
    CKFFPipelineState pipeline = draw.Pipeline;
    if (shaderScissor)
        pipeline.ScissorEnabled = false;
    ApplyPipeline(pipeline);
    ApplyTextures(*program, *draw.Textures);
    size_t indexOffset = 0;
    if (!PrepareGeometry(draw, indexOffset))
        return false;
    const auto &viewport = m_FFP.GetViewport();
    if (m_Bound.MinDepth != viewport.ViewZMin || m_Bound.MaxDepth != viewport.ViewZMax) {
        m_GL.DepthRange(viewport.ViewZMin, viewport.ViewZMax);
        m_Bound.MinDepth = viewport.ViewZMin;
        m_Bound.MaxDepth = viewport.ViewZMax;
    }
    const auto applyShaderScissor = [&](const CKRECT &rect) {
        const int height = CurrentSurface().Height;
        m_GL.Uniform4f(program->Scissor, float(rect.left), float(height - rect.bottom), float(rect.right),
                       float(height - rect.top));
    };
    // The software driver's scissor can drop clipped triangles. Discard
    // fragments outside the same rectangle after clipping in GLSL.
    if (shaderScissor && !shaderLineClip)
        applyShaderScissor(draw.Pipeline.Scissor);
    if (m_SupportsLabels && draw.Marker)
        m_GL.PushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0, -1, draw.Marker);
    if (draw.VertexFormat & CKFF_VF_LINEPATTERN) {
        const bool expandedLine = (draw.VertexFormat & CKFF_VF_EDGEANTIALIAS) != 0;
        const GLenum indexType = draw.Index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
        const size_t indexSize = draw.Index32 ? sizeof(CKDWORD) : sizeof(CKWORD);
        // The Apple Software Renderer can drop an entire span when its
        // scissor intersects an expanded line. Clip the same pixels in GLSL.
        m_GL.Toggle(GL_SCISSOR_TEST, !shaderScissor);
        for (unsigned i = 0; i < draw.LinePatternSpanCount; ++i) {
            const auto &span = draw.LinePatternSpans[i];
            CKRECT rect = span.Scissor;
            if (draw.Pipeline.ScissorEnabled) {
                rect.left = XMax(rect.left, draw.Pipeline.Scissor.left);
                rect.right = XMin(rect.right, draw.Pipeline.Scissor.right);
                rect.top = XMax(rect.top, draw.Pipeline.Scissor.top);
                rect.bottom = XMin(rect.bottom, draw.Pipeline.Scissor.bottom);
            }
            if (rect.left >= rect.right || rect.top >= rect.bottom)
                continue;
            if (shaderScissor) {
                applyShaderScissor(rect);
            } else {
                Scissor(rect);
            }
            if (expandedLine) {
                // Each span references one expanded quad. Draw its original
                // triangle indices, just as for an unpatterned AA line.
                const size_t offset = indexOffset + (span.FirstVertex / 4u) * 6u * indexSize;
                m_GL.DrawElementsBaseVertex(GL_TRIANGLES, 6, indexType,
                                            reinterpret_cast<const void *>(offset), draw.StartVertex);
            } else {
                m_GL.DrawArrays(GL_LINES, span.FirstVertex, 2);
            }
        }
        m_Bound.ValidPipeline = false;
    } else if (draw.IndexCount) {
        m_GL.DrawElementsBaseVertex(mode, draw.IndexCount,
                                    draw.Index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                    reinterpret_cast<const void *>(indexOffset), draw.StartVertex);
    } else {
        m_GL.DrawArrays(mode, draw.StartVertex, draw.VertexCount);
    }
    if (m_SupportsLabels && draw.Marker)
        m_GL.PopDebugGroup();
    CurrentSurface().Dirty = true;
    if (format && !Quantize(CKFFColorTargetFormat(format), key.FS.DitherEnable, draw.Pipeline.State.Lo))
        return false;
    return !m_DebugEnabled || Check("draw");
}
