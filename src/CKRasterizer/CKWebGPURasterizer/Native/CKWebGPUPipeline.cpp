#include "CKWebGPURasterizerContext.h"
#include "CKVertexLayoutCache.h"
#include "CKFFNativePositionTJit.h"
#include "CKFFNative3dJit.h"

#include <cstring>
#include <iterator>

namespace {

WGPUBlendComponent BlendComponent(unsigned src, unsigned dst, unsigned operation)
{
    static constexpr WGPUBlendFactor factors[] = {WGPUBlendFactor_One,
                                                  WGPUBlendFactor_Zero,
                                                  WGPUBlendFactor_One,
                                                  WGPUBlendFactor_Src,
                                                  WGPUBlendFactor_OneMinusSrc,
                                                  WGPUBlendFactor_SrcAlpha,
                                                  WGPUBlendFactor_OneMinusSrcAlpha,
                                                  WGPUBlendFactor_DstAlpha,
                                                  WGPUBlendFactor_OneMinusDstAlpha,
                                                  WGPUBlendFactor_Dst,
                                                  WGPUBlendFactor_OneMinusDst,
                                                  WGPUBlendFactor_SrcAlphaSaturated};
    WGPUBlendComponent component = WGPU_BLEND_COMPONENT_INIT;
    component.operation =
        operation >= 1 && operation <= 5 ? WGPUBlendOperation(operation) : WGPUBlendOperation_Add;
    component.srcFactor =
        (src >= std::size(factors) || operation >= 4) ? WGPUBlendFactor_One : factors[src];
    component.dstFactor =
        (dst >= std::size(factors) || operation >= 4) ? WGPUBlendFactor_One : factors[dst];
    return component;
}

WGPUStencilFaceState StencilFace(unsigned ops)
{
    WGPUStencilFaceState face = WGPU_STENCIL_FACE_STATE_INIT;
    auto stencilOp = [](unsigned code) {
        constexpr unsigned codes[] = {1, 1, 2, 3, 5, 6, 4, 7, 8};
        code &= 15;
        return WGPUStencilOperation(code < 9 ? codes[code] : 1);
    };
    face.compare = WGPUCompareFunction(ops & 15);
    face.failOp = stencilOp(ops >> 4);
    face.depthFailOp = stencilOp(ops >> 8);
    face.passOp = stencilOp(ops >> 12);
    return face;
}

bool CompileVertexProgram(const CKFFDraw &draw, const CKFFNativeFragmentKey &key, CKJitVertexShader &shader)
{
    const auto layout = draw.ProgramContext->SamplerLayoutPlan.Layout;
    const auto &vertexKey = draw.ProgramContext->ShaderKey.VS;
    const bool clip = vertexKey.GetVertexClipping();
    if (vertexKey.GetHasPositionT())
        return CKFFCompileNativePositionTProgram(key, layout, CKRST_SHADER_FORMAT_WGSL, shader, clip);
    if (CKFFNativeLitDraw(*draw.Constants))
        return CKFFCompileNativeLitProgram(key, layout, CKRST_SHADER_FORMAT_WGSL, shader, clip);
    return CKFFCompileNativeUnlitProgram(key, layout, CKRST_SHADER_FORMAT_WGSL, shader, clip);
}

void CreateTextureBindings(WGPUDevice device, CKWebGPUProgram &program)
{
    WGPUBindGroupLayoutEntry entries[32];
    unsigned count = 0;
    for (unsigned i = 0; i < 16; ++i) {
        if (!(program.Layout.textures & (1u << i)))
            continue;

        int dimension = program.Layout.dimensions[i];
        auto &textureEntry = entries[count++];
        textureEntry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
        textureEntry.binding = i * 2;
        textureEntry.visibility = WGPUShaderStage_Fragment;
        textureEntry.texture.sampleType =
            dimension == 3 ? WGPUTextureSampleType_Depth : WGPUTextureSampleType_Float;
        textureEntry.texture.viewDimension = dimension == 1   ? WGPUTextureViewDimension_Cube
                                             : dimension == 2 ? WGPUTextureViewDimension_3D
                                                              : WGPUTextureViewDimension_2D;
        if (program.Layout.samplers & (1u << i)) {
            auto &samplerEntry = entries[count++];
            samplerEntry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
            samplerEntry.binding = i * 2 + 1;
            samplerEntry.visibility = textureEntry.visibility;
            samplerEntry.sampler.type =
                dimension == 3 ? WGPUSamplerBindingType_Comparison : WGPUSamplerBindingType_Filtering;
        }
    }
    WGPUBindGroupLayoutDescriptor bindingsDesc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    bindingsDesc.entries = entries;
    bindingsDesc.entryCount = count;
    program.Bindings.reset(wgpuDeviceCreateBindGroupLayout(device, &bindingsDesc),
                           wgpuBindGroupLayoutRelease);
}

} // namespace

bool CKWebGPURasterizerContext::BuildPipeline(CKWebGPUProgram &program,
                                              const CKFFDraw &draw,
                                              const CKFFNativeFragmentKey &key,
                                              WGPUPrimitiveTopology topology)
{
    auto &surface = CurrentSurface();
    auto samplerLayout = draw.ProgramContext->SamplerLayoutPlan.Layout;
    auto &vertexKey = draw.ProgramContext->ShaderKey.VS;
    const bool positionT = vertexKey.GetHasPositionT();
    CKJitVertexShader vs;
    CKJitFragmentShader fs;
    if (!CKFFCompileNativeFragmentProgram(key, samplerLayout, fs))
        return SDL_SetError("WebGPU fragment IR failed");
    if (!CompileVertexProgram(draw, key, vs))
        return SDL_SetError("WebGPU vertex IR failed");
    program.Desc = CKFFBuildProgramInterface(1, 2, FALSE, positionT, samplerLayout);
    for (auto &input : program.Desc.VertexInputs)
        memcpy(program.Layout.defaults[input.Location], input.DefaultValue, 16);
    CKVertexElementDesc elements[20]{};
    CKVertexLayoutDesc layout{};
    if (!CKFFVertexLayout::BuildLayout(draw.VertexFormat, elements, 20, layout))
        return false;
    WGPUVertexAttribute attributes[16];
    if (layout.ElementCount > 16)
        return false;
    for (unsigned i = 0; i < layout.ElementCount; ++i) {
        auto &element = elements[i];
        auto &attribute = attributes[i];
        attribute = WGPU_VERTEX_ATTRIBUTE_INIT;
        attribute.shaderLocation =
            element.Attrib >= CKRST_ATTRIB_INDICES ? element.Attrib - 2 : element.Attrib;
        if (attribute.shaderLocation >= 16)
            return false;
        attribute.offset = element.Offset;
        attribute.format = element.Type == CKRST_ATTRIBTYPE_FLOAT
                               ? WGPUVertexFormat(WGPUVertexFormat_Float32 + element.Count - 1)
                           : element.AsInt ? WGPUVertexFormat_Uint8x4
                                           : WGPUVertexFormat_Unorm8x4;
        program.Layout.attributes[attribute.shaderLocation] = element.Count;
    }
    auto &state = draw.Pipeline;
    program.Layout.clampDepth = !m_SupportsDepthClipControl && !state.DepthClipEnabled;
    program.Layout.nativeClip = m_SupportsClipDistances;
    std::string source;
    if (!CKJitEmitWGSL(vs, fs, program.Layout, source))
        return SDL_SetError("WGSL emission failed for vertex format %x", unsigned(draw.VertexFormat));
    const auto label = std::string("CKFF ") + std::to_string(std::hash<std::string>{}(source)) +
                       " format=" + std::to_string(draw.VertexFormat) +
                       " state=" + std::to_string(state.State.Lo) + "/" + std::to_string(state.State.Mid);
    auto shader = CreateShaderModule(source.c_str(), label.c_str());
    if (!shader)
        return false;
    CreateTextureBindings(m_Device.get(), program);
    WGPUBindGroupLayout groups[] = {m_ConstantLayout.get(), program.Bindings.get()};
    WGPUPipelineLayoutDescriptor layoutDesc = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    layoutDesc.bindGroupLayouts = groups;
    layoutDesc.bindGroupLayoutCount = 2;
    CKWebGPURef<WGPUPipelineLayout> pipelineLayout(
        wgpuDeviceCreatePipelineLayout(m_Device.get(), &layoutDesc), wgpuPipelineLayoutRelease);
    WGPURenderPipelineDescriptor pipelineDesc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    pipelineDesc.layout = pipelineLayout.get();
    WGPUVertexBufferLayout vertexBuffer = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
    vertexBuffer.arrayStride = layout.Stride;
    vertexBuffer.attributes = attributes;
    vertexBuffer.attributeCount = layout.ElementCount;
    pipelineDesc.vertex.module = shader.get();
    pipelineDesc.vertex.entryPoint = CKWebGPUStringView("vs");
    pipelineDesc.vertex.buffers = &vertexBuffer;
    pipelineDesc.vertex.bufferCount = 1;
    const auto [lo, mid, hi] = state.State;
    pipelineDesc.primitive.topology = topology;
    if ((topology == WGPUPrimitiveTopology_LineStrip || topology == WGPUPrimitiveTopology_TriangleStrip) &&
        draw.IndexCount)
        pipelineDesc.primitive.stripIndexFormat =
            draw.Index32 ? WGPUIndexFormat_Uint32 : WGPUIndexFormat_Uint16;
    auto cull = (lo >> 10) & 3;
    pipelineDesc.primitive.frontFace = hi & CKRST_STATE_FRONT_CCW ? WGPUFrontFace_CCW : WGPUFrontFace_CW;
    pipelineDesc.primitive.cullMode = cull == 0   ? WGPUCullMode_None
                                      : cull == 1 ? WGPUCullMode_Front
                                                  : WGPUCullMode_Back;
    pipelineDesc.primitive.unclippedDepth = m_SupportsDepthClipControl && !state.DepthClipEnabled;
    pipelineDesc.multisample.count = surface.Samples;
    pipelineDesc.multisample.alphaToCoverageEnabled =
        surface.Samples > 1 && (lo & CKRST_STATE_ALPHA_COVERAGE);
    WGPUDepthStencilState depthStencil = WGPU_DEPTH_STENCIL_STATE_INIT;
    depthStencil.format =
        surface.DepthOnly ? WGPUTextureFormat_Depth32Float : WGPUTextureFormat_Depth24PlusStencil8;
    depthStencil.depthCompare =
        (lo & CKRST_STATE_DEPTH_TEST) ? WGPUCompareFunction((lo >> 6) & 15) : WGPUCompareFunction_Always;
    depthStencil.depthWriteEnabled = (lo & CKRST_STATE_DEPTH_WRITE) && (lo & CKRST_STATE_DEPTH_TEST)
                                         ? WGPUOptionalBool_True
                                         : WGPUOptionalBool_False;
    if (!surface.DepthOnly && (mid & CKRST_STENCIL_ENABLE)) {
        depthStencil.stencilFront = StencilFace(mid >> 10);
        depthStencil.stencilBack = StencilFace((hi & 65535) ? hi : mid >> 10);
        depthStencil.stencilReadMask = state.StencilReadMask;
        depthStencil.stencilWriteMask = state.StencilWriteMask;
    }
    pipelineDesc.depthStencil = &depthStencil;
    WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
    fragment.module = shader.get();
    fragment.entryPoint = CKWebGPUStringView("fs");
    pipelineDesc.fragment = &fragment;
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = surface.Format;
    color.writeMask = lo & (m_ActiveTarget ? 15 : 7);
    WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
    const unsigned srcColor = (lo >> 16) & 15;
    const unsigned dstColor = (lo >> 20) & 15;
    const unsigned srcAlpha = (lo >> 24) & 15;
    const unsigned dstAlpha = lo >> 28;
    const unsigned colorOp = mid & 7;
    const unsigned alphaOp = (mid >> 3) & 7;
    if (srcColor) {
        blend.color = BlendComponent(srcColor, dstColor, colorOp);
        blend.alpha = BlendComponent(srcAlpha ? srcAlpha : srcColor, srcAlpha ? dstAlpha : dstColor,
                                     alphaOp ? alphaOp : colorOp);
        color.blend = &blend;
    }
    if (!surface.DepthOnly) {
        fragment.targetCount = 1;
        fragment.targets = &color;
    }
    pipelineDesc.label = CKWebGPUStringView(label.c_str());
    program.Pipeline.reset(wgpuDeviceCreateRenderPipeline(m_Device.get(), &pipelineDesc),
                           wgpuRenderPipelineRelease);
    return bool(program.Pipeline);
}
