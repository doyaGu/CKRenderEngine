#include "CKWebGPURasterizerContext.h"

#include <algorithm>

bool CKWebGPURasterizerContext::CreateSurface(CKWebGPUSurface &surface,
                                              int width,
                                              int height,
                                              int samples,
                                              const CKWebGPUTexture *texture,
                                              int layer)
{
    EndPass();
    CKWebGPUSurface next;
    next.Width = width;
    next.Height = height;
    next.Samples = std::max(samples, 1);
    next.Owned = !texture;
    next.DepthOnly = texture && texture->Format == WGPUTextureFormat_Depth32Float;
    if (!next.DepthOnly) {
        if (texture)
            next.Format = texture->Format;
        next.Color = texture ? texture->Name
                             : CreateNativeTexture(width, height, 1, 1, 1, next.Format,
                                                   WGPUTextureUsage_RenderAttachment |
                                                       WGPUTextureUsage_TextureBinding |
                                                       WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst);
        if (!next.Color)
            return false;
        if (texture && texture->Volume)
            next.Slice = layer;
        next.View = CreateTextureView(next.Color.get(), 0, texture && texture->Cube ? layer : 0);
        if (samples > 1) {
            next.MSAA = CreateNativeTexture(width, height, 1, 1, samples, next.Format,
                                            WGPUTextureUsage_RenderAttachment);
            next.Resolve = next.View;
            next.View = CreateTextureView(next.MSAA.get());
        }
    }
    next.Depth = next.DepthOnly ? texture->Name
                                : CreateNativeTexture(width, height, 1, 1, next.Samples,
                                                      WGPUTextureFormat_Depth24PlusStencil8,
                                                      WGPUTextureUsage_RenderAttachment);
    if (!next.Depth)
        return false;
    next.DepthView = CreateTextureView(next.Depth.get());
    if (!next.DepthView || (!next.View && !next.DepthOnly))
        return false;
    surface = std::move(next);
    return true;
}

WGPURenderPassEncoder CKWebGPURasterizerContext::BeginPass(CKWebGPUSurface &surface)
{
    if (m_RenderPass)
        return m_RenderPass.get();
    WGPURenderPassDescriptor passDesc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    WGPURenderPassColorAttachment color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    WGPURenderPassDepthStencilAttachment depthStencil = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    if (surface.View) {
        color.view = surface.View.get();
        color.resolveTarget = surface.Resolve.get();
        color.depthSlice = surface.Slice;
        color.loadOp = WGPULoadOp_Load;
        color.storeOp = WGPUStoreOp_Store;
        passDesc.colorAttachmentCount = 1;
        passDesc.colorAttachments = &color;
    }
    if (surface.DepthView) {
        depthStencil.view = surface.DepthView.get();
        depthStencil.depthClearValue = 1.f;
        depthStencil.depthLoadOp = WGPULoadOp_Load;
        depthStencil.depthStoreOp = WGPUStoreOp_Store;
        if (!surface.DepthOnly) {
            depthStencil.stencilLoadOp = WGPULoadOp_Load;
            depthStencil.stencilStoreOp = WGPUStoreOp_Store;
        }
        passDesc.depthStencilAttachment = &depthStencil;
    }
    m_RenderPass.reset(wgpuCommandEncoderBeginRenderPass(GetCommandEncoder(), &passDesc),
                       wgpuRenderPassEncoderRelease);
    ++m_FramePasses;
    m_FrameState.PassOpen = TRUE;
    return m_RenderPass.get();
}

bool CKWebGPURasterizerContext::DrawScreenPass(CKWebGPUSurface &surface,
                                               WGPUTextureView source,
                                               const char *entry,
                                               const CKWebGPUScreenParams &params,
                                               CKRECT rect,
                                               unsigned flags,
                                               unsigned stencil)
{
    EndPass();
    const std::string entryPoint(entry);
    bool clear = entryPoint == "clear" || entryPoint == "clearZ", volume = entryPoint == "mip3";
    bool needsSampler = entryPoint == "post" || entryPoint == "present" || entryPoint == "mip" || volume;
    bool needsUniform = entryPoint != "present" && entryPoint != "mip";
    auto key = entryPoint + ":" + std::to_string(surface.Format) + ":" + std::to_string(surface.Samples) +
               ":" + std::to_string(flags) +
               (surface.DepthOnly   ? "depth"
                : surface.DepthView ? "z"
                                    : "");
    auto &pipeline = m_ScreenPipelines[key];
    if (!pipeline) {
        WGPURenderPipelineDescriptor pipelineDesc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        pipelineDesc.vertex.module = m_ScreenShader.get();
        pipelineDesc.vertex.entryPoint = CKWebGPUStringView("vs");
        pipelineDesc.multisample.count = surface.Samples;
        WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
        fragment.module = m_ScreenShader.get();
        fragment.entryPoint = CKWebGPUStringView(entry);
        pipelineDesc.fragment = &fragment;
        WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
        if (!surface.DepthOnly) {
            color.format = surface.Format;
            color.writeMask = clear                      ? ((flags & CKRST_CTXCLEAR_COLOR) ? 15 : 0)
                              : entryPoint == "quantize" ? flags
                                                         : 15;
            fragment.targetCount = 1;
            fragment.targets = &color;
        }
        WGPUDepthStencilState depthStencil = WGPU_DEPTH_STENCIL_STATE_INIT;
        if (surface.DepthView) {
            depthStencil.format =
                surface.DepthOnly ? WGPUTextureFormat_Depth32Float : WGPUTextureFormat_Depth24PlusStencil8;
            depthStencil.depthCompare = WGPUCompareFunction_Always;
            depthStencil.depthWriteEnabled = entryPoint != "quantize" && (flags & CKRST_CTXCLEAR_DEPTH)
                                                 ? WGPUOptionalBool_True
                                                 : WGPUOptionalBool_False;
            if (clear && !surface.DepthOnly && (flags & CKRST_CTXCLEAR_STENCIL))
                depthStencil.stencilBack.passOp = depthStencil.stencilFront.passOp =
                    WGPUStencilOperation_Replace;
            pipelineDesc.depthStencil = &depthStencil;
        }
        pipeline.reset(wgpuDeviceCreateRenderPipeline(m_Device.get(), &pipelineDesc),
                       wgpuRenderPipelineRelease);
        if (!pipeline)
            return false;
    }
    WGPUBindGroupEntry entries[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT,
                                     WGPU_BIND_GROUP_ENTRY_INIT};
    unsigned count = 0;
    CKWebGPURef<WGPUBuffer> buffer;
    if (needsUniform) {
        buffer = CreateNativeBuffer(sizeof(params), WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        wgpuQueueWriteBuffer(m_Queue.get(), buffer.get(), 0, &params, sizeof(params));
        entries[count].binding = 0;
        entries[count].size = sizeof(params);
        entries[count++].buffer = buffer.get();
    }
    if (source) {
        entries[count].binding = volume ? 3 : 1;
        entries[count++].textureView = source;
    }
    CKWebGPURef<WGPUSampler> linear;
    if (needsSampler) {
        CKSamplerDesc desc = {CKRST_FILTER_LINEAR, CKRST_FILTER_LINEAR, CKRST_FILTER_NONE,
                              CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP};
        linear = Sampler(desc, false);
        entries[count].binding = 2;
        entries[count++].sampler = linear.get();
    }
    WGPUBindGroupDescriptor groupDesc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    groupDesc.layout = wgpuRenderPipelineGetBindGroupLayout(pipeline.get(), 0);
    groupDesc.entries = entries;
    groupDesc.entryCount = count;
    auto group = wgpuDeviceCreateBindGroup(m_Device.get(), &groupDesc);
    wgpuBindGroupLayoutRelease(groupDesc.layout);
    if (!group)
        return false;
    auto pass = BeginPass(surface);
    wgpuRenderPassEncoderSetPipeline(pass, pipeline.get());
    wgpuRenderPassEncoderSetBindGroup(pass, 0, group, 0, nullptr);
    wgpuBindGroupRelease(group);
    wgpuRenderPassEncoderSetViewport(pass, float(rect.left), float(rect.top), float(rect.right - rect.left),
                                     float(rect.bottom - rect.top), clear ? params.Extra[0] : 0,
                                     clear ? params.Extra[0] : 1);
    if (surface.DepthView && !surface.DepthOnly)
        wgpuRenderPassEncoderSetStencilReference(pass, stencil & 255);
    wgpuRenderPassEncoderDraw(pass, 3, 1, 0, 0);
    EndPass();
    return true;
}
