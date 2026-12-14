#include "CKWebGPURasterizerContext.h"
#include "CKFFImage.h"
#include "CKFFTextureData.h"
#include <algorithm>
#include <cstring>

Ref<WGPUTexture> CKWebGPURasterizerContext::NewTexture(int width, int height, int layers, int levels, int samples,
                                                       WGPUTextureFormat format, WGPUTextureUsage usage, bool volume) {
    WGPUTextureDescriptor d = WGPU_TEXTURE_DESCRIPTOR_INIT;
    d.dimension = volume ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
    d.size = {unsigned(width), unsigned(height), unsigned(layers)};
    d.mipLevelCount = levels;
    d.sampleCount = samples;
    d.format = format;
    d.usage = usage;
    return {wgpuDeviceCreateTexture(device.get(), &d), wgpuTextureRelease};
}
Ref<WGPUTextureView> CKWebGPURasterizerContext::View(WGPUTexture texture, int level, int slice, bool cube) {
    WGPUTextureViewDescriptor desc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    desc.baseMipLevel = level;
    desc.mipLevelCount = 1;
    desc.baseArrayLayer = slice;
    desc.arrayLayerCount = cube ? 6 : 1;
    desc.dimension = cube                                                          ? WGPUTextureViewDimension_Cube
                     : wgpuTextureGetDimension(texture) == WGPUTextureDimension_3D ? WGPUTextureViewDimension_3D
                                                                                   : WGPUTextureViewDimension_2D;
    return {wgpuTextureCreateView(texture, &desc), wgpuTextureViewRelease};
}

CKBOOL CKWebGPURasterizerContext::CreateTexture(const CKTextureDesc *desc, CKDWORD *out) {
    return StoreTexture(desc, nullptr, out);
}

CKBOOL CKWebGPURasterizerContext::ImportTexture(const CKTextureDesc *desc, const CKTextureImportDesc *source,
                                                CKDWORD *out) {
    if (out)
        *out = 0;
    if (!source || source->Type != CKWEBGPU_TEXTURE_GUID || !source->Data ||
        source->DataSize != sizeof(CKWebGPUTextureImportData))
        return FALSE;
    return StoreTexture(desc, static_cast<const CKWebGPUTextureImportData *>(source->Data), out);
}

bool CKWebGPURasterizerContext::StoreTexture(const CKTextureDesc *desc, const CKWebGPUTextureImportData *external,
                                             CKDWORD *out) {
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
    Texture t;
    const bool cube = data.Flags & CKRST_TEXTURE_CUBEMAP;
    const bool volume = data.Flags & CKRST_TEXTURE_VOLUMEMAP;
    const bool depth = data.Flags & CKRST_TEXTURE_DEPTHSTENCIL;
    const bool render = data.Flags & CKRST_TEXTURE_RENDERTARGET;
    const unsigned samples = CKRSTTextureMSAASamples(data.Flags);
    const auto pixel = VxImageDesc2PixelFormat(data.Format);
    t.cube = cube;
    t.volume = volume;
    t.width = data.Format.Width;
    t.height = data.Format.Height;
    t.depth = volume ? int(data.Depth) : 1;
    t.generate = data.MipMapCount == CKRST_MIPMAP_GENERATE;
    int limit = cube ? maxCube : volume ? maxVolume : int(caps.MaxTextureSize);
    if (t.width <= 0 || t.height <= 0 || t.width > limit || t.height > limit || t.depth <= 0 || t.depth > limit ||
        (cube && (volume || t.width != t.height)) || (depth && (cube || volume || t.generate)) ||
        (!depth && pixel == UNKNOWN_PF) || (!volume && data.Depth != 1) ||
        (render && (t.width > maxTarget || t.height > maxTarget)) || !SupportsSamples(samples) ||
        (data.Flags & CKRST_TEXTURE_MSAA_MASK) != CKRSTTextureMSAAFlag(samples) ||
        (samples > 1 && (external || cube || volume || !render || depth))) {
        Diag(CKRST_DIAG_REJECT_INVALID_PARAMETER);
        return false;
    }
    int levels = 1;
    for (int extent = std::max({t.width, t.height, t.depth}); extent > 1; extent >>= 1)
        ++levels;
    if (!t.generate && data.MipMapCount > unsigned(levels))
        return false;
    t.levels = t.generate ? levels : int(data.MipMapCount);
    if (depth)
        t.format = WGPUTextureFormat_Depth32Float;
    else if (pixel == _16_V8U8 || pixel == _32_V16U16)
        t.format = WGPUTextureFormat_RG8Snorm;
    else if (bc && !render && !volume && !t.generate && !(t.width % 4 || t.height % 4)) {
        if (pixel == _DXT1)
            t.format = WGPUTextureFormat_BC1RGBAUnorm;
        if (pixel == _DXT3)
            t.format = WGPUTextureFormat_BC2RGBAUnorm;
        if (pixel == _DXT5)
            t.format = WGPUTextureFormat_BC3RGBAUnorm;
    }
    WGPUTextureUsage usage = WGPUTextureUsage_TextureBinding;
    if (depth || render || t.generate || (!external && t.format == WGPUTextureFormat_BGRA8Unorm))
        usage |= WGPUTextureUsage_RenderAttachment;
    if (!depth)
        usage |= WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst;
    if (external) {
        auto tex = external->Texture;
        if (external->Device != device.get() || !tex || wgpuTextureGetWidth(tex) != unsigned(t.width) ||
            wgpuTextureGetHeight(tex) != unsigned(t.height) ||
            wgpuTextureGetDepthOrArrayLayers(tex) != unsigned(cube ? 6 : t.depth) ||
            wgpuTextureGetMipLevelCount(tex) != unsigned(t.levels) || wgpuTextureGetSampleCount(tex) != 1 ||
            wgpuTextureGetDimension(tex) != (volume ? WGPUTextureDimension_3D : WGPUTextureDimension_2D) ||
            (wgpuTextureGetUsage(tex) & (usage & ~WGPUTextureUsage_CopyDst)) != (usage & ~WGPUTextureUsage_CopyDst))
            return false;
        if (wgpuTextureGetFormat(tex) == WGPUTextureFormat_RGBA8Unorm && t.format == WGPUTextureFormat_BGRA8Unorm)
            t.format = WGPUTextureFormat_RGBA8Unorm;
        if (wgpuTextureGetFormat(tex) != t.format)
            return false;
        wgpuTextureAddRef(tex);
        t.name.reset(tex, wgpuTextureRelease);
    } else
        t.name = NewTexture(t.width, t.height, cube ? 6 : t.depth, t.levels, 1, t.format, usage, volume);
    if (!t.name)
        return false;
    WGPUTextureViewDescriptor view = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    view.dimension = cube     ? WGPUTextureViewDimension_Cube
                     : volume ? WGPUTextureViewDimension_3D
                              : WGPUTextureViewDimension_2D;
    t.view.reset(wgpuTextureCreateView(t.name.get(), &view), wgpuTextureViewRelease);
    CKDWORD handle = Allocate();
    if (!t.view || !handle || !m_PublicResources.InsertTexture(handle, data))
        return false;
    textures.emplace(handle, std::move(t));
    *out = handle;
    return true;
}

void CKWebGPURasterizerContext::GenerateMips(Texture &t) {
    if (!t.generate)
        return;
    for (int i = 1; i < t.levels; i++) {
        Surface dst;
        dst.width = std::max(1, t.width >> i);
        dst.height = std::max(1, t.height >> i);
        dst.format = t.format;
        int count = t.cube ? 6 : std::max(1, t.depth >> i);
        for (int layer = 0; layer < count; ++layer) {
            auto src = View(t.name.get(), i - 1, t.cube ? layer : 0);
            dst.view = View(t.name.get(), i, t.cube ? layer : 0);
            if (t.volume)
                dst.slice = layer;
            Params p{};
            p.extra[0] = (layer + 0.5f) / count;
            Screen(dst, src.get(), t.volume ? "mip3" : "mip", p, CKFFMakeRect(dst.width, dst.height));
        }
    }
}
CKBOOL CKWebGPURasterizerContext::LoadTexture(CKDWORD handle, const VxImageDescEx &image, int mip, CKRST_CUBEFACE face,
                                              const CKRECT *region) {
    if (!Ready())
        return FALSE;
    auto it = textures.find(handle);
    if (it == textures.end()) {
        Diag(CKRST_DIAG_REJECT_INVALID_HANDLE);
        return FALSE;
    }
    Texture &t = it->second;
    if (m_BackBufferTexture && t.name == native.color) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    if (!image.Image || mip < 0 || mip >= t.levels || (mip && t.generate))
        return FALSE;
    const int width = std::max(1, t.width >> mip), height = std::max(1, t.height >> mip);
    const int w = image.Width, h = image.Height;
    CKRECT r = region ? *region : CKFFMakeRect(w, h);
    const int layers = t.cube ? 6 : std::max(1, t.depth >> mip);
    if (unsigned(face) >= unsigned(layers) || !CKFFValidateRect(&r, width, height) || r.right - r.left != w ||
        r.bottom - r.top != h || size_t(w) * h > INT_MAX / 4)
        return FALSE;
    const auto src = VxImageDesc2PixelFormat(image);
    const auto dst = VxImageDesc2PixelFormat(m_PublicResources.FindTexture(handle)->Format);
    Submit();
    const int block = t.format == WGPUTextureFormat_BC1RGBAUnorm                                                   ? 8
                      : (t.format == WGPUTextureFormat_BC2RGBAUnorm || t.format == WGPUTextureFormat_BC3RGBAUnorm) ? 16
                                                                                                                   : 0;
    WGPUTexelCopyTextureInfo dest = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dest.texture = t.name.get();
    dest.mipLevel = mip;
    dest.origin = {unsigned(r.left), unsigned(r.top), unsigned(face)};
    WGPUExtent3D extent = {unsigned(w), unsigned(h), 1};
    WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    XArray<CKBYTE> pixels;
    bool depth = t.format == WGPUTextureFormat_Depth32Float;
    Ref<WGPUTexture> tmp;
    if (block) {
        unsigned stride = ((w + 3) / 4) * block;
        if (src != dst || (r.left | r.top) % 4 || (w % 4 && r.right != width) || (h % 4 && r.bottom != height))
            return FALSE;
        extent.width = (w + 3) & ~3u;
        extent.height = (h + 3) & ~3u;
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
            const int row = w * (image.BitsPerPixel / 8);
            const ptrdiff_t pitch = image.BytesPerLine ? image.BytesPerLine : row;
            if (!row || (pitch < row && pitch > -row))
                return FALSE;
            if (depth) {
                if (image.BitsPerPixel != 32)
                    return FALSE;
                tmp = NewTexture(w, h, 1, 1, 1, WGPUTextureFormat_R32Float,
                                 WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst);
                dest.texture = tmp.get();
                dest.mipLevel = 0;
                dest.origin = {};
                pixels.Resize(w * h * 4);
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++) {
                        uint32_t z;
                        memcpy(&z, image.Image + y * pitch + 4 * x, 4);
                        float f = float(z) / 4294967295.f;
                        memcpy(pixels.Begin() + 4 * (y * w + x), &f, 4);
                    }
            } else if (dst == _16_V8U8 || dst == _32_V16U16) {
                if (src != dst)
                    return FALSE;
                bytes = 2;
                pixels.Resize(w * h * 2);
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < 2 * w; x++)
                        pixels[y * w * 2 + x] = image.Image[y * pitch + (src == _16_V8U8 ? x : x * 2 + 1)];
            } else if (src == _16_L6V5U5 || src == _32_X8L8V8U8) {
                if (src != dst)
                    return FALSE;
                CKFFUnpackBump(image, pitch, pixels);
                for (int i = 0; i < w * h * 4; i += 4)
                    std::swap(pixels[i], pixels[i + 2]);
            } else {
                VxImageDescEx input = image, output;
                input.BytesPerLine = int(pitch);
                pixels.Resize(w * h * 4);
                VxPixelFormat2ImageDesc(_32_ARGB8888, output);
                output.Width = w;
                output.Height = h;
                output.BytesPerLine = w * 4;
                output.Image = pixels.Begin();
                VxDoBlit(input, output);
            }
        }
        if (t.format == WGPUTextureFormat_RGBA8Unorm)
            for (int i = 0; i < w * h * 4; i += 4)
                std::swap(pixels[i], pixels[i + 2]);
        layout.bytesPerRow = w * bytes;
    }
    if (!(wgpuTextureGetUsage(dest.texture) & WGPUTextureUsage_CopyDst))
        return FALSE;
    wgpuQueueWriteTexture(queue.get(), &dest, pixels.Begin(), pixels.Size(), &layout, &extent);
    if (depth) {
        Surface z;
        z.depthOnly = true;
        z.zview = View(t.name.get(), mip);
        Params p{};
        p.rect[0] = float(r.left);
        p.rect[1] = float(r.top);
        if (!Screen(z, View(tmp.get()).get(), "depthUpload", p, r, CKRST_CTXCLEAR_DEPTH))
            return FALSE;
    }
    GenerateMips(t);
    ++m_FrameTextureUploads;
    return TRUE;
}
