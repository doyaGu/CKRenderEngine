#include "CKGLRasterizerContext.h"
#include "CKFFImage.h"

#include <cstring>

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
}

bool CKGLRasterizerContext::ReadRegion(const CKRECT *requested, CKRECT &region)
{
    const bool readTarget = m_ActiveTarget && !m_BackBufferTexture;
    CKGLSurface &surface = readTarget ? *m_ActiveTarget : m_BackBuffer;
    if (!surface.FBO || !CKFFValidateRect(requested, surface.Width, surface.Height))
        return false;
    region = requested ? *requested : CKFFMakeRect(surface.Width, surface.Height);
    if (size_t(region.right - region.left) * (region.bottom - region.top) > INT_MAX / 4)
        return false;
    if (!readTarget && !m_ActiveTarget && m_FrameState.Open && !m_FrameState.Composited &&
        m_SceneTarget.FBO) {
        // Snapshot the current scene without switching subsequent draws to the overlay.
        if (!Composite())
            return false;
        m_FrameState.Composited = FALSE;
        UpdateTargetExtents();
    }
    Resolve(surface);
    m_GL.BindFramebuffer(GL_READ_FRAMEBUFFER, surface.ReadFBO());
    return true;
}

int CKGLRasterizerContext::CopyToMemoryBuffer(const CKRECT *rect,
                                              VXBUFFER_TYPE buffer,
                                              VxImageDescEx &image)
{
    Access access(*this);
    CKRECT region;
    if (!access || buffer != VXBUFFER_BACKBUFFER || m_FrameState.Open || !ReadRegion(rect, region))
        return 0;
    int bytes = DescribeReadback(region, image);
    if (!image.Image)
        return bytes;
    m_GL.ReadPixels(region.left, region.top, image.Width, image.Height, GL_BGRA, GL_UNSIGNED_BYTE,
                    image.Image);
    if (!Check("read pixels"))
        return 0;
    DeliverReadbacks();
    return bytes;
}

CKBOOL CKGLRasterizerContext::RequestReadback(const CKRECT *rect,
                                              VXBUFFER_TYPE buffer,
                                              CKReadbackCallback callback,
                                              void *user)
{
    Access access(*this);
    CKGLReadback item{};
    if (!access || !callback || buffer != VXBUFFER_BACKBUFFER || !ReadRegion(rect, item.Rect))
        return FALSE;
    item.Cropped = rect != nullptr;
    item.Callback = callback;
    item.User = user;
    VxImageDescEx image;
    int bytes = DescribeReadback(item.Rect, image);
    m_GL.GenBuffers(1, &item.Buffer);
    m_GL.BindBuffer(GL_PIXEL_PACK_BUFFER, item.Buffer);
    m_GL.BufferData(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
    m_GL.ReadPixels(item.Rect.left, item.Rect.top, image.Width, image.Height, GL_BGRA, GL_UNSIGNED_BYTE,
                    nullptr);
    m_GL.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    item.Fence = m_GL.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!Check("queue readback") || !item.Fence) {
        if (item.Fence)
            m_GL.DeleteSync(item.Fence);
        m_GL.DeleteBuffers(1, &item.Buffer);
        return FALSE;
    }
    m_Readbacks.push_back(item);
    return TRUE;
}

void CKGLRasterizerContext::CancelReadbacks()
{
    // Cancellation has no GL dependency. Retain only the native handles
    // until DestroyDevice can run, even if the first bind attempt fails.
    m_DeliveringReadbacks = true;
    for (auto &item : m_Readbacks) {
        if (!item.Callback)
            continue;
        auto callback = item.Callback;
        item.Callback = nullptr;
        callback(item.User, item.Cropped ? &item.Rect : nullptr, VXBUFFER_BACKBUFFER, nullptr, FALSE);
    }
    m_DeliveringReadbacks = false;
}

void CKGLRasterizerContext::DeliverReadbacks()
{
    if (m_DeliveringReadbacks)
        return;
    m_DeliveringReadbacks = true;
    while (!m_Readbacks.empty()) {
        auto item = m_Readbacks.front();
        const GLenum status = m_GL.ClientWaitSync(item.Fence, 0, 0);
        if (status == GL_TIMEOUT_EXPIRED)
            break;
        m_Readbacks.pop_front();
        m_GL.DeleteSync(item.Fence);
        VxImageDescEx image;
        XArray<CKBYTE> pixels;
        bool success = false;
        if (status != GL_WAIT_FAILED) {
            int bytes = DescribeReadback(item.Rect, image);
            m_GL.BindBuffer(GL_PIXEL_PACK_BUFFER, item.Buffer);
            if (auto *ptr = m_GL.MapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT)) {
                pixels.Resize(bytes);
                image.Image = pixels.Begin();
                std::memcpy(image.Image, ptr, bytes);
                success = m_GL.UnmapBuffer(GL_PIXEL_PACK_BUFFER);
            }
            m_GL.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        }
        m_GL.DeleteBuffers(1, &item.Buffer);
        item.Callback(item.User, item.Cropped ? &item.Rect : nullptr, VXBUFFER_BACKBUFFER,
                      success ? &image : nullptr, success);
    }
    m_DeliveringReadbacks = false;
}
