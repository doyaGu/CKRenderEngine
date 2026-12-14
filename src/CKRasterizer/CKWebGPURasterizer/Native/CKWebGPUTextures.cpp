#include "CKWebGPURasterizerContext.h"
#include "CKFFImage.h"
#include "CKFFTextureData.h"

#include <algorithm>
#include <cstring>

CKWebGPURef<WGPUTexture> CKWebGPURasterizerContext::CreateNativeTexture(int width,
                                                                        int height,
                                                                        int layers,
                                                                        int levels,
                                                                        int samples,
                                                                        WGPUTextureFormat format,
                                                                        WGPUTextureUsage usage,
                                                                        bool volume)
{
    WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    desc.dimension = volume ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
    desc.size = {unsigned(width), unsigned(height), unsigned(layers)};
    desc.mipLevelCount = levels;
    desc.sampleCount = samples;
    desc.format = format;
    desc.usage = usage;
    return {wgpuDeviceCreateTexture(m_Device.get(), &desc), wgpuTextureRelease};
}

CKWebGPURef<WGPUTextureView> CKWebGPURasterizerContext::CreateTextureView(WGPUTexture texture,
                                                                          int level,
                                                                          int slice,
                                                                          bool cube)
{
    WGPUTextureViewDescriptor desc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    desc.baseMipLevel = level;
    desc.mipLevelCount = 1;
    desc.baseArrayLayer = slice;
    desc.arrayLayerCount = cube ? 6 : 1;
    desc.dimension = cube ? WGPUTextureViewDimension_Cube
                     : wgpuTextureGetDimension(texture) == WGPUTextureDimension_3D
                         ? WGPUTextureViewDimension_3D
                         : WGPUTextureViewDimension_2D;
    return {wgpuTextureCreateView(texture, &desc), wgpuTextureViewRelease};
}

CKBOOL CKWebGPURasterizerContext::CreateTexture(const CKTextureDesc *desc, CKDWORD *out)
{
    return StoreTexture(desc, nullptr, out);
}

CKBOOL CKWebGPURasterizerContext::ImportTexture(const CKTextureDesc *desc,
                                                const CKTextureImportDesc *source,
                                                CKDWORD *out)
{
    if (out)
        *out = 0;
    if (!source || source->Type != CKWEBGPU_TEXTURE_GUID || !source->Data ||
        source->DataSize != sizeof(CKWebGPUTextureImportData))
        return FALSE;
    return StoreTexture(desc, static_cast<const CKWebGPUTextureImportData *>(source->Data), out);
}

bool CKWebGPURasterizerContext::StoreTexture(const CKTextureDesc *desc,
                                             const CKWebGPUTextureImportData *external,
                                             CKDWORD *out)
{
    if (out)
        *out = 0;
    if (!Ready() || !desc || !out)
        return false;
    CKTextureDesc data = *desc;
    data.Flags |= CKRST_TEXTURE_VALID;
    if (!data.Depth)
        data.Depth = 1;
    if (!data.MipMapCount)
        data.MipMapCount = 1;
    CKWebGPUTexture texture;
    const bool cube = data.Flags & CKRST_TEXTURE_CUBEMAP;
    const bool volume = data.Flags & CKRST_TEXTURE_VOLUMEMAP;
    const bool depth = data.Flags & CKRST_TEXTURE_DEPTHSTENCIL;
    const bool render = data.Flags & CKRST_TEXTURE_RENDERTARGET;
    const unsigned samples = CKRSTTextureMSAASamples(data.Flags);
    const auto pixel = VxImageDesc2PixelFormat(data.Format);
    texture.Cube = cube;
    texture.Volume = volume;
    texture.Width = data.Format.Width;
    texture.Height = data.Format.Height;
    texture.Depth = volume ? int(data.Depth) : 1;
    texture.GenerateMips = data.MipMapCount == CKRST_MIPMAP_GENERATE;
    int limit = cube ? m_MaxCubeSize : volume ? m_MaxVolumeSize : int(m_Caps.MaxTextureSize);
    if (texture.Width <= 0 || texture.Height <= 0 || texture.Width > limit || texture.Height > limit ||
        texture.Depth <= 0 || texture.Depth > limit ||
        (cube && (volume || texture.Width != texture.Height)) ||
        (depth && (cube || volume || texture.GenerateMips)) || (!depth && pixel == UNKNOWN_PF) ||
        (!volume && data.Depth != 1) ||
        (render && (texture.Width > m_MaxTargetSize || texture.Height > m_MaxTargetSize)) ||
        !SupportsSamples(samples) ||
        (data.Flags & CKRST_TEXTURE_MSAA_MASK) != CKRSTTextureMSAAFlag(samples) ||
        (samples > 1 && (external || cube || volume || !render || depth))) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return false;
    }
    int levels = 1;
    for (int extent = std::max({texture.Width, texture.Height, texture.Depth}); extent > 1; extent >>= 1)
        ++levels;
    if (!texture.GenerateMips && data.MipMapCount > unsigned(levels))
        return false;
    texture.Levels = texture.GenerateMips ? levels : int(data.MipMapCount);
    if (depth)
        texture.Format = WGPUTextureFormat_Depth32Float;
    else if (pixel == _16_V8U8 || pixel == _32_V16U16)
        texture.Format = WGPUTextureFormat_RG8Snorm;
    else if (m_SupportsBC && !render && !volume && !texture.GenerateMips &&
             !(texture.Width % 4 || texture.Height % 4)) {
        if (pixel == _DXT1)
            texture.Format = WGPUTextureFormat_BC1RGBAUnorm;
        if (pixel == _DXT3)
            texture.Format = WGPUTextureFormat_BC2RGBAUnorm;
        if (pixel == _DXT5)
            texture.Format = WGPUTextureFormat_BC3RGBAUnorm;
    }
    WGPUTextureUsage usage = WGPUTextureUsage_TextureBinding;
    if (depth || render || texture.GenerateMips ||
        (!external && texture.Format == WGPUTextureFormat_BGRA8Unorm))
        usage |= WGPUTextureUsage_RenderAttachment;
    if (!depth)
        usage |= WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    if (external) {
        auto tex = external->Texture;
        if (external->Device != m_Device.get() || !tex ||
            wgpuTextureGetWidth(tex) != unsigned(texture.Width) ||
            wgpuTextureGetHeight(tex) != unsigned(texture.Height) ||
            wgpuTextureGetDepthOrArrayLayers(tex) != unsigned(cube ? 6 : texture.Depth) ||
            wgpuTextureGetMipLevelCount(tex) != unsigned(texture.Levels) ||
            wgpuTextureGetSampleCount(tex) != 1 ||
            wgpuTextureGetDimension(tex) != (volume ? WGPUTextureDimension_3D : WGPUTextureDimension_2D) ||
            (wgpuTextureGetUsage(tex) & (usage & ~WGPUTextureUsage_CopyDst)) !=
                (usage & ~WGPUTextureUsage_CopyDst))
            return false;
        if (wgpuTextureGetFormat(tex) == WGPUTextureFormat_RGBA8Unorm &&
            texture.Format == WGPUTextureFormat_BGRA8Unorm)
            texture.Format = WGPUTextureFormat_RGBA8Unorm;
        if (wgpuTextureGetFormat(tex) != texture.Format)
            return false;
        wgpuTextureAddRef(tex);
        texture.Name.reset(tex, wgpuTextureRelease);
    } else
        texture.Name = CreateNativeTexture(texture.Width, texture.Height, cube ? 6 : texture.Depth,
                                           texture.Levels, 1, texture.Format, usage, volume);
    if (!texture.Name)
        return false;
    WGPUTextureViewDescriptor view = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    view.dimension = cube     ? WGPUTextureViewDimension_Cube
                     : volume ? WGPUTextureViewDimension_3D
                              : WGPUTextureViewDimension_2D;
    texture.View.reset(wgpuTextureCreateView(texture.Name.get(), &view), wgpuTextureViewRelease);
    CKDWORD handle = AllocateHandle();
    if (!texture.View || !handle || !m_PublicResources.InsertTexture(handle, data))
        return false;
    m_Textures.emplace(handle, std::move(texture));
    *out = handle;
    return true;
}

void CKWebGPURasterizerContext::GenerateMips(CKWebGPUTexture &texture)
{
    if (!texture.GenerateMips)
        return;
    for (int i = 1; i < texture.Levels; i++) {
        CKWebGPUSurface dst;
        dst.Width = std::max(1, texture.Width >> i);
        dst.Height = std::max(1, texture.Height >> i);
        dst.Format = texture.Format;
        int count = texture.Cube ? 6 : std::max(1, texture.Depth >> i);
        for (int layer = 0; layer < count; ++layer) {
            auto src = CreateTextureView(texture.Name.get(), i - 1, texture.Cube ? layer : 0);
            dst.View = CreateTextureView(texture.Name.get(), i, texture.Cube ? layer : 0);
            if (texture.Volume)
                dst.Slice = layer;
            CKWebGPUScreenParams params{};
            params.Extra[0] = (layer + 0.5f) / count;
            DrawScreenPass(dst, src.get(), texture.Volume ? "mip3" : "mip", params,
                           CKFFMakeRect(dst.Width, dst.Height));
        }
    }
}

CKBOOL CKWebGPURasterizerContext::LoadTexture(CKDWORD handle,
                                              const VxImageDescEx &image,
                                              int mip,
                                              CKRST_CUBEFACE face,
                                              const CKRECT *region)
{
    if (!Ready())
        return FALSE;
    auto it = m_Textures.find(handle);
    if (it == m_Textures.end()) {
        RecordDiagnostic(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    CKWebGPUTexture &texture = it->second;
    if (m_BackBufferTexture && texture.Name == m_BackBuffer.Color) {
        RecordDiagnostic(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    if (!image.Image || mip < 0 || mip >= texture.Levels || (mip && texture.GenerateMips))
        return FALSE;
    const int width = std::max(1, texture.Width >> mip), height = std::max(1, texture.Height >> mip);
    const int imageWidth = image.Width, imageHeight = image.Height;
    CKRECT rect = region ? *region : CKFFMakeRect(imageWidth, imageHeight);
    const int layers = texture.Cube ? 6 : std::max(1, texture.Depth >> mip);
    if (unsigned(face) >= unsigned(layers) || !CKFFValidateRect(&rect, width, height) ||
        rect.right - rect.left != imageWidth || rect.bottom - rect.top != imageHeight ||
        size_t(imageWidth) * imageHeight > INT_MAX / 4)
        return FALSE;
    const auto src = VxImageDesc2PixelFormat(image);
    const auto dst = VxImageDesc2PixelFormat(m_PublicResources.FindTexture(handle)->Format);
    Submit();
    const int block = texture.Format == WGPUTextureFormat_BC1RGBAUnorm ? 8
                      : (texture.Format == WGPUTextureFormat_BC2RGBAUnorm ||
                         texture.Format == WGPUTextureFormat_BC3RGBAUnorm)
                          ? 16
                          : 0;
    WGPUTexelCopyTextureInfo dest = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dest.texture = texture.Name.get();
    dest.mipLevel = mip;
    dest.origin = {unsigned(rect.left), unsigned(rect.top), unsigned(face)};
    WGPUExtent3D extent = {unsigned(imageWidth), unsigned(imageHeight), 1};
    WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    XArray<CKBYTE> pixels;
    bool depth = texture.Format == WGPUTextureFormat_Depth32Float;
    CKWebGPURef<WGPUTexture> tmp;
    if (block) {
        unsigned stride = ((imageWidth + 3) / 4) * block;
        if (src != dst || (rect.left | rect.top) % 4 || (imageWidth % 4 && rect.right != width) ||
            (imageHeight % 4 && rect.bottom != height))
            return FALSE;
        extent.width = (imageWidth + 3) & ~3u;
        extent.height = (imageHeight + 3) & ~3u;
        pixels.Resize(stride * (extent.height / 4));
        if (image.TotalImageSize > 0 && image.TotalImageSize < pixels.Size())
            return FALSE;
        memcpy(pixels.Begin(), image.Image, pixels.Size());
        layout.bytesPerRow = stride;
    } else {
        int bytes = 4;
        if (src == _DXT1 || src == _DXT2 || src == _DXT3 || src == _DXT4 || src == _DXT5) {
            if (!CKFFDecodeDXT(image, pixels))
                return FALSE;
        } else {
            const int row = imageWidth * (image.BitsPerPixel / 8);
            const ptrdiff_t pitch = image.BytesPerLine ? image.BytesPerLine : row;
            if (!row || (pitch < row && pitch > -row))
                return FALSE;
            if (depth) {
                if (image.BitsPerPixel != 32)
                    return FALSE;
                tmp = CreateNativeTexture(imageWidth, imageHeight, 1, 1, 1, WGPUTextureFormat_R32Float,
                                          WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst);
                dest.texture = tmp.get();
                dest.mipLevel = 0;
                dest.origin = {};
                pixels.Resize(imageWidth * imageHeight * 4);
                for (int y = 0; y < imageHeight; y++)
                    for (int x = 0; x < imageWidth; x++) {
                        uint32_t z;
                        memcpy(&z, image.Image + y * pitch + 4 * x, 4);
                        float f = float(z) / 4294967295.f;
                        memcpy(pixels.Begin() + 4 * (y * imageWidth + x), &f, 4);
                    }
            } else if (dst == _16_V8U8 || dst == _32_V16U16) {
                if (src != dst)
                    return FALSE;
                bytes = 2;
                pixels.Resize(imageWidth * imageHeight * 2);
                for (int y = 0; y < imageHeight; y++)
                    for (int x = 0; x < 2 * imageWidth; x++)
                        pixels[y * imageWidth * 2 + x] =
                            image.Image[y * pitch + (src == _16_V8U8 ? x : x * 2 + 1)];
            } else if (src == _16_L6V5U5 || src == _32_X8L8V8U8) {
                if (src != dst)
                    return FALSE;
                CKFFUnpackBump(image, pitch, pixels);
                for (int i = 0; i < imageWidth * imageHeight * 4; i += 4)
                    std::swap(pixels[i], pixels[i + 2]);
            } else {
                VxImageDescEx input = image, output;
                input.BytesPerLine = int(pitch);
                pixels.Resize(imageWidth * imageHeight * 4);
                VxPixelFormat2ImageDesc(_32_ARGB8888, output);
                output.Width = imageWidth;
                output.Height = imageHeight;
                output.BytesPerLine = imageWidth * 4;
                output.Image = pixels.Begin();
                VxDoBlit(input, output);
            }
        }
        if (texture.Format == WGPUTextureFormat_RGBA8Unorm)
            for (int i = 0; i < imageWidth * imageHeight * 4; i += 4)
                std::swap(pixels[i], pixels[i + 2]);
        layout.bytesPerRow = imageWidth * bytes;
    }
    if (!(wgpuTextureGetUsage(dest.texture) & WGPUTextureUsage_CopyDst))
        return FALSE;
    wgpuQueueWriteTexture(m_Queue.get(), &dest, pixels.Begin(), pixels.Size(), &layout, &extent);
    if (depth) {
        CKWebGPUSurface depthTarget;
        depthTarget.DepthOnly = true;
        depthTarget.DepthView = CreateTextureView(texture.Name.get(), mip);
        CKWebGPUScreenParams params{};
        params.Rect[0] = float(rect.left);
        params.Rect[1] = float(rect.top);
        if (!DrawScreenPass(depthTarget, CreateTextureView(tmp.get()).get(), "depthUpload", params, rect,
                            CKRST_CTXCLEAR_DEPTH))
            return FALSE;
    }
    GenerateMips(texture);
    ++m_FrameTextureUploads;
    return TRUE;
}
