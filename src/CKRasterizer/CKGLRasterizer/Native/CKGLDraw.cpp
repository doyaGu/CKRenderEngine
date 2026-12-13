#include "CKGLRasterizerContext.h"
#include "CKVertexLayoutCache.h"
#include <algorithm>
#include <cstring>

bool CKGLRasterizerContext::ValidatePrimitive(VXPRIMITIVETYPE Type, int ElementCount)
{
    if (!CKFFValidatePrimitive(Type, ElementCount)) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

bool CKGLRasterizerContext::CheckDeviceForDraw()
{
    if (!m_Created || m_ShuttingDown)
        return FALSE;
    if (GetDeviceStatus() != CK_OK) {
        Diag(CKRST_DIAG_REJECT_DEVICE_LOST);
        return FALSE;
    }
    return TRUE;
}

void CKGLRasterizerContext::CountDraw(VXPRIMITIVETYPE Type, int ElementCount)
{
    CKFFCountDraw(m_FrameDrawCalls, m_FramePrimitives, Type, ElementCount);
}

// Fixed-function draw failures: invalid values are the caller's fault, the
// rest is the backend (program creation / refused draw). Approximated states are
// counted through the APPROX_* / IGNORE_* diagnostics after a successful draw.
CKRST_DIAGNOSTIC CKGLRasterizerContext::DrawRejectDiagnostic() const
{
    return CKFFDrawRejectDiagnostic(m_FFP);
}

void CKGLRasterizerContext::RecordDrawApproximations()
{
    CKFFRecordDrawApproximations(
        m_Stats, m_FFP.GetLastDrawApproximationMask());
}

CKBOOL CKGLRasterizerContext::DrawPrimitive(VXPRIMITIVETYPE Type, CKWORD *Indices, int IndexCount, VxDrawPrimitiveData *Data)
{
    if (!CheckDeviceForDraw())
        return FALSE;
    if (!Data || Data->VertexCount <= 0) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    const int elementCount = Indices ? IndexCount : Data->VertexCount;
    if (!ValidatePrimitive(Type, elementCount))
        return FALSE;
    Access access(*this);
    if (!access || !EnsureDrawPass())
        return FALSE;
    const CKBOOL marker = m_Marker.Length() > 0;
    if (marker)
        m_FFP.SetDrawMarker(m_Marker.Str());
    CKBOOL drawn = m_FFP.PreparePrimitive(Type, Indices, elementCount, Data);
    if (drawn)
        drawn = SubmitPreparedDraw();
    if (marker) {
        m_FFP.SetDrawMarker(NULL);
        m_Marker = "";
    }
    if (!drawn) {
        Diag(DrawRejectDiagnostic());
        return FALSE;
    }
    RecordDrawApproximations();
    CountDraw(Type, elementCount);
    return TRUE;
}

CKBOOL CKGLRasterizerContext::SubmitVertexBuffer(VXPRIMITIVETYPE Type, CKDWORD VBHandle,
                                               const VertexBufferData &VB, CKDWORD IBHandle,
                                               CKDWORD BaseVertex, CKDWORD VertexCount, CKDWORD StartIndex,
                                               CKDWORD IndexCount, const CKWORD *Indices)
{
    Access access(*this);
    if (!access || !EnsureDrawPass())
        return FALSE;
    const CKBOOL marker = m_Marker.Length() > 0;
    if (marker)
        m_FFP.SetDrawMarker(m_Marker.Str());
    const CKDWORD vertexLayout = VB.FormatFlags | 1u;
    CKBOOL drawn = m_FFP.PrepareVertexBuffer(Type, VBHandle, IBHandle, BaseVertex, VertexCount, StartIndex,
                                             IndexCount, VB.Desc.m_VertexFormat, VB.FormatFlags,
                                             vertexLayout, Indices);
    if (drawn)
        drawn = SubmitPreparedDraw();
    if (marker) {
        m_FFP.SetDrawMarker(NULL);
        m_Marker = "";
    }
    if (!drawn) {
        Diag(DrawRejectDiagnostic());
        return FALSE;
    }
    RecordDrawApproximations();
    CountDraw(Type, (IBHandle || Indices) ? (int)IndexCount : (int)VertexCount);
    return TRUE;
}

CKBOOL CKGLRasterizerContext::DrawPrimitiveVB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount,
                                            CKWORD *Indices, int IndexCount)
{
    if (!CheckDeviceForDraw())
        return FALSE;
    const VertexBufferData *vb = m_PublicResources.FindVertexBuffer(VB);
    if (!vb) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    if (VertexCount == 0 || StartVertex >= vb->Desc.m_MaxVertexCount ||
        VertexCount > vb->Desc.m_MaxVertexCount - StartVertex || vb->Locked) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (m_FFP.NeedsVertexBufferWrap(vb->Layout.TexcoordCount) ||
        m_FFP.NeedsVertexBufferBlendValidation(vb->FormatFlags) ||
        m_FFP.NeedsVertexBufferLinePattern(Type) ||
        m_FFP.NeedsVertexBufferEdgeAntialias(Type) ||
        m_FFP.NeedsVertexBufferPointFillExpansion(Type, vb->Desc.m_VertexFormat) ||
        (Type == VX_POINTLIST &&
         m_FFP.NeedsVertexBufferPointExpansion(vb->Desc.m_VertexFormat))) {
        VxDrawPrimitiveData data;
        XArray<CKBYTE> pointPositions;
        if (Type == VX_POINTLIST)
            vb->SetupPointDrawData(data, StartVertex, VertexCount, pointPositions);
        else
            vb->SetupDrawData(data, StartVertex, VertexCount);
        for (int stage = 0; stage < vb->Layout.TexcoordCount; ++stage)
            m_FFP.SetTexcoordComponentCount(stage, vb->Layout.TexcoordDims[stage]);
        const CKBOOL result = DrawPrimitive(Type, Indices, IndexCount, &data);
        m_FFP.ResetTexcoordComponentCounts();
        return result;
    }
    if (!Indices) {
        if (!ValidatePrimitive(Type, (int)VertexCount))
            return FALSE;
        if (!SubmitVertexBuffer(Type, VB, *vb, 0,
                                StartVertex, VertexCount, 0, 0))
            return FALSE;
    } else {
        if (!ValidatePrimitive(Type, IndexCount))
            return FALSE;
        // The caller owns these indices only for this call. The fixed-function
        // path copies them into the backend's existing transient index storage.
        if (!SubmitVertexBuffer(Type, VB, *vb, 0, StartVertex,
                                VertexCount, 0, (CKDWORD)IndexCount, Indices))
            return FALSE;
    }
    m_BufferUses.Add(CKRST_BUFFER_VERTEX, VB,
                     StartVertex * vb->NativeStride,
                     VertexCount * vb->NativeStride);
    return TRUE;
}

CKBOOL CKGLRasterizerContext::DrawPrimitiveVBIB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD IB, CKDWORD MinVertexIndex,
                                              CKDWORD VertexCount, CKDWORD StartIndex, int IndexCount)
{
    if (!CheckDeviceForDraw())
        return FALSE;
    const VertexBufferData *vb = m_PublicResources.FindVertexBuffer(VB);
    const IndexBufferData *ib = m_PublicResources.FindIndexBuffer(IB);
    if (!vb || !ib) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    if (!ValidatePrimitive(Type, IndexCount))
        return FALSE;
    if (vb->Locked || ib->Locked || VertexCount == 0 ||
        MinVertexIndex >= vb->Desc.m_MaxVertexCount ||
        VertexCount > vb->Desc.m_MaxVertexCount - MinVertexIndex ||
        StartIndex > ib->Desc.m_MaxIndexCount ||
        (CKDWORD)IndexCount > ib->Desc.m_MaxIndexCount - StartIndex) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (m_FFP.NeedsVertexBufferWrap(vb->Layout.TexcoordCount) ||
        m_FFP.NeedsVertexBufferBlendValidation(vb->FormatFlags) ||
        m_FFP.NeedsVertexBufferLinePattern(Type) ||
        m_FFP.NeedsVertexBufferEdgeAntialias(Type) ||
        m_FFP.NeedsVertexBufferPointFillExpansion(Type, vb->Desc.m_VertexFormat) ||
        (Type == VX_POINTLIST &&
         m_FFP.NeedsVertexBufferPointExpansion(vb->Desc.m_VertexFormat))) {
        VxDrawPrimitiveData data;
        XArray<CKBYTE> pointPositions;
        if (Type == VX_POINTLIST)
            vb->SetupPointDrawData(data, 0, vb->Desc.m_MaxVertexCount,
                                   pointPositions);
        else
            vb->SetupDrawData(data, 0, vb->Desc.m_MaxVertexCount);
        for (int stage = 0; stage < vb->Layout.TexcoordCount; ++stage)
            m_FFP.SetTexcoordComponentCount(stage, vb->Layout.TexcoordDims[stage]);
        const CKBOOL result = DrawPrimitive(
            Type, const_cast<CKWORD *>(ib->DrawIndices(StartIndex)),
            IndexCount, &data);
        m_FFP.ResetTexcoordComponentCounts();
        return result;
    }
    // D3D7 semantics: indices address the whole vertex buffer, MinVertexIndex
    // and VertexCount only describe the range they touch.
    if (!SubmitVertexBuffer(Type, VB, *vb, IB, 0,
                            MinVertexIndex + VertexCount, StartIndex,
                            (CKDWORD)IndexCount))
        return FALSE;
    m_BufferUses.Add(CKRST_BUFFER_VERTEX, VB,
                     MinVertexIndex * vb->NativeStride,
                     VertexCount * vb->NativeStride);
    m_BufferUses.Add(CKRST_BUFFER_INDEX, IB, StartIndex * 2,
                     (CKDWORD)IndexCount * 2);
    return TRUE;
}


namespace {
GLenum Primitive(unsigned type)
{
    switch (type) {
    case VX_POINTLIST: return GL_POINTS;
    case VX_LINELIST: return GL_LINES;
    case VX_LINESTRIP: return GL_LINE_STRIP;
    case VX_TRIANGLESTRIP: return GL_TRIANGLE_STRIP;
    case VX_TRIANGLEFAN: return GL_TRIANGLE_FAN;
    default: return GL_TRIANGLES;
    }
}

GLenum AttributeType(CK_VERTEX_ATTRIB_TYPE type)
{
    switch (type) {
    case CKRST_ATTRIBTYPE_UINT8: return GL_UNSIGNED_BYTE;
    case CKRST_ATTRIBTYPE_INT8: return GL_BYTE;
    case CKRST_ATTRIBTYPE_UINT16: return GL_UNSIGNED_SHORT;
    case CKRST_ATTRIBTYPE_INT16: return GL_SHORT;
    case CKRST_ATTRIBTYPE_HALF: return GL_HALF_FLOAT;
    default: return GL_FLOAT;
    }
}

GLenum Compare(unsigned code)
{
    return code >= VXCMP_NEVER && code <= VXCMP_ALWAYS ? GL_NEVER + code - 1 : GL_ALWAYS;
}

GLenum StencilOp(unsigned code)
{
    constexpr GLenum modes[] = {GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR,
                                GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
    return code < std::size(modes) ? modes[code] : GL_KEEP;
}

GLenum Factor(unsigned code)
{
    constexpr GLenum modes[] = {GL_ONE, GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
        GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA,
        GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE};
    return code < std::size(modes) ? modes[code] : GL_ONE;
}

GLenum Equation(unsigned code)
{
    constexpr GLenum modes[] = {GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT,
                                GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX};
    return code < std::size(modes) ? modes[code] : GL_FUNC_ADD;
}
}

void CKGLRasterizerContext::ApplyPipeline(const CKFFPipelineState &pipeline)
{
    if (bound.validPipeline && !std::memcmp(&bound.pipeline, &pipeline, sizeof(pipeline))) return;
    const auto [lo, mid, hi] = pipeline.State;
    const unsigned cull = (lo >> 10) & 3, fill = (lo >> 12) & 3;
    gl.Toggle(GL_CULL_FACE, cull != 0);
    gl.CullFace(cull == 1 ? GL_FRONT : GL_BACK);
    gl.FrontFace(hi & CKRST_STATE_FRONT_CCW ? GL_CCW : GL_CW);
    gl.PolygonMode(GL_FRONT_AND_BACK, fill == 1 ? GL_LINE : GL_FILL);
    gl.Toggle(GL_DEPTH_CLAMP, !pipeline.DepthClipEnabled);
    gl.Toggle(GL_SAMPLE_ALPHA_TO_COVERAGE, (lo & CKRST_STATE_ALPHA_COVERAGE) != 0);
    gl.Toggle(GL_DEPTH_TEST, (lo & CKRST_STATE_DEPTH_TEST) != 0);
    gl.DepthMask((lo & CKRST_STATE_DEPTH_WRITE) != 0);
    gl.DepthFunc(Compare((lo >> 6) & 15));
    gl.Toggle(GL_STENCIL_TEST, (mid & CKRST_STENCIL_ENABLE) != 0);
    for (GLenum face : {GL_FRONT, GL_BACK}) {
        const auto ops = face == GL_BACK && (hi & 0xffff) ? hi : mid >> 10;
        gl.StencilFuncSeparate(face, Compare(ops & 15), pipeline.StencilRef, pipeline.StencilReadMask);
        gl.StencilMaskSeparate(face, pipeline.StencilWriteMask);
        gl.StencilOpSeparate(face, StencilOp((ops >> 4) & 15), StencilOp((ops >> 8) & 15),
                             StencilOp((ops >> 12) & 15));
    }
    gl.ColorMaski(0, lo & 1, !!(lo & 2), !!(lo & 4), (lo & 8) && target);
    const unsigned src = (lo >> 16) & 15, dst = (lo >> 20) & 15;
    const unsigned srcA = (lo >> 24) & 15, dstA = lo >> 28;
    gl.SetBlendEnabled(src != 0);
    gl.SetBlendFactors(Factor(src), Factor(dst), Factor(srcA ? srcA : src), Factor(srcA ? dstA : dst));
    const unsigned eq = mid & 7, eqA = (mid >> 3) & 7;
    gl.SetBlendEquations(Equation(eq), Equation(eqA ? eqA : eq));
    gl.Toggle(GL_SCISSOR_TEST, pipeline.ScissorEnabled);
    if (pipeline.ScissorEnabled) Scissor(pipeline.Scissor);
    bound.pipeline = pipeline;
    bound.validPipeline = true;
}

bool CKGLRasterizerContext::WaitForPage(Page &page, bool block)
{
    if (!page.fence) return true;
    // Poll for retirement. Only block when reusing the oldest of three pages.
    GLenum status;
    do {
        status = gl.ClientWaitSync(page.fence, block ? GL_SYNC_FLUSH_COMMANDS_BIT : 0, block ? 1000000 : 0);
    } while (block && status == GL_TIMEOUT_EXPIRED);
    if (status == GL_TIMEOUT_EXPIRED) return true;
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
        lost = true;
        return SDL_SetError("OpenGL frame fence wait failed (0x%x)", status);
    }
    completed = std::max(completed, page.submission);
    gl.DeleteSync(page.fence);
    page.fence = nullptr;
    return true;
}

CKQWORD CKGLRasterizerContext::GetCompletedSubmitId()
{
    for (auto &page : pages)
        if (!WaitForPage(page, false)) break;
    return completed;
}

CKGLRasterizerContext::Page *CKGLRasterizerContext::PageForDraw()
{
    auto &page = pages[submitted % std::size(pages)];
    if (page.submission) {
        if (!WaitForPage(page, true)) return nullptr;
        page.submission = 0;
        page.constants.used = page.vertices.used = page.indices.used = 0;
    }
    return &page;
}

size_t CKGLRasterizerContext::Upload(Stream &stream, const void *data, size_t size, size_t align)
{
    if (!stream.name) gl.GenBuffers(1, &stream.name);
    gl.BindBuffer(GL_ARRAY_BUFFER, stream.name);
    size_t offset = (stream.used + align - 1) / align * align;
    if (offset + size > stream.capacity) {
        stream.capacity = std::max<size_t>({256 * 1024, stream.capacity * 2, size});
        gl.BufferData(GL_ARRAY_BUFFER, stream.capacity, nullptr, GL_STREAM_DRAW);
        offset = 0;
    }
    gl.BufferSubData(GL_ARRAY_BUFFER, offset, size, data);
    stream.used = offset + size;
    return offset;
}

bool CKGLRasterizerContext::PrepareGeometry(const CKFFDraw &draw, size_t &indexOffset)
{
    auto *page = PageForDraw();
    if (!page) return false;
    auto &vao = vaos[draw.VertexFormat];
    const bool create = !vao.name;
    if (create) {
        if (!CKFFVertexLayout::BuildLayout(draw.VertexFormat, vao.elements, std::size(vao.elements), vao.layout))
            return false;
        gl.GenVertexArrays(1, &vao.name);
        if (!vao.name) return false;
    }
    if (bound.vao != vao.name) {
        gl.BindVertexArray(vao.name);
        bound.vao = vao.name;
    }
    const auto &layout = vao.layout;
    if (create) {
        unsigned mask = 0;
        for (unsigned i = 0; i < layout.ElementCount; ++i) {
            unsigned loc = vao.elements[i].Attrib;
            if (loc >= CKRST_ATTRIB_INDICES) loc -= 2;
            if (loc >= 16) return false;
            mask |= 1u << loc;
        }
        gl.BindBuffer(GL_ARRAY_BUFFER, defaults);
        for (unsigned i = 0; i < 16; ++i) {
            gl.EnableVertexAttribArray(i);
            if (mask & (1u << i)) continue;
            const auto ptr = reinterpret_cast<const void *>(uintptr_t(i * 16));
            gl.VertexAttribDivisor(i, 1);
            if (i == 6) gl.VertexAttribIPointer(i, 4, GL_UNSIGNED_INT, 0, ptr);
            else gl.VertexAttribPointer(i, 4, GL_FLOAT, GL_FALSE, 0, ptr);
        }
    }
    size_t offset = 0;
    GLuint vertexBuffer;
    if (draw.Vertices) {
        if (draw.VertexStride != layout.Stride) return false;
        offset = Upload(page->vertices, draw.Vertices, size_t(draw.VertexCount) * layout.Stride, 4);
        vertexBuffer = page->vertices.name;
    } else {
        const auto it = buffers.find(draw.VertexBuffer);
        if (it == buffers.end()) return false;
        vertexBuffer = it->second;
    }
    if (vao.vertexBuffer != vertexBuffer || vao.offset != offset) {
        if (!draw.Vertices) gl.BindBuffer(GL_ARRAY_BUFFER, vertexBuffer);
        for (unsigned i = 0; i < layout.ElementCount; ++i) {
            const auto &e = vao.elements[i];
            unsigned loc = e.Attrib;
            if (loc >= CKRST_ATTRIB_INDICES) loc -= 2;
            const auto ptr = reinterpret_cast<const void *>(offset + e.Offset);
            if (e.AsInt)
                gl.VertexAttribIPointer(loc, e.Count, AttributeType(e.Type), layout.Stride, ptr);
            else
                gl.VertexAttribPointer(loc, e.Count, AttributeType(e.Type), e.Normalized, layout.Stride, ptr);
        }
        vao.vertexBuffer = vertexBuffer;
        vao.offset = offset;
    }
    const unsigned bytes = draw.Index32 ? 4 : 2;
    GLuint indexBuffer = 0;
    if (draw.Indices) {
        indexOffset = Upload(page->indices, draw.Indices, size_t(draw.IndexCount) * bytes, bytes);
        indexBuffer = page->indices.name;
    } else if (draw.IndexBuffer) {
        const auto it = buffers.find(draw.IndexBuffer);
        if (it == buffers.end()) return false;
        indexOffset = size_t(draw.StartIndex) * bytes;
        indexBuffer = it->second;
    }
    if (indexBuffer && indexBuffer != vao.indexBuffer) {
        gl.BindBuffer(GL_ELEMENT_ARRAY_BUFFER, indexBuffer);
        vao.indexBuffer = indexBuffer;
    }
    return true;
}

bool CKGLRasterizerContext::Draw(const CKFFDraw &draw)
{
    if (!draw.ProgramContext || !draw.Textures || !draw.Constants) return false;
    const auto &key = draw.ProgramContext->ShaderKey;
    const bool clip = key.VS.GetVertexClipping();
    const bool shaderLineClip = appleSoftwareRenderer && (draw.VertexFormat & CKFF_VF_LINEPATTERN) &&
                                (draw.VertexFormat & CKFF_VF_EDGEANTIALIAS);
    const unsigned fill = (draw.Pipeline.State.Lo >> 12) & 3;
    const GLenum mode = fill == 2 ? GL_POINTS : Primitive((draw.Pipeline.State.Mid >> 6) & 7);
    const bool positionT = key.VS.GetHasPositionT();
    const bool shaderTriangleClip = appleSoftwareRenderer && !positionT && fill != 1 && mode == GL_TRIANGLES;
    const bool shaderScissor = shaderLineClip || (shaderTriangleClip && draw.Pipeline.ScissorEnabled);
    auto *program = SelectProgram(positionT, clip, *draw.Textures, &key,
                                  shaderScissor, shaderTriangleClip);
    if (!program) return false;
    BindProgram(program->name);
    if (bound.clips != int(clip)) {
        for (int i = 0; i < 6; ++i) gl.Toggle(GL_CLIP_DISTANCE0 + i, clip);
        bound.clips = clip;
    }
    if (!BindConstants(*program, *draw.Constants)) return false;
    const auto format = key.FS.ColorTargetFormat;
    CKFFPipelineState pipeline = draw.Pipeline;
    if (shaderScissor) pipeline.ScissorEnabled = false;
    ApplyPipeline(pipeline);
    ApplyTextures(*program, *draw.Textures);
    size_t indexOffset = 0;
    if (!PrepareGeometry(draw, indexOffset)) return false;
    const auto &viewport = m_FFP.GetViewport();
    gl.DepthRange(viewport.ViewZMin, viewport.ViewZMax);
    const auto applyShaderScissor = [&](const CKRECT &rect) {
        const int height = Current().height;
        gl.Uniform4f(program->scissor, float(rect.left), float(height - rect.bottom),
                     float(rect.right), float(height - rect.top));
    };
    // The software driver's scissor can drop clipped triangles. Discard
    // fragments outside the same rectangle after clipping in GLSL.
    if (shaderScissor && !shaderLineClip) applyShaderScissor(draw.Pipeline.Scissor);
    if (labels && draw.Marker) gl.PushDebugGroup(GL_DEBUG_SOURCE_APPLICATION, 0, -1, draw.Marker);
    if (draw.VertexFormat & CKFF_VF_LINEPATTERN) {
        const bool expandedLine = (draw.VertexFormat & CKFF_VF_EDGEANTIALIAS) != 0;
        const GLenum indexType = draw.Index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
        const size_t indexSize = draw.Index32 ? sizeof(CKDWORD) : sizeof(CKWORD);
        // The Apple Software Renderer can drop an entire span when its
        // scissor intersects an expanded line. Clip the same pixels in GLSL.
        gl.Toggle(GL_SCISSOR_TEST, !shaderScissor);
        for (unsigned i = 0; i < draw.LinePatternSpanCount; ++i) {
            const auto &span = draw.LinePatternSpans[i];
            CKRECT rect = span.Scissor;
            if (draw.Pipeline.ScissorEnabled) {
                rect.left = std::max(rect.left, draw.Pipeline.Scissor.left);
                rect.right = std::min(rect.right, draw.Pipeline.Scissor.right);
                rect.top = std::max(rect.top, draw.Pipeline.Scissor.top);
                rect.bottom = std::min(rect.bottom, draw.Pipeline.Scissor.bottom);
            }
            if (rect.left >= rect.right || rect.top >= rect.bottom) continue;
            if (shaderScissor) {
                applyShaderScissor(rect);
            } else {
                Scissor(rect);
            }
            if (expandedLine) {
                // Each span references one expanded quad. Draw its original
                // triangle indices, just as for an unpatterned AA line.
                const size_t offset = indexOffset + (span.FirstVertex / 4u) * 6u * indexSize;
                gl.DrawElementsBaseVertex(GL_TRIANGLES, 6, indexType,
                                           reinterpret_cast<const void *>(offset), draw.StartVertex);
            } else {
                gl.DrawArrays(GL_LINES, span.FirstVertex, 2);
            }
        }
        bound.validPipeline = false;
    } else if (draw.IndexCount) {
        gl.DrawElementsBaseVertex(mode, draw.IndexCount, draw.Index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT,
                                  reinterpret_cast<const void *>(indexOffset), draw.StartVertex);
    } else {
        gl.DrawArrays(mode, draw.StartVertex, draw.VertexCount);
    }
    if (labels && draw.Marker) gl.PopDebugGroup();
    Current().dirty = true;
    if (format && !Quantize(CKFFColorTargetFormat(format), key.FS.DitherEnable, draw.Pipeline.State.Lo)) return false;
    return !debug || Check("draw");
}

CKBOOL CKGLRasterizerContext::SubmitPreparedDraw()
{
    const CKFFDraw &draw = m_FFP.GetDraw();
    if (draw.SkipSubmit) return TRUE;
    return m_FFP.FinishDraw(Draw(draw) ? CK_OK : CKERR_INVALIDOPERATION, 0);
}
