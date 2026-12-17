#include "CKWebGPURasterizerContext.h"
#include "CKFFShaderABI.h"
#include "XUtil.h"

#include <cstring>

CKWebGPURef<WGPUSampler> CKWebGPURasterizerContext::Sampler(const CKSamplerDesc &desc, bool comparison)
{
    for (int i = 0; i < m_Samplers.Size(); ++i)
        if (!std::memcmp(&m_Samplers[i].Desc, &desc, sizeof(desc)))
            return m_Samplers[i].Handle;
    WGPUSamplerDescriptor samplerDesc = WGPU_SAMPLER_DESCRIPTOR_INIT;
    auto addressMode = [](auto mode) {
        return mode == CKRST_ADDRESS_WRAP     ? WGPUAddressMode_Repeat
               : mode == CKRST_ADDRESS_MIRROR ? WGPUAddressMode_MirrorRepeat
                                              : WGPUAddressMode_ClampToEdge;
    };
    samplerDesc.addressModeU = addressMode(desc.AddressU);
    samplerDesc.addressModeV = addressMode(desc.AddressV);
    samplerDesc.addressModeW = addressMode(desc.AddressW);
    samplerDesc.minFilter =
        desc.MinFilter == CKRST_FILTER_NEAREST ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
    samplerDesc.magFilter =
        desc.MagFilter == CKRST_FILTER_NEAREST ? WGPUFilterMode_Nearest : WGPUFilterMode_Linear;
    samplerDesc.mipmapFilter =
        (desc.MipFilter == CKRST_FILTER_NEAREST || desc.MipFilter == CKRST_FILTER_MIPNEAREST)
            ? WGPUMipmapFilterMode_Nearest
            : WGPUMipmapFilterMode_Linear;
    samplerDesc.lodMinClamp = float(desc.MinMipLevel);
    samplerDesc.lodMaxClamp = desc.MipFilter == CKRST_FILTER_NONE ? samplerDesc.lodMinClamp : 32.f;
    if ((desc.MinFilter == CKRST_FILTER_ANISOTROPIC || desc.MagFilter == CKRST_FILTER_ANISOTROPIC) &&
        desc.MaxAnisotropy > 1) {
        samplerDesc.minFilter = samplerDesc.magFilter = WGPUFilterMode_Linear;
        samplerDesc.mipmapFilter = WGPUMipmapFilterMode_Linear;
        samplerDesc.maxAnisotropy = uint16_t(XMin(unsigned(desc.MaxAnisotropy), 16u));
    }
    if (comparison) {
        constexpr unsigned table[] = {8, 2, 4, 3, 7, 5, 6, 1, 8};
        samplerDesc.compare = WGPUCompareFunction(table[desc.CompareFunc]);
    }
    CKWebGPURef<WGPUSampler> result(wgpuDeviceCreateSampler(m_Device.get(), &samplerDesc),
                                    wgpuSamplerRelease);
    if (m_Samplers.Size() >= 256)
        m_Samplers.Clear();
    m_Samplers.PushBack({desc, result});
    return result;
}

unsigned CKWebGPURasterizerContext::Upload(CKWebGPUUploadStream &stream, WGPUBufferUsage usage,
                                           const void *data, unsigned size, unsigned alignment)
{
    size_t offset = (stream.Offset + alignment - 1) & ~size_t(alignment - 1);
    unsigned bytes = (size + 3) & ~3u;
    if (offset + bytes > stream.Capacity) {
        stream.Capacity = XMax(1u << 20, bytes);
        stream.Buffer = CreateNativeBuffer(stream.Capacity, usage | WGPUBufferUsage_CopyDst);
        stream.Group.reset();
        offset = 0;
    }
    if (size & ~3u)
        wgpuQueueWriteBuffer(m_Queue.get(), stream.Buffer.get(), offset, data, size & ~3u);
    if (size % 4) {
        unsigned tail = 0;
        memcpy(&tail, static_cast<const char *>(data) + (size & ~3u), size % 4);
        wgpuQueueWriteBuffer(m_Queue.get(), stream.Buffer.get(), offset + (size & ~3u), &tail, 4);
    }
    stream.Offset = offset + bytes;
    return unsigned(offset);
}

bool CKWebGPURasterizerContext::BindDrawResources(CKWebGPUProgram &program, const CKFFDraw &draw)
{
    auto &stream = m_UploadPages[m_FrameNumber % 3].Constants;
    constexpr unsigned range = 8192;
    if (program.Layout.totalRows * 16 > range)
        return false;
    unsigned char bytes[range]{};
    for (const auto &uniform : program.Desc.Uniforms) {
        auto &data = (*draw.Constants)[uniform.Slot].Bytes;
        size_t offset = 16 * program.Layout.rows[uniform.Stage == CKRST_SHADER_PIXEL][uniform.BufferSlot] +
                        uniform.Offset;
        if (offset + uniform.Size() > range)
            return false;
        if (data.Size())
            memcpy(bytes + offset, data.Begin(), XMin(size_t(data.Size()), size_t(uniform.Size())));
    }
    // An insertion can evict samplers chosen for earlier slots of this draw.
    // Keep every handle alive until the bind group owns its references.
    CKWebGPURef<WGPUSampler> activeSamplers[16];
    WGPUBindGroupEntry entries[32];
    CKWebGPUKey key;
    unsigned count = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (!(program.Layout.textures & (1u << i)))
            continue;

        auto &slot = draw.Textures->NativeBindings[i];
        const auto *texture = m_Textures.FindPtr(slot.Texture);
        if (!texture || texture->Name == CurrentSurface().Color || texture->Name == CurrentSurface().Depth)
            return false;
        auto &sampler = slot.Sampler;
        const auto &decl = program.Desc.Samplers[i];
        auto metadata = bytes + 16 * program.Layout.rows[1][decl.MetadataBufferSlot];
        float rgba[] = {float((sampler.BorderColor >> 16) & 255) / 255,
                        float((sampler.BorderColor >> 8) & 255) / 255,
                        float(sampler.BorderColor & 255) / 255, float(sampler.BorderColor >> 24) / 255};
        float info[] = {float(unsigned(sampler.AddressU) | (unsigned(sampler.AddressV) << 4) |
                              (unsigned(sampler.AddressW) << 8)),
                        float(sampler.MinFilter), float(sampler.MagFilter),
                        float(CKFFPackNativeSamplerLod(sampler.MipFilter, sampler.MaxAnisotropy,
                                                       texture->Cube ? sampler.MinMipLevel : 0,
                                                       texture->Cube ? texture->Levels : 1,
                                                       texture->Cube && sampler.MaxAnisotropy > 1))};
        // Match SDL_GPU's cube metadata. Cube samplers have no border color.
        const float bounds[] = {0, 0, float(CurrentSurface().Width), float(CurrentSurface().Height)};
        memcpy(metadata + decl.BorderColorOffset, texture->Cube ? bounds : rgba, sizeof(rgba));
        memcpy(metadata + decl.SamplerStateOffset, info, 16);
        auto &textureEntry = entries[count++];
        textureEntry = WGPU_BIND_GROUP_ENTRY_INIT;
        textureEntry.binding = i * 2;
        textureEntry.textureView = texture->View.get();
        key.Append(slot.Texture);
        if (program.Layout.samplers & (1u << i)) {
            auto &samplerEntry = entries[count++];
            samplerEntry = WGPU_BIND_GROUP_ENTRY_INIT;
            samplerEntry.binding = i * 2 + 1;
            // The cube IR performs its own anisotropic taps. Hardware filtering
            // the taps again would cross face boundaries.
            auto desc = sampler;
            if (texture->Cube && sampler.MaxAnisotropy > 1 &&
                sampler.MinFilter == CKRST_FILTER_ANISOTROPIC) {
                desc.MinFilter = desc.MagFilter = desc.MipFilter = CKRST_FILTER_NEAREST;
                desc.MinMipLevel = 0;
                desc.MaxAnisotropy = 1;
            }
            if (program.Layout.dimensions[i] != 3)
                desc.CompareFunc = CKRST_COMPARE_NONE;
            activeSamplers[i] = Sampler(desc, program.Layout.dimensions[i] == 3);
            if (!activeSamplers[i])
                return false;
            samplerEntry.sampler = activeSamplers[i].get();
            key.Append(sampler);
        }
    }
    if (program.Groups.Size() >= 128)
        program.Groups.Clear();
    auto &group = program.Groups[key];
    WGPUBindGroupDescriptor groupDesc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    if (!group) {
        groupDesc.layout = program.Bindings.get();
        groupDesc.entries = entries;
        groupDesc.entryCount = count;
        group.reset(wgpuDeviceCreateBindGroup(m_Device.get(), &groupDesc), wgpuBindGroupRelease);
    }
    // The dynamic binding spans the full uniform range even for small draws.
    if (stream.Offset + m_UniformAlignment + range > stream.Capacity)
        stream.Capacity = 0;
    auto offset =
        Upload(stream, WGPUBufferUsage_Uniform, bytes, program.Layout.totalRows * 16, m_UniformAlignment);
    if (!stream.Group) {
        WGPUBindGroupEntry entry = WGPU_BIND_GROUP_ENTRY_INIT;
        entry.binding = 0;
        entry.buffer = stream.Buffer.get();
        entry.size = range;
        groupDesc.layout = m_ConstantLayout.get();
        groupDesc.entries = &entry;
        groupDesc.entryCount = 1;
        stream.Group.reset(wgpuDeviceCreateBindGroup(m_Device.get(), &groupDesc), wgpuBindGroupRelease);
    }
    wgpuRenderPassEncoderSetBindGroup(m_RenderPass.get(), 0, stream.Group.get(), 1, &offset);
    wgpuRenderPassEncoderSetBindGroup(m_RenderPass.get(), 1, group.get(), 0, nullptr);
    return true;
}
