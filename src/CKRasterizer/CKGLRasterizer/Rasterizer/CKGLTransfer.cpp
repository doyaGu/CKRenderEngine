#include "CKGLRasterizerContext.h"
#include "CKFFImage.h"
#include <cstring>

namespace {
int Describe(const CKRECT &r, VxImageDescEx &image)
{
    auto *dst = image.Image;
    VxPixelFormat2ImageDesc(_32_ARGB8888, image);
    image.Image = dst;
    image.Width = r.right - r.left;
    image.Height = r.bottom - r.top;
    image.BytesPerLine = image.Width * 4;
    return image.BytesPerLine * image.Height;
}
}

bool CKGLRasterizerContext::ReadRegion(const CKRECT *requested, CKRECT &r)
{
    const bool readTarget = target && !m_BackBufferTexture;
    Surface &s = readTarget ? *target : native;
    if (!s.fbo || !CKFFValidateRect(requested, s.width, s.height)) return false;
    r = requested ? *requested : CKFFMakeRect(s.width, s.height);
    if (size_t(r.right-r.left)*(r.bottom-r.top) > INT_MAX/4) return false;
    if (!readTarget && !target && m_FrameState.Open && !m_FrameState.Composited && scene.fbo) {
        // Snapshot the current scene without switching subsequent draws to the overlay.
        if (!Composite()) return false;
        m_FrameState.Composited = FALSE;
        UpdateTargetExtents();
    }
    Resolve(s);
    gl.BindFramebuffer(GL_READ_FRAMEBUFFER, s.ReadFBO());
    return true;
}

int CKGLRasterizerContext::CopyToMemoryBuffer(const CKRECT *rect, VXBUFFER_TYPE buffer, VxImageDescEx &image)
{
    Access access(*this);
    CKRECT r;
    if (!access || buffer != VXBUFFER_BACKBUFFER || m_FrameState.Open || !ReadRegion(rect, r)) return 0;
    int bytes = Describe(r, image);
    if (!image.Image) return bytes;
    gl.ReadPixels(r.left, r.top, image.Width, image.Height, GL_BGRA, GL_UNSIGNED_BYTE, image.Image);
    if (!Check("read pixels")) return 0;
    DeliverReadbacks();
    return bytes;
}

CKBOOL CKGLRasterizerContext::RequestReadback(const CKRECT *rect, VXBUFFER_TYPE buffer,
                                              CKReadbackCallback callback, void *user)
{
    Access access(*this);
    Readback item{};
    if (!access || !callback || buffer != VXBUFFER_BACKBUFFER || !ReadRegion(rect, item.rect)) return FALSE;
    item.cropped = rect != nullptr;
    item.callback = callback;
    item.user = user;
    VxImageDescEx image;
    int bytes = Describe(item.rect, image);
    gl.GenBuffers(1, &item.buffer);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, item.buffer);
    gl.BufferData(GL_PIXEL_PACK_BUFFER, bytes, nullptr, GL_STREAM_READ);
    gl.ReadPixels(item.rect.left, item.rect.top, image.Width, image.Height, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    item.fence = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!Check("queue readback") || !item.fence) {
        if (item.fence) gl.DeleteSync(item.fence);
        gl.DeleteBuffers(1, &item.buffer);
        return FALSE;
    }
    readbacks.push_back(item);
    return TRUE;
}

void CKGLRasterizerContext::CancelReadbacks()
{
    // Cancellation has no GL dependency. Retain only the native handles
    // until DestroyDevice can run, even if the first bind attempt fails.
    deliveringReadbacks = true;
    for (auto &item : readbacks) {
        if (!item.callback) continue;
        auto callback = item.callback;
        item.callback = nullptr;
        callback(item.user, item.cropped ? &item.rect : nullptr, VXBUFFER_BACKBUFFER, nullptr, FALSE);
    }
    deliveringReadbacks = false;
}

void CKGLRasterizerContext::DeliverReadbacks()
{
    if (deliveringReadbacks) return;
    deliveringReadbacks = true;
    while (!readbacks.empty()) {
        auto item = readbacks.front();
        const GLenum status = gl.ClientWaitSync(item.fence, 0, 0);
        if (status == GL_TIMEOUT_EXPIRED) break;
        readbacks.pop_front();
        gl.DeleteSync(item.fence);
        VxImageDescEx image;
        XArray<CKBYTE> pixels;
        bool success = false;
        if (status != GL_WAIT_FAILED) {
            int bytes = Describe(item.rect, image);
            gl.BindBuffer(GL_PIXEL_PACK_BUFFER, item.buffer);
            if (auto *ptr = gl.MapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT)) {
                pixels.Resize(bytes);
                image.Image = pixels.Begin();
                std::memcpy(image.Image, ptr, bytes);
                success = gl.UnmapBuffer(GL_PIXEL_PACK_BUFFER);
            }
            gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        }
        gl.DeleteBuffers(1, &item.buffer);
        item.callback(item.user, item.cropped ? &item.rect : nullptr, VXBUFFER_BACKBUFFER,
                      success ? &image : nullptr, success);
    }
    deliveringReadbacks = false;
}

CKBOOL CKGLRasterizerContext::CopyToTexture(CKDWORD handle, const VxRect *src, const VxRect *dst, CKRST_CUBEFACE face)
{
    Access access(*this);
    auto it = textures.find(handle);
    if (!access || it == textures.end() || !PrepareFrameTarget()) return FALSE;
    const auto &texture = it->second;
    if (m_BackBufferTexture && texture.name == native.color) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    int layers = texture.target == GL_TEXTURE_CUBE_MAP ? 6 : texture.depth;
    if (unsigned(face) >= unsigned(layers) || texture.format == GL_DEPTH_COMPONENT24) return FALSE;
    const auto logical = LogicalTargetRect();
    CKRECT from = src ? CKRECT{int(src->left), int(src->top), int(src->right), int(src->bottom)} : logical;
    CKRECT to = dst ? CKRECT{int(dst->left), int(dst->top), int(dst->right), int(dst->bottom)} :
                     CKFFMakeRect(texture.width, texture.height);
    if (!CKFFValidateRect(&from, logical.right, logical.bottom) ||
        !CKFFValidateRect(&to, texture.width, texture.height)) return FALSE;
    auto &s = !target && !m_FrameState.Open && m_FrameState.NativePresented ? native : Current();
    from = CKFFScaleRect(from, logical, CKFFMakeRect(s.width, s.height));
    Resolve(s);
    gl.Disable(GL_SCISSOR_TEST);
    bound.validPipeline = false;
    Surface scratch;
    if (texture.name == s.color) {
        if (!CreateSurface(scratch, s.width, s.height, 1)) return FALSE;
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, s.ReadFBO());
        gl.BlitFramebuffer(0, 0, s.width, s.height, 0, 0, s.width, s.height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    GLuint copy;
    gl.GenFramebuffers(1, &copy);
    bound.framebuffer = 0;
    gl.BindFramebuffer(GL_FRAMEBUFFER, copy);
    Attach(GL_COLOR_ATTACHMENT0, texture, face);
    bool ok = gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        gl.BindFramebuffer(GL_READ_FRAMEBUFFER, scratch.fbo ? scratch.fbo : s.ReadFBO());
        gl.BlitFramebuffer(from.left, from.top, from.right, from.bottom, to.left, to.top, to.right, to.bottom,
                           GL_COLOR_BUFFER_BIT, GL_NEAREST);
        GenerateMips(texture);
        ok = Check("copy to texture");
    }
    gl.DeleteFramebuffers(1, &copy);
    DeleteSurface(scratch);
    return ok;
}

int CKGLRasterizerContext::CopyFromMemoryBuffer(const CKRECT *rect, VXBUFFER_TYPE buffer, const VxImageDescEx &image)
{
    Access access(*this);
    CKFFMemoryBufferCopy copy;
    if (!access || buffer != VXBUFFER_BACKBUFFER || !image.Image || !PrepareFrameTarget() ||
        !copy.Prepare(rect, LogicalTargetRect(), image)) return 0;
    CKTextureDesc desc;
    desc.Flags = CKRST_TEXTURE_VALID | CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
    desc.Format = copy.GetTextureFormat();
    desc.MipMapCount = 1;
    CKDWORD handle = 0;
    if (!CreateTexture(&desc, &handle)) return 0;
    bool ok = LoadTexture(handle, copy.GetUploadImage(), 0, CKRST_CUBEFACE_XPOS, nullptr) && EnsureDrawPass();
    if (ok) {
        CKFFStateGuard guard(m_FFP);
        copy.PrepareDraw(m_FFP, handle);
        ok = m_FFP.PreparePrimitive(VX_TRIANGLEFAN, nullptr, 4, copy.GetDrawData()) && SubmitPreparedDraw();
        if (ok) CountDraw(VX_TRIANGLEFAN, 4);
    }
    DeleteObject(handle, CKRST_OBJ_TEXTURE);
    return ok ? copy.GetImageSize() : 0;
}
