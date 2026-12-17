#include "CKWebGPURasterizerContext.h"
#include "CKFFNative3dJit.h"
#include "CKVertexLayoutCache.h"
#include "XUtil.h"

#include <cstring>

bool CKWebGPURasterizerContext::Draw(const CKFFDraw &draw)
{
    if (!draw.ProgramContext || !draw.Textures || !draw.Constants)
        return false;
    auto &surface = CurrentSurface();
    auto &state = draw.Pipeline;
    unsigned type = (state.State.Mid >> 6) & 7;
    const unsigned fillMode = (state.State.Lo >> 12) & 3;
    if (fillMode == 2)
        type = VX_POINTLIST;
    WGPUPrimitiveTopology topology;
    switch (type) {
    case VX_POINTLIST:
        topology = WGPUPrimitiveTopology_PointList;
        break;
    case VX_LINELIST:
        topology = WGPUPrimitiveTopology_LineList;
        break;
    case VX_LINESTRIP:
        topology = WGPUPrimitiveTopology_LineStrip;
        break;
    case VX_TRIANGLESTRIP:
        topology = WGPUPrimitiveTopology_TriangleStrip;
        break;
    default:
        topology = WGPUPrimitiveTopology_TriangleList;
        break;
    }

    auto &page = m_UploadPages[m_FrameNumber % 3];
    unsigned vertexOffset = 0;
    unsigned first = draw.StartIndex;
    unsigned count = draw.IndexCount;
    WGPUBuffer vertexBuffer = nullptr, indexBuffer = nullptr;
    if (draw.Vertices) {
        if (!Upload(page.Vertices, WGPUBufferUsage_Vertex, draw.Vertices,
                    draw.VertexStride * draw.VertexCount, vertexOffset))
            return false;
        vertexBuffer = page.Vertices.Buffer.get();
    } else if (auto *buffer = m_Buffers.FindPtr(draw.VertexBuffer)) {
        vertexBuffer = buffer->Handle.get();
        buffer->LastRead = m_Submitted + 1;
    }
    if (!vertexBuffer)
        return false;
    unsigned indexOffset = 0;
    unsigned indexStride = draw.Index32 ? 4 : 2;
    if (type == VX_TRIANGLEFAN || (fillMode == 1 && type >= VX_TRIANGLELIST)) {
        const auto *data = static_cast<const void *>(draw.Indices);
        if (!data && count) {
            const auto *buffer = m_Buffers.FindPtr(draw.IndexBuffer);
            if (!buffer || (CKQWORD(first) + count) * indexStride > CKQWORD(buffer->Bytes.Size()))
                return false;
            data = buffer->Bytes.Begin() + first * indexStride;
        }
        auto index = [&](unsigned i) {
            unsigned x = 0;
            if (!count)
                return i;
            memcpy(&x, static_cast<const char *>(data) + i * indexStride, indexStride);
            return x;
        };
        XArray<unsigned> converted;
        for (unsigned i = 2; i < (count ? count : draw.VertexCount); i += type == VX_TRIANGLELIST ? 3 : 1) {
            auto a = index(type == VX_TRIANGLEFAN ? 0 : i - 2), b = index(i - 1), c = index(i);
            converted.PushBack(a);
            converted.PushBack(b);
            if (fillMode == 1) {
                converted.PushBack(b);
                converted.PushBack(c);
                converted.PushBack(c);
                converted.PushBack(a);
            } else {
                converted.PushBack(c);
            }
        }
        first = 0;
        count = unsigned(converted.Size());
        indexStride = 4;
        if (!count)
            return true;
        topology = fillMode == 1 ? WGPUPrimitiveTopology_LineList : WGPUPrimitiveTopology_TriangleList;
        if (!Upload(page.Indices, WGPUBufferUsage_Index, converted.Begin(), count * indexStride,
                    indexOffset))
            return false;
        indexBuffer = page.Indices.Buffer.get();
    } else if (draw.Indices) {
        first = 0;
        if (!Upload(page.Indices, WGPUBufferUsage_Index, draw.Indices, count * indexStride, indexOffset))
            return false;
        indexBuffer = page.Indices.Buffer.get();
    } else if (auto *buffer = m_Buffers.FindPtr(draw.IndexBuffer)) {
        indexBuffer = buffer->Handle.get();
        buffer->LastRead = m_Submitted + 1;
    }
    if (count && !indexBuffer)
        return false;

    const auto &programContext = *draw.ProgramContext;
    const auto &plan = programContext.SamplerLayoutPlan;
    auto key = CKFFNativeFragmentActiveKey(
        programContext.FragmentProgram, *draw.Constants,
        draw.Textures->RequiresShaderSampling || plan.CompareSamplerCount,
        plan.Layout == CKFF_SAMPLER_LAYOUT_WIDE_2D ? plan.CompareSamplerCount : 0);
    CKFFCanonicalizeNativeFragmentKey(key, plan.Layout);
    auto &pipelineKey = m_PipelineKey;
    pipelineKey.Reset();
    pipelineKey.Append(key);
    pipelineKey.Append(plan.Layout);
    pipelineKey.Append(programContext.ShaderKey.VS.GetHasPositionT());
    pipelineKey.Append(programContext.ShaderKey.VS.GetVertexClipping());
    pipelineKey.Append(CKFFNativeLitDraw(*draw.Constants));
    pipelineKey.Append(state.State);
    pipelineKey.Append(state.StencilReadMask);
    pipelineKey.Append(state.StencilWriteMask);
    pipelineKey.Append(state.DepthClipEnabled);
    pipelineKey.Append(draw.VertexFormat);
    pipelineKey.Append(topology);
    pipelineKey.Append(count ? indexStride : 0u);
    pipelineKey.Append(surface.Samples);
    pipelineKey.Append(surface.Format);
    pipelineKey.Append(surface.DepthOnly);
    pipelineKey.Append(m_ActiveTarget != nullptr);
    if (m_Programs.Size() >= 256 && !m_Programs.IsHere(pipelineKey))
        m_Programs.Remove(m_Programs.Begin());
    auto &program = m_Programs[pipelineKey];
    if (!program.Pipeline && !BuildPipeline(program, draw, key, topology)) {
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "WebGPU pipeline %u state %x/%x: %s",
                     unsigned(CKWebGPUKey::Hash{}(pipelineKey)), state.State.Lo, state.State.Mid,
                     SDL_GetError());
        m_Programs.Remove(pipelineKey);
        return false;
    }
    auto pass = BeginPass(surface);
    if (!pass)
        return false;
    if (m_PassState.Pipeline != program.Pipeline) {
        wgpuRenderPassEncoderSetPipeline(pass, program.Pipeline.get());
        m_PassState.Pipeline = program.Pipeline;
        m_PassState.Textures.reset();
    }
    if (!BindDrawResources(program, draw))
        return SDL_SetError("WebGPU binding failed for vertex format %x", unsigned(draw.VertexFormat));
    auto &viewport = m_FFP.GetViewport();
    if (m_PassState.MinDepth != viewport.ViewZMin || m_PassState.MaxDepth != viewport.ViewZMax) {
        wgpuRenderPassEncoderSetViewport(pass, 0, 0, float(surface.Width), float(surface.Height),
                                         viewport.ViewZMin, viewport.ViewZMax);
        m_PassState.MinDepth = viewport.ViewZMin;
        m_PassState.MaxDepth = viewport.ViewZMax;
    }
    if (m_PassState.Stencil != state.StencilRef) {
        wgpuRenderPassEncoderSetStencilReference(pass, state.StencilRef);
        m_PassState.Stencil = state.StencilRef;
    }
    wgpuRenderPassEncoderSetVertexBuffer(pass, 0, vertexBuffer, vertexOffset, WGPU_WHOLE_SIZE);
    if (indexBuffer)
        wgpuRenderPassEncoderSetIndexBuffer(
            pass, indexBuffer, indexStride == 4 ? WGPUIndexFormat_Uint32 : WGPUIndexFormat_Uint16,
            indexOffset, WGPU_WHOLE_SIZE);
    auto full = CKFFMakeRect(surface.Width, surface.Height);
    auto scissor = [&](CKRECT rect) {
        if (state.ScissorEnabled) {
            rect.left = XMax(rect.left, state.Scissor.left);
            rect.top = XMax(rect.top, state.Scissor.top);
            rect.right = XMin(rect.right, state.Scissor.right);
            rect.bottom = XMin(rect.bottom, state.Scissor.bottom);
        }
        rect.left = XMax(rect.left, full.left);
        rect.top = XMax(rect.top, full.top);
        rect.right = XMin(rect.right, full.right);
        rect.bottom = XMin(rect.bottom, full.bottom);
        if (rect.left >= rect.right || rect.top >= rect.bottom)
            return false;
        auto &last = m_PassState.Scissor;
        if (rect.left != last.left || rect.top != last.top || rect.right != last.right ||
            rect.bottom != last.bottom) {
            wgpuRenderPassEncoderSetScissorRect(pass, rect.left, rect.top, rect.right - rect.left,
                                                rect.bottom - rect.top);
            last = rect;
        }
        return true;
    };
    if (draw.VertexFormat & CKFF_VF_LINEPATTERN) {
        for (unsigned i = 0; i < draw.LinePatternSpanCount; i++) {
            auto &span = draw.LinePatternSpans[i];
            if (!scissor(span.Scissor))
                continue;
            if (draw.VertexFormat & CKFF_VF_EDGEANTIALIAS)
                wgpuRenderPassEncoderDrawIndexed(pass, 6, 1, first + span.FirstVertex / 4 * 6,
                                                 draw.StartVertex, 0);
            else
                wgpuRenderPassEncoderDraw(pass, 2, 1, span.FirstVertex, 0);
        }
    } else if (scissor(full)) {
        if (count)
            wgpuRenderPassEncoderDrawIndexed(pass, count, 1, first, draw.StartVertex, 0);
        else
            wgpuRenderPassEncoderDraw(pass, draw.VertexCount, 1, draw.StartVertex, 0);
    }
    auto format = programContext.ShaderKey.FS.ColorTargetFormat;
    if (!format || surface.DepthOnly)
        return true;
    EndPass();
    CKWebGPUSurface scratch;
    if (!CreateSurface(scratch, surface.Width, surface.Height, 1) ||
        !DrawScreenPass(
            scratch,
            CreateTextureView(surface.Color.get(), 0, m_ActiveTarget ? m_TargetState.Face : 0).get(), "mip",
            {}, full))
        return false;
    float levels = format == CKFF_COLOR_TARGET_RGBA4 ? 15.f : 31.f;
    CKWebGPUScreenParams params{{levels, format == CKFF_COLOR_TARGET_RGB565 ? 63.f : levels, levels,
                                 float(programContext.ShaderKey.FS.DitherEnable)}};
    return DrawScreenPass(surface, scratch.View.get(), "quantize", params, full,
                          state.State.Lo & (m_ActiveTarget ? 15 : 7));
}
