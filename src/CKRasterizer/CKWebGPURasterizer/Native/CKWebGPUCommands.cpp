#include "CKWebGPURasterizerContext.h"
#include "CKFFNative3dJit.h"
#include "CKVertexLayoutCache.h"

#include <algorithm>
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
        vertexOffset = Upload(page.Vertices, WGPUBufferUsage_Vertex, draw.Vertices,
                              draw.VertexStride * draw.VertexCount, 4);
        vertexBuffer = page.Vertices.Buffer.get();
    } else if (m_Buffers.count(draw.VertexBuffer))
        vertexBuffer = m_Buffers.at(draw.VertexBuffer).Handle.get();
    if (!vertexBuffer)
        return false;
    unsigned indexOffset = 0;
    unsigned indexStride = draw.Index32 ? 4 : 2;
    if (type == VX_TRIANGLEFAN || (fillMode == 1 && type >= VX_TRIANGLELIST)) {
        const auto *data = static_cast<const void *>(draw.Indices);
        if (!data && count) {
            auto it = m_Buffers.find(draw.IndexBuffer);
            if (it == m_Buffers.end() || size_t(first + count) * indexStride > it->second.Bytes.size())
                return false;
            data = it->second.Bytes.data() + first * indexStride;
        }
        auto index = [&](unsigned i) {
            unsigned x = 0;
            if (!count)
                return i;
            memcpy(&x, static_cast<const char *>(data) + i * indexStride, indexStride);
            return x;
        };
        std::vector<unsigned> converted;
        for (unsigned i = 2; i < (count ? count : draw.VertexCount); i += type == VX_TRIANGLELIST ? 3 : 1) {
            auto a = index(type == VX_TRIANGLEFAN ? 0 : i - 2), b = index(i - 1), c = index(i);
            if (fillMode == 1)
                converted.insert(converted.end(), {a, b, b, c, c, a});
            else
                converted.insert(converted.end(), {a, b, c});
        }
        first = 0;
        count = unsigned(converted.size());
        indexStride = 4;
        if (!count)
            return true;
        topology = fillMode == 1 ? WGPUPrimitiveTopology_LineList : WGPUPrimitiveTopology_TriangleList;
        indexOffset = Upload(page.Indices, WGPUBufferUsage_Index, converted.data(), count * indexStride, 4);
        indexBuffer = page.Indices.Buffer.get();
    } else if (draw.Indices) {
        first = 0;
        indexOffset = Upload(page.Indices, WGPUBufferUsage_Index, draw.Indices, count * indexStride, 4);
        indexBuffer = page.Indices.Buffer.get();
    } else if (draw.IndexBuffer && m_Buffers.count(draw.IndexBuffer))
        indexBuffer = m_Buffers.at(draw.IndexBuffer).Handle.get();
    if (count && !indexBuffer)
        return false;

    const auto &programContext = *draw.ProgramContext;
    const auto &plan = programContext.SamplerLayoutPlan;
    auto key = CKFFNativeFragmentDrawKey(
        programContext.FragmentProgram, *draw.Constants,
        draw.Textures->RequiresShaderSampling || plan.CompareSamplerCount,
        plan.Layout == CKFF_SAMPLER_LAYOUT_WIDE_2D ? plan.CompareSamplerCount : 0);
    CKFFCanonicalizeNativeFragmentKey(key, plan.Layout);
    std::string pipelineKey;
    auto appendKey = [&](auto value) {
        static_assert(std::is_trivially_copyable_v<decltype(value)>);
        pipelineKey.append(reinterpret_cast<const char *>(&value), sizeof(value));
    };
    appendKey(key);
    appendKey(plan.Layout);
    appendKey(programContext.ShaderKey.VS.GetHasPositionT());
    appendKey(programContext.ShaderKey.VS.GetVertexClipping());
    appendKey(CKFFNativeLitDraw(*draw.Constants));
    appendKey(state.State);
    appendKey(state.StencilReadMask);
    appendKey(state.StencilWriteMask);
    appendKey(state.DepthClipEnabled);
    appendKey(draw.VertexFormat);
    appendKey(topology);
    appendKey(count ? indexStride : 0u);
    appendKey(surface.Samples);
    appendKey(surface.Format);
    appendKey(surface.DepthOnly);
    appendKey(m_ActiveTarget != nullptr);
    if (m_Programs.size() >= 256 && !m_Programs.count(pipelineKey))
        m_Programs.erase(m_Programs.begin());
    auto &program = m_Programs[pipelineKey];
    if (!program.Pipeline && !BuildPipeline(program, draw, key, topology)) {
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "WebGPU pipeline %zu state %x/%x: %s",
                     std::hash<std::string>{}(pipelineKey), state.State.Lo, state.State.Mid,
                     SDL_GetError());
        m_Programs.erase(pipelineKey);
        return false;
    }
    auto pass = BeginPass(surface);
    if (!pass)
        return false;
    wgpuRenderPassEncoderSetPipeline(pass, program.Pipeline.get());
    if (!BindDrawResources(program, draw))
        return SDL_SetError("WebGPU binding failed for vertex format %x", unsigned(draw.VertexFormat));
    auto &viewport = m_FFP.GetViewport();
    wgpuRenderPassEncoderSetViewport(pass, 0, 0, float(surface.Width), float(surface.Height),
                                     viewport.ViewZMin, viewport.ViewZMax);
    wgpuRenderPassEncoderSetStencilReference(pass, state.StencilRef);
    wgpuRenderPassEncoderSetVertexBuffer(pass, 0, vertexBuffer, vertexOffset, WGPU_WHOLE_SIZE);
    if (indexBuffer)
        wgpuRenderPassEncoderSetIndexBuffer(
            pass, indexBuffer, indexStride == 4 ? WGPUIndexFormat_Uint32 : WGPUIndexFormat_Uint16,
            indexOffset, WGPU_WHOLE_SIZE);
    auto full = CKFFMakeRect(surface.Width, surface.Height);
    auto scissor = [&](CKRECT rect) {
        if (state.ScissorEnabled) {
            rect.left = std::max(rect.left, state.Scissor.left);
            rect.top = std::max(rect.top, state.Scissor.top);
            rect.right = std::min(rect.right, state.Scissor.right);
            rect.bottom = std::min(rect.bottom, state.Scissor.bottom);
        }
        rect.left = std::max(rect.left, full.left);
        rect.top = std::max(rect.top, full.top);
        rect.right = std::min(rect.right, full.right);
        rect.bottom = std::min(rect.bottom, full.bottom);
        if (rect.left >= rect.right || rect.top >= rect.bottom)
            return false;
        wgpuRenderPassEncoderSetScissorRect(pass, rect.left, rect.top, rect.right - rect.left,
                                            rect.bottom - rect.top);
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
