#include "CKWebGPURasterizerContext.h"
#include "CKVertexLayoutCache.h"
#include "CKFFNativePositionTJit.h"
#include "CKFFNative3dJit.h"

namespace {
WGPUBlendComponent Blend(unsigned src, unsigned dst, unsigned eq) {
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
    WGPUBlendComponent b = WGPU_BLEND_COMPONENT_INIT;
    b.operation = eq >= 1 && eq <= 5 ? WGPUBlendOperation(eq) : WGPUBlendOperation_Add;
    b.srcFactor = (src >= std::size(factors) || eq >= 4) ? WGPUBlendFactor_One : factors[src];
    b.dstFactor = (dst >= std::size(factors) || eq >= 4) ? WGPUBlendFactor_One : factors[dst];
    return b;
}
WGPUStencilFaceState Face(unsigned ops) {
    WGPUStencilFaceState f = WGPU_STENCIL_FACE_STATE_INIT;
    auto op = [](unsigned x) {
        constexpr unsigned codes[] = {1, 1, 2, 3, 5, 6, 4, 7, 8};
        x &= 15;
        return WGPUStencilOperation(x < 9 ? codes[x] : 1);
    };
    f.compare = WGPUCompareFunction(ops & 15);
    f.failOp = op(ops >> 4);
    f.depthFailOp = op(ops >> 8);
    f.passOp = op(ops >> 12);
    return f;
}
} // namespace

bool CKWebGPURasterizerContext::Build(Program &p, const CKFFDraw &draw, const CKFFNativeFragmentKey &key,
                                      WGPUPrimitiveTopology topology) {
    auto &s = Current();
    auto l = draw.ProgramContext->SamplerLayoutPlan.Layout;
    auto &v = draw.ProgramContext->ShaderKey.VS;
    const bool pt = v.GetHasPositionT(), clip = v.GetVertexClipping();
    CKJitVertexShader vs;
    CKJitFragmentShader fs;
    if (!CKFFCompileNativeFragmentProgram(key, l, fs))
        return SDL_SetError("WebGPU fragment IR failed");
    bool ok = pt ? CKFFCompileNativePositionTProgram(key, l, CKRST_SHADER_FORMAT_WGSL, vs, clip)
              : CKFFNativeLitDraw(*draw.Constants)
                  ? CKFFCompileNativeLitProgram(key, l, CKRST_SHADER_FORMAT_WGSL, vs, clip)
                  : CKFFCompileNativeUnlitProgram(key, l, CKRST_SHADER_FORMAT_WGSL, vs, clip);
    if (!ok)
        return SDL_SetError("WebGPU vertex IR failed");
    p.desc = CKFFBuildProgramInterface(1, 2, FALSE, pt, l);
    for (auto &a : p.desc.VertexInputs)
        memcpy(p.layout.defaults[a.Location], a.DefaultValue, 16);
    CKVertexElementDesc elements[20]{};
    CKVertexLayoutDesc layout{};
    if (!CKFFVertexLayout::BuildLayout(draw.VertexFormat, elements, 20, layout))
        return false;
    WGPUVertexAttribute attrs[16];
    if (layout.ElementCount > 16)
        return false;
    for (unsigned i = 0; i < layout.ElementCount; ++i) {
        auto &e = elements[i];
        auto &a = attrs[i];
        a = WGPU_VERTEX_ATTRIBUTE_INIT;
        a.shaderLocation = e.Attrib >= CKRST_ATTRIB_INDICES ? e.Attrib - 2 : e.Attrib;
        if (a.shaderLocation >= 16)
            return false;
        a.offset = e.Offset;
        a.format = e.Type == CKRST_ATTRIBTYPE_FLOAT ? WGPUVertexFormat(WGPUVertexFormat_Float32 + e.Count - 1)
                   : e.AsInt                        ? WGPUVertexFormat_Uint8x4
                                                    : WGPUVertexFormat_Unorm8x4;
        p.layout.attributes[a.shaderLocation] = e.Count;
    }
    auto &state = draw.Pipeline;
    p.layout.clampDepth = !nativeDepth && !state.DepthClipEnabled;
    p.layout.nativeClip = nativeClip;
    std::string src;
    if (!CKJitEmitWGSL(vs, fs, p.layout, src))
        return SDL_SetError("WGSL emission failed for vertex format %x", unsigned(draw.VertexFormat));
    const auto label = std::string("CKFF ") + std::to_string(std::hash<std::string>{}(src)) +
                       " format=" + std::to_string(draw.VertexFormat) + " state=" + std::to_string(state.State.Lo) +
                       "/" + std::to_string(state.State.Mid);
    auto shader = Shader(src.c_str(), label.c_str());
    if (!shader)
        return false;
    WGPUBindGroupLayoutEntry entries[32];
    unsigned count = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (p.layout.textures & (1u << i)) {
            int dim = p.layout.dimensions[i];
            auto &e = entries[count++];
            e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
            e.binding = i * 2;
            e.visibility = WGPUShaderStage_Fragment;
            e.texture.sampleType = dim == 3 ? WGPUTextureSampleType_Depth : WGPUTextureSampleType_Float;
            e.texture.viewDimension = dim == 1   ? WGPUTextureViewDimension_Cube
                                      : dim == 2 ? WGPUTextureViewDimension_3D
                                                 : WGPUTextureViewDimension_2D;
            if (p.layout.samplers & (1u << i)) {
                auto &sam = entries[count++];
                sam = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
                sam.binding = i * 2 + 1;
                sam.visibility = e.visibility;
                sam.sampler.type = dim == 3 ? WGPUSamplerBindingType_Comparison : WGPUSamplerBindingType_Filtering;
            }
        }
    WGPUBindGroupLayoutDescriptor bd = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    bd.entries = entries;
    bd.entryCount = count;
    p.bindings.reset(wgpuDeviceCreateBindGroupLayout(device.get(), &bd), wgpuBindGroupLayoutRelease);
    WGPUBindGroupLayout groups[] = {constantLayout.get(), p.bindings.get()};
    WGPUPipelineLayoutDescriptor pd = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
    pd.bindGroupLayouts = groups;
    pd.bindGroupLayoutCount = 2;
    Ref<WGPUPipelineLayout> pl(wgpuDeviceCreatePipelineLayout(device.get(), &pd), wgpuPipelineLayoutRelease);
    WGPURenderPipelineDescriptor d = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
    d.layout = pl.get();
    WGPUVertexBufferLayout vb = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
    vb.arrayStride = layout.Stride;
    vb.attributes = attrs;
    vb.attributeCount = layout.ElementCount;
    d.vertex.module = shader.get();
    d.vertex.entryPoint = StringView("vs");
    d.vertex.buffers = &vb;
    d.vertex.bufferCount = 1;
    const auto [lo, mid, hi] = state.State;
    d.primitive.topology = topology;
    if ((topology == WGPUPrimitiveTopology_LineStrip || topology == WGPUPrimitiveTopology_TriangleStrip) &&
        draw.IndexCount)
        d.primitive.stripIndexFormat = draw.Index32 ? WGPUIndexFormat_Uint32 : WGPUIndexFormat_Uint16;
    auto cull = (lo >> 10) & 3;
    d.primitive.frontFace = hi & CKRST_STATE_FRONT_CCW ? WGPUFrontFace_CCW : WGPUFrontFace_CW;
    d.primitive.cullMode = cull == 0 ? WGPUCullMode_None : cull == 1 ? WGPUCullMode_Front : WGPUCullMode_Back;
    d.primitive.unclippedDepth = nativeDepth && !state.DepthClipEnabled;
    d.multisample.count = s.samples;
    d.multisample.alphaToCoverageEnabled = s.samples > 1 && (lo & CKRST_STATE_ALPHA_COVERAGE);
    WGPUDepthStencilState z = WGPU_DEPTH_STENCIL_STATE_INIT;
    z.format = s.depthOnly ? WGPUTextureFormat_Depth32Float : WGPUTextureFormat_Depth24PlusStencil8;
    z.depthCompare = (lo & CKRST_STATE_DEPTH_TEST) ? WGPUCompareFunction((lo >> 6) & 15) : WGPUCompareFunction_Always;
    z.depthWriteEnabled = (lo & CKRST_STATE_DEPTH_WRITE) && (lo & CKRST_STATE_DEPTH_TEST) ? WGPUOptionalBool_True
                                                                                          : WGPUOptionalBool_False;
    if (!s.depthOnly && (mid & CKRST_STENCIL_ENABLE)) {
        z.stencilFront = Face(mid >> 10);
        z.stencilBack = Face((hi & 65535) ? hi : mid >> 10);
        z.stencilReadMask = state.StencilReadMask;
        z.stencilWriteMask = state.StencilWriteMask;
    }
    d.depthStencil = &z;
    WGPUFragmentState f = WGPU_FRAGMENT_STATE_INIT;
    f.module = shader.get();
    f.entryPoint = StringView("fs");
    d.fragment = &f;
    WGPUColorTargetState color = WGPU_COLOR_TARGET_STATE_INIT;
    color.format = s.format;
    color.writeMask = lo & (target ? 15 : 7);
    WGPUBlendState blend = WGPU_BLEND_STATE_INIT;
    unsigned a = (lo >> 16) & 15, b = (lo >> 20) & 15, aa = (lo >> 24) & 15, ab = lo >> 28, eq = mid & 7,
             eqA = (mid >> 3) & 7;
    if (a) {
        blend.color = Blend(a, b, eq);
        blend.alpha = Blend(aa ? aa : a, aa ? ab : b, eqA ? eqA : eq);
        color.blend = &blend;
    }
    if (!s.depthOnly) {
        f.targetCount = 1;
        f.targets = &color;
    }
    d.label = StringView(label.c_str());
    p.pipeline.reset(wgpuDeviceCreateRenderPipeline(device.get(), &d), wgpuRenderPipelineRelease);
    return bool(p.pipeline);
}

Ref<WGPUSampler> CKWebGPURasterizerContext::Sampler(const CKSamplerDesc &d, bool comparison) {
    for (auto &[desc, s] : samplers)
        if (!memcmp(&desc, &d, sizeof(d)))
            return s;
    WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
    auto addr = [](auto m) {
        return m == CKRST_ADDRESS_WRAP     ? WGPUAddressMode_Repeat
               : m == CKRST_ADDRESS_MIRROR ? WGPUAddressMode_MirrorRepeat
                                           : WGPUAddressMode_ClampToEdge;
    };
    sd.addressModeU = addr(d.AddressU);
    sd.addressModeV = addr(d.AddressV);
    sd.addressModeW = addr(d.AddressW);
    sd.minFilter = d.MinFilter == CKRST_FILTER_NEAREST ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
    sd.magFilter = d.MagFilter == CKRST_FILTER_NEAREST ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
    sd.mipmapFilter = (d.MipFilter == CKRST_FILTER_NEAREST || d.MipFilter == CKRST_FILTER_MIPNEAREST)
                          ? WGPUMipmapFilterMode_Nearest
                          : WGPUMipmapFilterMode_Linear;
    sd.lodMinClamp = float(d.MinMipLevel);
    sd.lodMaxClamp = d.MipFilter == CKRST_FILTER_NONE ? sd.lodMinClamp : 32.f;
    if ((d.MinFilter == CKRST_FILTER_ANISOTROPIC || d.MagFilter == CKRST_FILTER_ANISOTROPIC) && d.MaxAnisotropy > 1) {
        sd.minFilter = sd.magFilter = WGPUFilterMode_Linear;
        sd.mipmapFilter = WGPUMipmapFilterMode_Linear;
        sd.maxAnisotropy = uint16_t(std::min(unsigned(d.MaxAnisotropy), 16u));
    }
    if (comparison) {
        constexpr unsigned table[] = {8, 2, 4, 3, 7, 5, 6, 1, 8};
        sd.compare = WGPUCompareFunction(table[d.CompareFunc]);
    }
    Ref<WGPUSampler> result(wgpuDeviceCreateSampler(device.get(), &sd), wgpuSamplerRelease);
    if (samplers.size() >= 256)
        samplers.clear();
    samplers.emplace_back(d, result);
    return result;
}

unsigned CKWebGPURasterizerContext::Upload(Stream &stream, WGPUBufferUsage usage, const void *data, unsigned size,
                                           unsigned align) {
    size_t offset = (stream.offset + align - 1) & ~size_t(align - 1);
    unsigned bytes = (size + 3) & ~3u;
    if (offset + bytes > stream.capacity) {
        stream.capacity = std::max(1u << 20, bytes);
        stream.buffer = NewBuffer(stream.capacity, usage | WGPUBufferUsage_CopyDst);
        stream.group.reset();
        offset = 0;
    }
    if (size & ~3u)
        wgpuQueueWriteBuffer(queue.get(), stream.buffer.get(), offset, data, size & ~3u);
    if (size % 4) {
        unsigned tail = 0;
        memcpy(&tail, static_cast<const char *>(data) + (size & ~3u), size % 4);
        wgpuQueueWriteBuffer(queue.get(), stream.buffer.get(), offset + (size & ~3u), &tail, 4);
    }
    stream.offset = offset + bytes;
    return unsigned(offset);
}

bool CKWebGPURasterizerContext::Bind(Program &p, const CKFFDraw &draw) {
    auto &stream = pages[m_FrameNumber % 3].constants;
    constexpr unsigned range = 8192;
    if (p.layout.totalRows * 16 > range)
        return false;
    unsigned char bytes[range]{};
    for (const auto &b : p.desc.Uniforms) {
        auto &v = (*draw.Constants)[b.Slot].Bytes;
        size_t offset = 16 * p.layout.rows[b.Stage == CKRST_SHADER_PIXEL][b.BufferSlot] + b.Offset;
        if (offset + b.Size() > range)
            return false;
        if (v.Size())
            memcpy(bytes + offset, v.Begin(), std::min(size_t(v.Size()), size_t(b.Size())));
    }
    // An insertion can evict samplers chosen for earlier slots of this draw.
    // Keep every handle alive until the bind group owns its references.
    std::array<Ref<WGPUSampler>, 16> activeSamplers;
    WGPUBindGroupEntry entries[32];
    std::vector<unsigned> key;
    unsigned count = 0;
    for (unsigned i = 0; i < 16; i++)
        if (p.layout.textures & (1u << i)) {
            auto &slot = draw.Textures->NativeBindings[i];
            auto it = textures.find(slot.Texture);
            if (it == textures.end() || it->second.name == Current().color || it->second.name == Current().depth)
                return false;
            auto &t = it->second;
            auto &d = slot.Sampler;
            const auto &decl = p.desc.Samplers[i];
            auto meta = bytes + 16 * p.layout.rows[1][decl.MetadataBufferSlot];
            float rgba[] = {float((d.BorderColor >> 16) & 255) / 255, float((d.BorderColor >> 8) & 255) / 255,
                            float(d.BorderColor & 255) / 255, float(d.BorderColor >> 24) / 255};
            float info[] = {float(unsigned(d.AddressU) | (unsigned(d.AddressV) << 4) | (unsigned(d.AddressW) << 8)),
                            float(d.MinFilter), float(d.MagFilter),
                            float(CKFFPackNativeSamplerLod(d.MipFilter, d.MaxAnisotropy, t.cube ? d.MinMipLevel : 0,
                                                           t.cube ? t.levels : 1, t.cube && d.MaxAnisotropy > 1))};
            memcpy(meta + decl.BorderColorOffset, rgba, 16);
            memcpy(meta + decl.SamplerStateOffset, info, 16);
            auto &e = entries[count++];
            e = WGPU_BIND_GROUP_ENTRY_INIT;
            e.binding = i * 2;
            e.textureView = t.view.get();
            key.push_back(slot.Texture);
            if (p.layout.samplers & (1u << i)) {
                auto &sam = entries[count++];
                sam = WGPU_BIND_GROUP_ENTRY_INIT;
                sam.binding = i * 2 + 1;
                // The cube IR performs its own anisotropic taps. Hardware filtering
                // the taps again would cross face boundaries.
                auto desc = d;
                if (t.cube && d.MaxAnisotropy > 1 && d.MinFilter == CKRST_FILTER_ANISOTROPIC) {
                    desc.MinFilter = desc.MagFilter = desc.MipFilter = CKRST_FILTER_NEAREST;
                    desc.MinMipLevel = 0;
                    desc.MaxAnisotropy = 1;
                }
                if (p.layout.dimensions[i] != 3)
                    desc.CompareFunc = CKRST_COMPARE_NONE;
                activeSamplers[i] = Sampler(desc, p.layout.dimensions[i] == 3);
                if (!activeSamplers[i])
                    return false;
                sam.sampler = activeSamplers[i].get();
                auto pos = key.size();
                key.resize(pos + (sizeof(d) + sizeof(unsigned) - 1) / sizeof(unsigned));
                memcpy(key.data() + pos, &d, sizeof(d));
            }
        }
    if (p.groups.size() >= 128)
        p.groups.clear();
    auto &group = p.groups[key];
    WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    if (!group) {
        bd.layout = p.bindings.get();
        bd.entries = entries;
        bd.entryCount = count;
        group.reset(wgpuDeviceCreateBindGroup(device.get(), &bd), wgpuBindGroupRelease);
    }
    // The dynamic binding spans the full uniform range even for small draws.
    if (stream.offset + alignment + range > stream.capacity)
        stream.capacity = 0;
    auto offset = Upload(stream, WGPUBufferUsage_Uniform, bytes, p.layout.totalRows * 16, alignment);
    if (!stream.group) {
        WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
        entry.binding = 0;
        entry.buffer = stream.buffer.get();
        entry.size = range;
        bd.layout = constantLayout.get();
        bd.entries = &entry;
        bd.entryCount = 1;
        stream.group.reset(wgpuDeviceCreateBindGroup(device.get(), &bd), wgpuBindGroupRelease);
    }
    wgpuRenderPassEncoderSetBindGroup(pass.get(), 0, stream.group.get(), 1, &offset);
    wgpuRenderPassEncoderSetBindGroup(pass.get(), 1, group.get(), 0, nullptr);
    return true;
}
