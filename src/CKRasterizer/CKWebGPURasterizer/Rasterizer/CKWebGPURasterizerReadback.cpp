#include "CKWebGPURasterizerContext.h"
#include "CKFFImage.h"

#include <cstring>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace {

int DescribeReadback(const CKRECT &region, VxImageDescEx &image)
{
    auto *dst = image.Image;
    VxPixelFormat2ImageDesc(_32_ARGB8888, image);
    image.Image = dst;
    image.Width = region.right - region.left;
    image.Height = region.bottom - region.top;
    image.BytesPerLine = image.Width * 4;
    return image.BytesPerLine * image.Height;
}
} // namespace

bool CKWebGPURasterizerContext::ReadRegion(const CKRECT *requested, CKRECT &region)
{
    const bool readTarget = m_ActiveTarget && !m_BackBufferTexture;
    CKWebGPUSurface &surface = readTarget ? *m_ActiveTarget : m_BackBuffer;
    if (!surface.Color || !CKFFValidateRect(requested, surface.Width, surface.Height))
        return false;
    region = requested ? *requested : CKFFMakeRect(surface.Width, surface.Height);
    if (size_t(region.right - region.left) * (region.bottom - region.top) > INT_MAX / 4)
        return false;
    if (!readTarget && !m_ActiveTarget && m_FrameState.Open && !m_FrameState.Composited &&
        m_SceneTarget.Color) {
        // Snapshot the current scene without switching subsequent draws to the overlay.
        if (!Composite())
            return false;
        m_FrameState.Composited = FALSE;
        UpdateTargetExtents();
    }
    Resolve(surface);
    return true;
}

std::shared_ptr<CKWebGPUReadback> CKWebGPURasterizerContext::CaptureReadback(const CKRECT *rect)
{
    auto item = std::make_shared<CKWebGPUReadback>();
    auto &region = item->Rect;
    if (!ReadRegion(rect, region))
        return {};
    auto &surface = m_ActiveTarget && !m_BackBufferTexture ? *m_ActiveTarget : m_BackBuffer;
    item->RGBA = surface.Format == WGPUTextureFormat_RGBA8Unorm;
    item->Cropped = rect != nullptr;
    item->Pitch = ((region.right - region.left) * 4 + 255) & ~255;
    size_t size = size_t(item->Pitch) * (region.bottom - region.top);
    item->Handle = CreateNativeBuffer(size, WGPUBufferUsage_CopyDst | WGPUBufferUsage_MapRead);
    if (!item->Handle)
        return {};
    WGPUTexelCopyTextureInfo src = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    src.texture = surface.Color.get();
    src.origin = {unsigned(region.left), unsigned(region.top),
                  &surface == m_ActiveTarget ? unsigned(m_TargetState.Face) : 0u};
    WGPUTexelCopyBufferInfo dst = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    dst.buffer = item->Handle.get();
    dst.layout.bytesPerRow = item->Pitch;
    WGPUExtent3D extent = {unsigned(region.right - region.left), unsigned(region.bottom - region.top), 1};
    wgpuCommandEncoderCopyTextureToBuffer(GetCommandEncoder(), &src, &dst, &extent);
    Submit();
    WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.userdata1 = new std::shared_ptr<CKWebGPUReadback>(item);
    info.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void *data, void *) {
        std::unique_ptr<std::shared_ptr<CKWebGPUReadback>> ref(
            static_cast<std::shared_ptr<CKWebGPUReadback> *>(data));
        (*ref)->Status = status == WGPUMapAsyncStatus_Success ? 1 : -1;
    };
    wgpuBufferMapAsync(item->Handle.get(), WGPUMapMode_Read, 0, size, info);
    return item;
}

bool CKWebGPURasterizerContext::ReadPixels(CKWebGPUReadback &item, VxImageDescEx &image)
{
    if (item.Status != 1)
        return false;
    auto src = static_cast<const unsigned char *>(
        wgpuBufferGetConstMappedRange(item.Handle.get(), 0, size_t(item.Pitch) * image.Height));
    if (!src)
        return false;
    for (int y = 0; y < image.Height; y++) {
        auto row = image.Image + y * image.BytesPerLine;
        memcpy(row, src + size_t(item.Pitch) * y, image.BytesPerLine);
        if (item.RGBA)
            for (int x = 0; x < image.Width; x++)
                std::swap(row[x * 4], row[x * 4 + 2]);
    }
    wgpuBufferUnmap(item.Handle.get());
    return true;
}

int CKWebGPURasterizerContext::CopyToMemoryBuffer(const CKRECT *rect,
                                                  VXBUFFER_TYPE buffer,
                                                  VxImageDescEx &image)
{
    if (!Ready() || buffer != VXBUFFER_BACKBUFFER || m_FrameState.Open)
        return 0;
    if (!image.Image) {
        CKRECT region;
        return ReadRegion(rect, region) ? DescribeReadback(region, image) : 0;
    }
    auto item = CaptureReadback(rect);
    if (!item)
        return 0;
    while (!item->Status && Ready()) {
        ProcessDeviceEvents();
#ifdef __EMSCRIPTEN__
        emscripten_sleep(1);
#else
        if (!item->Status)
            SDL_Delay(1);
#endif
    }
    int size = DescribeReadback(item->Rect, image);
    if (!ReadPixels(*item, image))
        return 0;
    DeliverReadbacks();
    return size;
}

CKBOOL CKWebGPURasterizerContext::RequestReadback(const CKRECT *rect,
                                                  VXBUFFER_TYPE buffer,
                                                  CKReadbackCallback cb,
                                                  void *user)
{
    if (!Ready() || buffer != VXBUFFER_BACKBUFFER || !cb)
        return FALSE;
    auto item = CaptureReadback(rect);
    if (!item)
        return FALSE;
    item->Callback = cb;
    item->User = user;
    m_Readbacks.push_back(item);
    return TRUE;
}

void CKWebGPURasterizerContext::CancelReadbacks()
{
    auto pending = std::move(m_Readbacks);
    m_Readbacks.clear();
    for (auto &item : pending)
        item->Callback(item->User, item->Cropped ? &item->Rect : nullptr, VXBUFFER_BACKBUFFER, nullptr,
                       FALSE);
}

void CKWebGPURasterizerContext::DeliverReadbacks()
{
    if (m_DeliveringReadbacks)
        return;
    m_DeliveringReadbacks = true;
    ProcessDeviceEvents();
    while (!m_Readbacks.empty() && m_Readbacks.front()->Status) {
        auto item = m_Readbacks.front();
        m_Readbacks.pop_front();
        VxImageDescEx image;
        std::vector<CKBYTE> data(DescribeReadback(item->Rect, image));
        image.Image = data.data();
        bool ok = ReadPixels(*item, image);
        item->Callback(item->User, item->Cropped ? &item->Rect : nullptr, VXBUFFER_BACKBUFFER,
                       ok ? &image : nullptr, ok);
    }
    m_DeliveringReadbacks = false;
}
