#include "CKWebGPURasterizerContext.h"
#include "CKFFNative3dJit.h"
#include "CKVertexLayoutCache.h"
#include <algorithm>
#include <cstring>

bool CKWebGPURasterizerContext::ValidatePrimitive(VXPRIMITIVETYPE Type, int ElementCount) {
    if (!CKFFValidatePrimitive(Type, ElementCount)) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    return TRUE;
}

bool CKWebGPURasterizerContext::CheckDeviceForDraw() {
    if (!m_Created || m_ShuttingDown)
        return FALSE;
    if (GetDeviceStatus() != CK_OK) {
        Diag(CKRST_DIAG_REJECT_DEVICE_LOST);
        return FALSE;
    }
    return TRUE;
}

void CKWebGPURasterizerContext::CountDraw(VXPRIMITIVETYPE Type, int ElementCount) {
    CKFFCountDraw(m_FrameDrawCalls, m_FramePrimitives, Type, ElementCount);
}

// Fixed-function draw failures: invalid values are the caller's fault, the
// rest is the backend (program creation / refused draw). Approximated states are
// counted through the APPROX_* / IGNORE_* diagnostics after a successful draw.
CKRST_DIAGNOSTIC CKWebGPURasterizerContext::DrawRejectDiagnostic() const { return CKFFDrawRejectDiagnostic(m_FFP); }

void CKWebGPURasterizerContext::RecordDrawApproximations() {
    CKFFRecordDrawApproximations(m_Stats, m_FFP.GetLastDrawApproximationMask());
}

CKBOOL CKWebGPURasterizerContext::DrawPrimitive(VXPRIMITIVETYPE Type, CKWORD *Indices, int IndexCount,
                                                VxDrawPrimitiveData *Data) {
    if (!CheckDeviceForDraw())
        return FALSE;
    if (!Data || Data->VertexCount <= 0) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    const int elementCount = Indices ? IndexCount : Data->VertexCount;
    if (!ValidatePrimitive(Type, elementCount))
        return FALSE;
    if (!Ready() || !EnsureDrawPass())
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

CKBOOL CKWebGPURasterizerContext::SubmitVertexBuffer(VXPRIMITIVETYPE Type, CKDWORD VBHandle, const VertexBufferData &VB,
                                                     CKDWORD IBHandle, CKDWORD BaseVertex, CKDWORD VertexCount,
                                                     CKDWORD StartIndex, CKDWORD IndexCount, const CKWORD *Indices) {
    if (!Ready() || !EnsureDrawPass())
        return FALSE;
    const CKBOOL marker = m_Marker.Length() > 0;
    if (marker)
        m_FFP.SetDrawMarker(m_Marker.Str());
    const CKDWORD vertexLayout = VB.FormatFlags | 1u;
    CKBOOL drawn = m_FFP.PrepareVertexBuffer(Type, VBHandle, IBHandle, BaseVertex, VertexCount, StartIndex, IndexCount,
                                             VB.Desc.m_VertexFormat, VB.FormatFlags, vertexLayout, Indices);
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

CKBOOL CKWebGPURasterizerContext::DrawPrimitiveVB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD StartVertex,
                                                  CKDWORD VertexCount, CKWORD *Indices, int IndexCount) {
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
        m_FFP.NeedsVertexBufferBlendValidation(vb->FormatFlags) || m_FFP.NeedsVertexBufferLinePattern(Type) ||
        m_FFP.NeedsVertexBufferEdgeAntialias(Type) ||
        m_FFP.NeedsVertexBufferPointFillExpansion(Type, vb->Desc.m_VertexFormat) ||
        (Type == VX_POINTLIST && m_FFP.NeedsVertexBufferPointExpansion(vb->Desc.m_VertexFormat))) {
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
        if (!SubmitVertexBuffer(Type, VB, *vb, 0, StartVertex, VertexCount, 0, 0))
            return FALSE;
    } else {
        if (!ValidatePrimitive(Type, IndexCount))
            return FALSE;
        // The caller owns these indices only for this call. The fixed-function
        // path copies them into the backend's existing transient index storage.
        if (!SubmitVertexBuffer(Type, VB, *vb, 0, StartVertex, VertexCount, 0, (CKDWORD)IndexCount, Indices))
            return FALSE;
    }
    m_BufferUses.Add(CKRST_BUFFER_VERTEX, VB, StartVertex * vb->NativeStride, VertexCount * vb->NativeStride);
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::DrawPrimitiveVBIB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD IB,
                                                    CKDWORD MinVertexIndex, CKDWORD VertexCount, CKDWORD StartIndex,
                                                    int IndexCount) {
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
    if (vb->Locked || ib->Locked || VertexCount == 0 || MinVertexIndex >= vb->Desc.m_MaxVertexCount ||
        VertexCount > vb->Desc.m_MaxVertexCount - MinVertexIndex || StartIndex > ib->Desc.m_MaxIndexCount ||
        (CKDWORD)IndexCount > ib->Desc.m_MaxIndexCount - StartIndex) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return FALSE;
    }
    if (m_FFP.NeedsVertexBufferWrap(vb->Layout.TexcoordCount) ||
        m_FFP.NeedsVertexBufferBlendValidation(vb->FormatFlags) || m_FFP.NeedsVertexBufferLinePattern(Type) ||
        m_FFP.NeedsVertexBufferEdgeAntialias(Type) ||
        m_FFP.NeedsVertexBufferPointFillExpansion(Type, vb->Desc.m_VertexFormat) ||
        (Type == VX_POINTLIST && m_FFP.NeedsVertexBufferPointExpansion(vb->Desc.m_VertexFormat))) {
        VxDrawPrimitiveData data;
        XArray<CKBYTE> pointPositions;
        if (Type == VX_POINTLIST)
            vb->SetupPointDrawData(data, 0, vb->Desc.m_MaxVertexCount, pointPositions);
        else
            vb->SetupDrawData(data, 0, vb->Desc.m_MaxVertexCount);
        for (int stage = 0; stage < vb->Layout.TexcoordCount; ++stage)
            m_FFP.SetTexcoordComponentCount(stage, vb->Layout.TexcoordDims[stage]);
        const CKBOOL result = DrawPrimitive(Type, const_cast<CKWORD *>(ib->DrawIndices(StartIndex)), IndexCount, &data);
        m_FFP.ResetTexcoordComponentCounts();
        return result;
    }
    // D3D7 semantics: indices address the whole vertex buffer, MinVertexIndex
    // and VertexCount only describe the range they touch.
    if (!SubmitVertexBuffer(Type, VB, *vb, IB, 0, MinVertexIndex + VertexCount, StartIndex, (CKDWORD)IndexCount))
        return FALSE;
    m_BufferUses.Add(CKRST_BUFFER_VERTEX, VB, MinVertexIndex * vb->NativeStride, VertexCount * vb->NativeStride);
    m_BufferUses.Add(CKRST_BUFFER_INDEX, IB, StartIndex * 2, (CKDWORD)IndexCount * 2);
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::SubmitPreparedDraw() {
    const CKFFDraw &draw = m_FFP.GetDraw();
    if (draw.SkipSubmit)
        return TRUE;
    bool ok = Draw(draw);
    if (!ok)
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "WebGPU draw failed (format %x, state %x/%x/%x): %s",
                     unsigned(draw.VertexFormat), unsigned(draw.Pipeline.State.Lo), unsigned(draw.Pipeline.State.Mid),
                     unsigned(draw.Pipeline.State.Hi), SDL_GetError());
    return m_FFP.FinishDraw(ok ? CK_OK : CKERR_INVALIDOPERATION, 0);
}

bool CKWebGPURasterizerContext::Draw(const CKFFDraw &d) {
    if (!d.ProgramContext || !d.Textures || !d.Constants)
        return false;
    auto &s = Current();
    auto &state = d.Pipeline;
    unsigned type = (state.State.Mid >> 6) & 7, fill = (state.State.Lo >> 12) & 3;
    if (fill == 2)
        type = VX_POINTLIST;
    auto topology = type == VX_POINTLIST       ? WGPUPrimitiveTopology_PointList
                    : type == VX_LINELIST      ? WGPUPrimitiveTopology_LineList
                    : type == VX_LINESTRIP     ? WGPUPrimitiveTopology_LineStrip
                    : type == VX_TRIANGLESTRIP ? WGPUPrimitiveTopology_TriangleStrip
                                               : WGPUPrimitiveTopology_TriangleList;
    auto &page = pages[m_FrameNumber % 3];
    unsigned base = 0, first = d.StartIndex, count = d.IndexCount;
    WGPUBuffer vb = nullptr, ib = nullptr;
    if (d.Vertices) {
        base = Upload(page.vertices, WGPUBufferUsage_Vertex, d.Vertices, d.VertexStride * d.VertexCount, 4);
        vb = page.vertices.buffer.get();
    } else if (buffers.count(d.VertexBuffer))
        vb = buffers.at(d.VertexBuffer).gpu.get();
    if (!vb)
        return false;
    unsigned offset = 0, stride = d.Index32 ? 4 : 2;
    if (type == VX_TRIANGLEFAN || (fill == 1 && type >= VX_TRIANGLELIST)) {
        const auto *data = static_cast<const void *>(d.Indices);
        if (!data && count) {
            auto it = buffers.find(d.IndexBuffer);
            if (it == buffers.end() || size_t(first + count) * stride > it->second.bytes.size())
                return false;
            data = it->second.bytes.data() + first * stride;
        }
        auto index = [&](unsigned i) {
            unsigned x = 0;
            if (!count)
                return i;
            memcpy(&x, static_cast<const char *>(data) + i * stride, stride);
            return x;
        };
        std::vector<unsigned> converted;
        for (unsigned i = 2; i < (count ? count : d.VertexCount); i += type == VX_TRIANGLELIST ? 3 : 1) {
            auto a = index(type == VX_TRIANGLEFAN ? 0 : i - 2), b = index(i - 1), c = index(i);
            if (fill == 1)
                converted.insert(converted.end(), {a, b, b, c, c, a});
            else
                converted.insert(converted.end(), {a, b, c});
        }
        first = 0;
        count = unsigned(converted.size());
        stride = 4;
        if (!count)
            return true;
        topology = fill == 1 ? WGPUPrimitiveTopology_LineList : WGPUPrimitiveTopology_TriangleList;
        offset = Upload(page.indices, WGPUBufferUsage_Index, converted.data(), count * stride, 4);
        ib = page.indices.buffer.get();
    } else if (d.Indices) {
        first = 0;
        offset = Upload(page.indices, WGPUBufferUsage_Index, d.Indices, count * stride, 4);
        ib = page.indices.buffer.get();
    } else if (d.IndexBuffer && buffers.count(d.IndexBuffer))
        ib = buffers.at(d.IndexBuffer).gpu.get();
    if (count && !ib)
        return false;

    const auto &ctx = *d.ProgramContext;
    const auto &plan = ctx.SamplerLayoutPlan;
    auto key = CKFFNativeFragmentDrawKey(ctx.FragmentProgram, *d.Constants,
                                         d.Textures->RequiresShaderSampling || plan.CompareSamplerCount,
                                         plan.Layout == CKFF_SAMPLER_LAYOUT_WIDE_2D ? plan.CompareSamplerCount : 0);
    CKFFCanonicalizeNativeFragmentKey(key, plan.Layout);
    std::string id;
    auto add = [&](auto value) {
        static_assert(std::is_trivially_copyable_v<decltype(value)>);
        id.append(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    add(key);
    add(plan.Layout);
    add(ctx.ShaderKey.VS.GetHasPositionT());
    add(ctx.ShaderKey.VS.GetVertexClipping());
    add(CKFFNativeLitDraw(*d.Constants));
    add(state.State);
    add(state.StencilReadMask);
    add(state.StencilWriteMask);
    add(state.DepthClipEnabled);
    add(d.VertexFormat);
    add(topology);
    add(count ? stride : 0u);
    add(s.samples);
    add(s.format);
    add(s.depthOnly);
    add(target != nullptr);
    if (programs.size() >= 256 && !programs.count(id))
        programs.erase(programs.begin());
    auto &program = programs[id];
    if (!program.pipeline && !Build(program, d, key, topology)) {
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "WebGPU pipeline %zu state %x/%x: %s", std::hash<std::string>{}(id),
                     state.State.Lo, state.State.Mid, SDL_GetError());
        programs.erase(id);
        return false;
    }
    auto enc = BeginPass(s);
    if (!enc)
        return false;
    wgpuRenderPassEncoderSetPipeline(enc, program.pipeline.get());
    if (!Bind(program, d))
        return SDL_SetError("WebGPU binding failed for vertex format %x", unsigned(d.VertexFormat));
    auto &vp = m_FFP.GetViewport();
    wgpuRenderPassEncoderSetViewport(enc, 0, 0, float(s.width), float(s.height), vp.ViewZMin, vp.ViewZMax);
    wgpuRenderPassEncoderSetStencilReference(enc, state.StencilRef);
    wgpuRenderPassEncoderSetVertexBuffer(enc, 0, vb, base, WGPU_WHOLE_SIZE);
    if (ib)
        wgpuRenderPassEncoderSetIndexBuffer(enc, ib, stride == 4 ? WGPUIndexFormat_Uint32 : WGPUIndexFormat_Uint16,
                                            offset, WGPU_WHOLE_SIZE);
    auto full = CKFFMakeRect(s.width, s.height);
    auto scissor = [&](CKRECT r) {
        if (state.ScissorEnabled) {
            r.left = std::max(r.left, state.Scissor.left);
            r.top = std::max(r.top, state.Scissor.top);
            r.right = std::min(r.right, state.Scissor.right);
            r.bottom = std::min(r.bottom, state.Scissor.bottom);
        }
        r.left = std::max(r.left, full.left);
        r.top = std::max(r.top, full.top);
        r.right = std::min(r.right, full.right);
        r.bottom = std::min(r.bottom, full.bottom);
        if (r.left >= r.right || r.top >= r.bottom)
            return false;
        wgpuRenderPassEncoderSetScissorRect(enc, r.left, r.top, r.right - r.left, r.bottom - r.top);
        return true;
    };
    if (d.VertexFormat & CKFF_VF_LINEPATTERN) {
        for (unsigned i = 0; i < d.LinePatternSpanCount; i++) {
            auto &span = d.LinePatternSpans[i];
            if (!scissor(span.Scissor))
                continue;
            if (d.VertexFormat & CKFF_VF_EDGEANTIALIAS)
                wgpuRenderPassEncoderDrawIndexed(enc, 6, 1, first + span.FirstVertex / 4 * 6, d.StartVertex, 0);
            else
                wgpuRenderPassEncoderDraw(enc, 2, 1, span.FirstVertex, 0);
        }
    } else if (scissor(full)) {
        if (count)
            wgpuRenderPassEncoderDrawIndexed(enc, count, 1, first, d.StartVertex, 0);
        else
            wgpuRenderPassEncoderDraw(enc, d.VertexCount, 1, d.StartVertex, 0);
    }
    auto format = ctx.ShaderKey.FS.ColorTargetFormat;
    if (!format || s.depthOnly)
        return true;
    EndPass();
    Surface tmp;
    if (!CreateSurface(tmp, s.width, s.height, 1) ||
        !Screen(tmp, View(s.color.get(), 0, target ? m_TargetState.Face : 0).get(), "mip", {}, full))
        return false;
    float levels = format == CKFF_COLOR_TARGET_RGBA4 ? 15.f : 31.f;
    Params params{
        {levels, format == CKFF_COLOR_TARGET_RGB565 ? 63.f : levels, levels, float(ctx.ShaderKey.FS.DitherEnable)}};
    return Screen(s, tmp.view.get(), "quantize", params, full, state.State.Lo & (target ? 15 : 7));
}
