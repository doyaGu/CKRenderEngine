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

void CKWebGPURasterizerContext::FlushUpload(CKWebGPUUploadStream &stream)
{
    if (!stream.Pending.Size())
        return;
    wgpuQueueWriteBuffer(m_Queue.get(), stream.Buffer.get(), 0, stream.Pending.Begin(),
                         stream.Pending.Size());
    stream.Pending.Resize(0);
    ++m_UploadWrites;
}

CKBYTE *CKWebGPURasterizerContext::ReserveUpload(CKWebGPUUploadStream &stream, WGPUBufferUsage usage,
                                                 unsigned size, unsigned alignment, unsigned bindingSize,
                                                 unsigned &offset)
{
    if (size > INT_MAX - 3)
        return nullptr;
    const unsigned bytes = (size + 3) & ~3u;
    // A dynamic uniform binding spans its entire declared range even when
    // this shader only reads a prefix.
    const unsigned required = XMax(bytes, bindingSize);
    offset = (unsigned(stream.Pending.Size()) + alignment - 1) & ~(alignment - 1);
    if (offset > stream.Capacity || required > stream.Capacity - offset) {
        const unsigned capacity = XMax(1u << 20, required);
        auto next = CreateNativeBuffer(capacity, usage | WGPUBufferUsage_CopyDst);
        if (!next)
            return nullptr;
        // Encoded draws still reference the old buffer until submission.
        FlushUpload(stream);
        stream.Buffer = std::move(next);
        stream.Capacity = capacity;
        stream.Group.reset();
        offset = 0;
    }
    const unsigned start = stream.Pending.Size();
    const unsigned end = offset + bytes;
    if (end > unsigned(stream.Pending.Allocated()))
        stream.Pending.Reserve(int(XMin(stream.Capacity, end * 2)));
    stream.Pending.Resize(int(end));
    auto *base = stream.Pending.Begin();
    if (offset > start)
        memset(base + start, 0, offset - start);
    if (bytes > size)
        memset(base + offset + size, 0, bytes - size);
    return base + offset;
}

bool CKWebGPURasterizerContext::Upload(CKWebGPUUploadStream &stream, WGPUBufferUsage usage,
                                       const void *data, unsigned size, unsigned &offset)
{
    auto *dest = ReserveUpload(stream, usage, size, 4, 0, offset);
    if (!dest)
        return false;
    memcpy(dest, data, size);
    return true;
}

bool CKWebGPURasterizerContext::BindDrawResources(CKWebGPUProgram &program, const CKFFDraw &draw)
{
    auto &stream = m_UploadPages[m_FrameNumber % 3].Constants;
    constexpr unsigned range = 8192;
    const unsigned size = program.Layout.totalRows * 16;
    if (size > range)
        return false;
    unsigned offset;
    auto *bytes = ReserveUpload(stream, WGPUBufferUsage_Uniform, size, m_UniformAlignment, range, offset);
    if (!bytes)
        return false;
    memset(bytes, 0, size);
    for (const auto &uniform : program.Desc.Uniforms) {
        auto &data = (*draw.Constants)[uniform.Slot].Bytes;
        const size_t dst =
            16 * program.Layout.rows[uniform.Stage == CKRST_SHADER_PIXEL][uniform.BufferSlot] +
            uniform.Offset;
        if (dst + uniform.Size() > size)
            return false;
        if (data.Size())
            memcpy(bytes + dst, data.Begin(), XMin(size_t(data.Size()), size_t(uniform.Size())));
    }
    // An insertion can evict samplers chosen for earlier slots of this draw.
    // Keep every handle alive until the bind group owns its references.
    CKWebGPURef<WGPUSampler> activeSamplers[16];
    WGPUBindGroupEntry entries[32];
    auto &key = m_GroupKey;
    key.Reset();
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
    if (program.Groups.Size() >= 128 && !program.Groups.IsHere(key))
        program.Groups.Clear();
    auto &group = program.Groups[key];
    WGPUBindGroupDescriptor groupDesc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    if (!group) {
        groupDesc.layout = program.Bindings.get();
        groupDesc.entries = entries;
        groupDesc.entryCount = count;
        group.reset(wgpuDeviceCreateBindGroup(m_Device.get(), &groupDesc), wgpuBindGroupRelease);
    }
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
    if (m_PassState.Textures != group) {
        wgpuRenderPassEncoderSetBindGroup(m_RenderPass.get(), 1, group.get(), 0, nullptr);
        m_PassState.Textures = group;
    }
    return true;
}
