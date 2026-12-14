#include "CKWebGPURasterizerContext.h"
#include "CKFFImage.h"
#include <cstring>

namespace {
int Describe(const CKRECT &r, VxImageDescEx &image) {
    auto *dst = image.Image;
    VxPixelFormat2ImageDesc(_32_ARGB8888, image);
    image.Image = dst;
    image.Width = r.right - r.left;
    image.Height = r.bottom - r.top;
    image.BytesPerLine = image.Width * 4;
    return image.BytesPerLine * image.Height;
}
} // namespace

bool CKWebGPURasterizerContext::ReadRegion(const CKRECT *requested, CKRECT &r) {
    const bool readTarget = target && !m_BackBufferTexture;
    Surface &s = readTarget ? *target : native;
    if (!s.color || !CKFFValidateRect(requested, s.width, s.height))
        return false;
    r = requested ? *requested : CKFFMakeRect(s.width, s.height);
    if (size_t(r.right - r.left) * (r.bottom - r.top) > INT_MAX / 4)
        return false;
    if (!readTarget && !target && m_FrameState.Open && !m_FrameState.Composited && scene.color) {
        // Snapshot the current scene without switching subsequent draws to the overlay.
        if (!Composite())
            return false;
        m_FrameState.Composited = FALSE;
        UpdateTargetExtents();
    }
    Resolve(s);
    return true;
}
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
std::shared_ptr<CKWebGPURasterizerContext::Pending> CKWebGPURasterizerContext::Snapshot(const CKRECT *rect) {
    auto item = std::make_shared<Pending>();
    auto &r = item->rect;
    if (!ReadRegion(rect, r))
        return {};
    auto &s = target && !m_BackBufferTexture ? *target : native;
    item->rgba = s.format == WGPUTextureFormat_RGBA8Unorm;
    item->cropped = rect != nullptr;
    item->pitch = ((r.right - r.left) * 4 + 255) & ~255;
    size_t size = size_t(item->pitch) * (r.bottom - r.top);
    item->gpu = NewBuffer(size, WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead);
    if (!item->gpu)
        return {};
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src.texture = s.color.get();
    src.origin = {unsigned(r.left), unsigned(r.top), &s == target ? unsigned(m_TargetState.Face) : 0u};
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.buffer = item->gpu.get();
    dst.layout.bytesPerRow = item->pitch;
    WGPUExtent3D extent = {unsigned(r.right - r.left), unsigned(r.bottom - r.top), 1};
    wgpuCommandEncoderCopyTextureToBuffer(Encoder(), &src, &dst, &extent);
    Submit();
    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.userdata1 = new std::shared_ptr<Pending>(item);
    info.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *data, void *) {
        std::unique_ptr<std::shared_ptr<Pending>> ref(static_cast<std::shared_ptr<Pending> *>(data));
        (*ref)->status = status == WGPUMapAsyncStatus_Success ? 1 : -1;
    };
    wgpuBufferMapAsync(item->gpu.get(), WGPUMapMode_Read, 0, size, info);
    return item;
}

bool CKWebGPURasterizerContext::ReadPixels(Pending &item, VxImageDescEx &image) {
    if (item.status != 1)
        return false;
    auto src = static_cast<const unsigned char *>(
        wgpuBufferGetConstMappedRange(item.gpu.get(), 0, size_t(item.pitch) * image.Height));
    if (!src)
        return false;
    for (int y = 0; y < image.Height; y++) {
        auto row = image.Image + y * image.BytesPerLine;
        memcpy(row, src + size_t(item.pitch) * y, image.BytesPerLine);
        if (item.rgba)
            for (int x = 0; x < image.Width; x++)
                std::swap(row[x * 4], row[x * 4 + 2]);
    }
    wgpuBufferUnmap(item.gpu.get());
    return true;
}

int CKWebGPURasterizerContext::CopyToMemoryBuffer(const CKRECT *rect, VXBUFFER_TYPE buffer, VxImageDescEx &image) {
    if (!Ready() || buffer != VXBUFFER_BACKBUFFER || m_FrameState.Open)
        return 0;
    if (!image.Image) {
        CKRECT r;
        return ReadRegion(rect, r) ? Describe(r, image) : 0;
    }
    auto item = Snapshot(rect);
    if (!item)
        return 0;
    while (!item->status && Ready()) {
        Pump();
#ifdef __EMSCRIPTEN__
        emscripten_sleep(1);
#else
        if (!item->status)
            SDL_Delay(1);
#endif
    }
    int size = Describe(item->rect, image);
    if (!ReadPixels(*item, image))
        return 0;
    DeliverReadbacks();
    return size;
}

CKBOOL CKWebGPURasterizerContext::RequestReadback(const CKRECT *rect, VXBUFFER_TYPE buffer, CKReadbackCallback cb,
                                                  void *user) {
    if (!Ready() || buffer != VXBUFFER_BACKBUFFER || !cb)
        return FALSE;
    auto item = Snapshot(rect);
    if (!item)
        return FALSE;
    item->callback = cb;
    item->user = user;
    readbacks.push_back(item);
    return TRUE;
}

void CKWebGPURasterizerContext::CancelReadbacks() {
    auto pending = std::move(readbacks);
    readbacks.clear();
    for (auto &item : pending)
        item->callback(item->user, item->cropped ? &item->rect : nullptr, VXBUFFER_BACKBUFFER, nullptr, FALSE);
}
void CKWebGPURasterizerContext::DeliverReadbacks() {
    if (deliveringReadbacks)
        return;
    deliveringReadbacks = true;
    Pump();
    while (!readbacks.empty() && readbacks.front()->status) {
        auto item = readbacks.front();
        readbacks.pop_front();
        VxImageDescEx image;
        std::vector<CKBYTE> data(Describe(item->rect, image));
        image.Image = data.data();
        bool ok = ReadPixels(*item, image);
        item->callback(item->user, item->cropped ? &item->rect : nullptr, VXBUFFER_BACKBUFFER, ok ? &image : nullptr,
                       ok);
    }
    deliveringReadbacks = false;
}

CKBOOL CKWebGPURasterizerContext::CopyToTexture(CKDWORD handle, const VxRect *src, const VxRect *dst,
                                                CKRST_CUBEFACE face) {
    auto it = textures.find(handle);
    if (!Ready() || it == textures.end() || !PrepareFrameTarget())
        return FALSE;
    auto &texture = it->second;
    if (m_BackBufferTexture && texture.name == native.color) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    int layers = texture.cube ? 6 : texture.depth;
    if (unsigned(face) >= unsigned(layers) || texture.format == WGPUTextureFormat_Depth32Float)
        return FALSE;
    const auto logical = LogicalTargetRect();
    CKRECT from = src ? CKRECT{int(src->left), int(src->top), int(src->right), int(src->bottom)} : logical;
    CKRECT to = dst ? CKRECT{int(dst->left), int(dst->top), int(dst->right), int(dst->bottom)}
                    : CKFFMakeRect(texture.width, texture.height);
    if (!CKFFValidateRect(&from, logical.right, logical.bottom) ||
        !CKFFValidateRect(&to, texture.width, texture.height))
        return FALSE;
    auto &s = !target && !m_FrameState.Open && m_FrameState.NativePresented ? native : Current();
    from = CKFFScaleRect(from, logical, CKFFMakeRect(s.width, s.height));
    Resolve(s);
    if (!s.color || !(wgpuTextureGetUsage(texture.name.get()) & WGPUTextureUsage_RenderAttachment))
        return FALSE;
    Surface output;
    if (!CreateSurface(output, texture.width, texture.height, 1, &texture, face))
        return FALSE;
    Ref<WGPUTexture> tmp;
    WGPUTexture source = s.color.get();
    unsigned layer = target ? unsigned(m_TargetState.Face) : 0;
    if (source == texture.name.get() || s.slice != WGPU_DEPTH_SLICE_UNDEFINED) {
        tmp = NewTexture(s.width, s.height, 1, 1, 1, s.format,
                         WGPUTextureUsage_CopyDst | WGPUTextureUsage_TextureBinding);
        WGPUTexelCopyTextureInfo a = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT, b = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        a.texture = source;
        a.origin.z = layer;
        b.texture = tmp.get();
        WGPUExtent3D extent = {unsigned(s.width), unsigned(s.height), 1};
        wgpuCommandEncoderCopyTextureToTexture(Encoder(), &a, &b, &extent);
        source = tmp.get();
        layer = 0;
    }
    Params params{{},
                  {float(from.left), float(from.top), float(from.right - from.left), float(from.bottom - from.top)}};
    if (!Screen(output, View(source, 0, layer).get(), "blit", params, to))
        return FALSE;
    GenerateMips(texture);
    return TRUE;
}

int CKWebGPURasterizerContext::CopyFromMemoryBuffer(const CKRECT *rect, VXBUFFER_TYPE buffer,
                                                    const VxImageDescEx &image) {
    CKFFMemoryBufferCopy copy;
    if (!Ready() || buffer != VXBUFFER_BACKBUFFER || !image.Image || !PrepareFrameTarget() ||
        !copy.Prepare(rect, LogicalTargetRect(), image))
        return 0;
    CKTextureDesc desc;
    desc.Flags = CKRST_TEXTURE_VALID | CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
    desc.Format = copy.GetTextureFormat();
    desc.MipMapCount = 1;
    CKDWORD handle = 0;
    if (!CreateTexture(&desc, &handle))
        return 0;
    bool ok = LoadTexture(handle, copy.GetUploadImage(), 0, CKRST_CUBEFACE_XPOS, nullptr) && EnsureDrawPass();
    if (ok) {
        CKFFStateGuard guard(m_FFP);
        copy.PrepareDraw(m_FFP, handle);
        ok = m_FFP.PreparePrimitive(VX_TRIANGLEFAN, nullptr, 4, copy.GetDrawData()) && SubmitPreparedDraw();
        if (ok)
            CountDraw(VX_TRIANGLEFAN, 4);
    }
    DeleteObject(handle, CKRST_OBJ_TEXTURE);
    return ok ? copy.GetImageSize() : 0;
}
