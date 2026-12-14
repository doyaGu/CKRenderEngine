#include "CKWebGPURasterizerContext.h"
CKWebGPURasterizerContext::Surface &CKWebGPURasterizerContext::Current() {
    if (target)
        return *target;
    return scene.view && !m_FrameState.Composited ? scene : native;
}

CKRECT CKWebGPURasterizerContext::LogicalTargetRect() const {
    return target ? CKFFMakeRect(target->width, target->height) : CKFFMakeRect(m_Width, m_Height);
}

void CKWebGPURasterizerContext::UpdateTargetExtents() {
    auto &s = Current();
    const CKRECT logical = LogicalTargetRect();
    const CKTextureDesc *desc = m_PublicResources.FindTexture(m_TargetState.Texture);
    m_FFP.SetTargetExtents(logical.right, logical.bottom, s.width, s.height);
    m_FFP.SetRenderTargetActive(TRUE);
    m_FFP.SetMultisampledTarget(s.samples > 1);
    m_FFP.SetDepthBiasFormat(CKRST_DEPTHFMT_D24S8);
    m_FFP.SetAlphaTestPrecision(CKFFTargetAlphaTestPrecision(desc, m_Bpp));
    m_FFP.SetColorTargetFormat(CKFFTargetColorFormat(desc, m_Bpp));
}

bool CKWebGPURasterizerContext::ConfigureWindowTargets(int width, int height, CKDWORD backBuffer) {
    if (width <= 0 || height <= 0 || width > maxTarget || height > maxTarget || !SupportsSamples(m_Options.MSAASamples))
        return false;
    const int w = CKFFScaledDimension(width, m_Options.RenderScale, maxTarget);
    const int h = CKFFScaledDimension(height, m_Options.RenderScale, maxTarget);
    const int samples = std::max(1, int(m_Options.MSAASamples));
    const bool separate = samples > 1 || m_Options.FXAA || m_Options.Sharpness > 0 || w != width || h != height;
    const auto *external = backBuffer ? &textures.at(backBuffer) : nullptr;
    const bool replaceNative =
        native.width != width || native.height != height || (external ? native.color != external->name : !native.owned);
    const bool replaceScene = separate && (scene.width != w || scene.height != h || scene.samples != samples);

    // Allocate both candidates before replacing a working presentation path.
    Surface nextScene, nextNative;
    if (replaceScene && !CreateSurface(nextScene, w, h, samples))
        return false;
    if (replaceNative && !CreateSurface(nextNative, width, height, 1, external, 0, true)) {
        if (replaceScene)
            DeleteSurface(nextScene);
        return false;
    }
    if (replaceScene || (!separate && scene.view)) {
        DeleteSurface(scene);
        scene = nextScene;
    }
    if (replaceNative) {
        DeleteSurface(native);
        native = nextNative;
        m_FrameState.NativePresented = FALSE;
    }
    m_BackBufferTexture = backBuffer;
    frameOptions = m_Options;
    m_FrameState.TargetDecided = TRUE;
    return true;
}

bool CKWebGPURasterizerContext::PrepareFrameTarget() {
    if (target || m_FrameState.TargetDecided)
        return true;
    if (!ConfigureWindowTargets(m_Width, m_Height, m_BackBufferTexture))
        return false;
    UpdateTargetExtents();
    return true;
}

bool CKWebGPURasterizerContext::EnsureDrawPass() {
    if (!PrepareFrameTarget())
        return false;
    BindTarget();
    return true;
}
CKBOOL CKWebGPURasterizerContext::Resize(int x, int y, int width, int height, CKDWORD flags) {
    if (!Ready() || m_FrameState.Open || m_FrameState.Phase != CKFF_FRAME_IDLE ||
        !ResolveResize(x, y, width, height, flags))
        return FALSE;
    const bool reset =
        width != int(m_Width) || height != int(m_Height) || (m_BackBufferTexture && !(flags & VX_RESIZE_NOSIZE));
    if (reset && !ConfigureWindowTargets(width, height, 0))
        return FALSE;
    m_PosX = x;
    m_PosY = y;
    if (!reset)
        return TRUE;
    m_Width = width;
    m_Height = height;
    m_FrameState.NativePresented = FALSE;
    CKViewportData viewport = m_FFP.GetViewport();
    viewport.ViewX = viewport.ViewY = 0;
    viewport.ViewWidth = width;
    viewport.ViewHeight = height;
    m_FFP.SetViewport(viewport);
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::SetOptions(const CKRasterizerOptions *options) {
    if (device && !Ready())
        return FALSE;
    if (!options || !SupportsSamples(options->MSAASamples))
        return FALSE;
    SetContextOptions(*options);
    if (m_Created) {
        if (!m_FrameState.Open)
            m_FrameState.TargetDecided = FALSE;
        m_FFP.SetRenderOptions(m_Options.DisableTextureFiltering, m_Options.DisableMipmaps,
                               m_Options.ForceAnisotropicFiltering);
    }
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::SetBackBufferTexture(CKDWORD handle) {
    if (!Ready())
        return FALSE;
    if (m_FrameState.Open || m_FrameState.Phase != CKFF_FRAME_IDLE) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    if (m_BackBufferTexture == handle)
        return TRUE;
    if (handle) {
        const auto *desc = m_PublicResources.FindTexture(handle);
        if (!desc || !(desc->Flags & CKRST_TEXTURE_RENDERTARGET) ||
            (desc->Flags & (CKRST_TEXTURE_DEPTHSTENCIL | CKRST_TEXTURE_CUBEMAP | CKRST_TEXTURE_VOLUMEMAP)) ||
            desc->Depth > 1 || desc->MipMapCount != 1 || CKRSTTextureMSAASamples(desc->Flags) > 1 ||
            desc->Format.Width != int(m_Width) || desc->Format.Height != int(m_Height) ||
            (target && target->color == textures.at(handle).name)) {
            Diag(CKRST_DIAG_INVALID_TARGET);
            return FALSE;
        }
    }
    if (!ConfigureWindowTargets(m_Width, m_Height, handle)) {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    }
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::SetTargetTexture(CKDWORD handle, int width, int height, CKRST_CUBEFACE face) {
    if (!Ready())
        return FALSE;
    const auto invalid = [&]() -> CKBOOL {
        Diag(CKRST_DIAG_INVALID_TARGET);
        return FALSE;
    };
    if (m_FrameState.Phase != CKFF_FRAME_IDLE)
        return invalid();
    CKFFRenderTargetState next;
    Surface *surface = nullptr;
    if (handle) {
        const auto *desc = m_PublicResources.FindTexture(handle);
        if (!desc || (m_BackBufferTexture && textures.at(handle).name == native.color))
            return invalid();
        bool volume = desc->Flags & CKRST_TEXTURE_VOLUMEMAP;
        if ((volume && unsigned(face) >= desc->Depth) ||
            !next.Set(handle, *desc, width, height, volume ? CKRST_CUBEFACE_XPOS : face)) {
            return invalid();
        }
        next.Face = face;
        surface = &targets[{handle, int(face)}];
        if (!surface->view && !CreateSurface(*surface, next.Width, next.Height, CKRSTTextureMSAASamples(desc->Flags),
                                             &textures.at(handle), face))
            return invalid();
    } else if (!m_FrameState.TargetDecided && !ConfigureWindowTargets(m_Width, m_Height, m_BackBufferTexture)) {
        return invalid();
    }
    if (target) {
        Resolve(*target);
        GenerateMips(textures.at(m_TargetState.Texture));
    }
    EndPass();
    target = surface;
    m_TargetState = next;
    m_FrameState.PassOpen = FALSE;
    UpdateTargetExtents();
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::Clear(CKDWORD flags, CKDWORD color, float z, CKDWORD stencil, int count,
                                        CKRECT *rects) {
    if (!Ready() || (count > 0 && !rects) || !EnsureDrawPass())
        return FALSE;
    auto &s = Current();
    const auto logical = LogicalTargetRect();
    const auto &vp = m_FFP.GetViewport();
    const CKRECT viewport = {int(vp.ViewX), int(vp.ViewY), int(vp.ViewX + vp.ViewWidth), int(vp.ViewY + vp.ViewHeight)};
    const float rgba[] = {((color >> 16) & 255) / 255.f, ((color >> 8) & 255) / 255.f, (color & 255) / 255.f,
                          target ? (color >> 24) / 255.f : 1.f};
    for (int i = 0; i < std::max(count, 1); ++i) {
        CKRECT r = count > 0 ? rects[i] : viewport;
        r.left = std::max(0, r.left);
        r.top = std::max(0, r.top);
        r.right = std::min(logical.right, r.right);
        r.bottom = std::min(logical.bottom, r.bottom);
        if (r.left >= r.right || r.top >= r.bottom)
            continue;
        r = CKFFScaleRect(r, logical, CKFFMakeRect(s.width, s.height));
        Params params{};
        memcpy(params.color, rgba, sizeof(rgba));
        params.extra[0] = z;
        if (!Screen(s, nullptr, s.depthOnly ? "clearZ" : "clear", params, r, flags, stencil))
            return FALSE;
        ++m_FrameClears;
    }
    return TRUE;
}
CKBOOL CKWebGPURasterizerContext::BeginScene() {
    if (m_FrameState.Phase != CKFF_FRAME_IDLE)
        return FALSE;
    if (!EnsureDrawPass()) {
        EndPass();
        return FALSE;
    }
    m_FFP.BeginDebugFrame();
    m_FrameState.Phase = CKFF_FRAME_SCENE;
    return TRUE;
}

CKBOOL CKWebGPURasterizerContext::EndScene() {
    if (!Ready() || !m_FrameState.IsSceneActive())
        return FALSE;
    m_FrameState.Phase = CKFF_FRAME_IDLE;
    EndPass();
    return TRUE;
}

bool CKWebGPURasterizerContext::Composite() {
    if (!scene.view || m_FrameState.Composited)
        return true;
    Resolve(scene);
    Params params{};
    params.extra[0] = frameOptions.FXAA ? 1.f : 0.f;
    params.extra[1] = frameOptions.Sharpness;
    if (!Screen(native, (scene.resolve ? scene.resolve : scene.view).get(), "post", params,
                CKFFMakeRect(native.width, native.height)))
        return false;
    m_FrameState.Composited = TRUE;
    UpdateTargetExtents();
    return true;
}
CKBOOL CKWebGPURasterizerContext::BeginOverlayPhase() {
    if (!Ready())
        return FALSE;
    if (target) {
        Diag(CKRST_DIAG_OVERLAY_ON_TARGET);
        return FALSE;
    }
    if (m_FrameState.Phase != CKFF_FRAME_IDLE)
        return FALSE;
    if (!PrepareFrameTarget() || !Composite()) {
        EndPass();
        return FALSE;
    }
    m_FrameState.Phase = CKFF_FRAME_OVERLAY;
    BindTarget();
    return TRUE;
}

void CKWebGPURasterizerContext::FinishFrame() {
    Submit();
    Pump();
    m_BufferUses.Retire(GetCompletedSubmitId());
    auto &page = pages[m_FrameNumber % 3];
    page.vertices.offset = page.indices.offset = page.constants.offset = 0;
    m_FrameState.FinishFrame();
    m_FFP.SetFrameNumber(++m_FrameNumber);
    m_Stats.DrawCalls = m_FrameDrawCalls;
    m_Stats.Primitives = m_FramePrimitives;
    m_Stats.Passes = m_FramePasses;
    m_Stats.Clears = m_FrameClears;
    m_Stats.TextureUploads = m_FrameTextureUploads;
    m_Stats.BufferUploads = m_FrameBufferUploads;
    m_FrameDrawCalls = m_FramePrimitives = m_FramePasses = m_FrameClears = 0;
    m_FrameTextureUploads = m_FrameBufferUploads = 0;
    DeliverReadbacks();
}

CKBOOL CKWebGPURasterizerContext::BackToFront(CKBOOL vsync) {
    if (!Ready() || m_FrameState.IsSceneActive())
        return FALSE;
    bool ok = true;
    if (target) {
        Resolve(*target);
        GenerateMips(textures.at(m_TargetState.Texture));
    } else if (m_FrameState.Open) {
        ok = Composite();
        if (ok && !m_BackBufferTexture)
            ok = Present(vsync);
        m_FrameState.NativePresented = ok;
    }
    FinishFrame();
    return ok && Ready();
}

bool CKWebGPURasterizerContext::CreateSurface(Surface &dst, int w, int h, int samples, const Texture *t, int layer,
                                              bool) {
    EndPass();
    Surface s;
    s.width = w;
    s.height = h;
    s.samples = std::max(samples, 1);
    s.owned = !t;
    s.depthOnly = t && t->format == WGPUTextureFormat_Depth32Float;
    if (!s.depthOnly) {
        if (t)
            s.format = t->format;
        s.color = t ? t->name
                    : NewTexture(w, h, 1, 1, 1, s.format,
                                 WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding |
                                     WGPUTextureUsage_CopySrc | WGPUTextureUsage_CopyDst);
        if (!s.color)
            return false;
        if (t && t->volume)
            s.slice = layer;
        s.view = View(s.color.get(), 0, t && t->cube ? layer : 0);
        if (samples > 1) {
            s.msaa = NewTexture(w, h, 1, 1, samples, s.format, WGPUTextureUsage_RenderAttachment);
            s.resolve = s.view;
            s.view = View(s.msaa.get());
        }
    }
    s.depth = s.depthOnly ? t->name
                          : NewTexture(w, h, 1, 1, s.samples, WGPUTextureFormat_Depth24PlusStencil8,
                                       WGPUTextureUsage_RenderAttachment);
    if (!s.depth)
        return false;
    s.zview = View(s.depth.get());
    if (!s.zview || (!s.view && !s.depthOnly))
        return false;
    dst = std::move(s);
    return true;
}

WGPURenderPassEncoder CKWebGPURasterizerContext::BeginPass(Surface &s) {
    if (pass)
        return pass.get();
    WGPURenderPassDescriptor d = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    WGPURenderPassColorAttachment c = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    WGPURenderPassDepthStencilAttachment z = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    if (s.view) {
        c.view = s.view.get();
        c.resolveTarget = s.resolve.get();
        c.depthSlice = s.slice;
        c.loadOp = WGPULoadOp_Load;
        c.storeOp = WGPUStoreOp_Store;
        d.colorAttachmentCount = 1;
        d.colorAttachments = &c;
    }
    if (s.zview) {
        z.view = s.zview.get();
        z.depthClearValue = 1.f;
        z.depthLoadOp = WGPULoadOp_Load;
        z.depthStoreOp = WGPUStoreOp_Store;
        if (!s.depthOnly) {
            z.stencilLoadOp = WGPULoadOp_Load;
            z.stencilStoreOp = WGPUStoreOp_Store;
        }
        d.depthStencilAttachment = &z;
    }
    pass.reset(wgpuCommandEncoderBeginRenderPass(Encoder(), &d), wgpuRenderPassEncoderRelease);
    ++m_FramePasses;
    m_FrameState.PassOpen = TRUE;
    return pass.get();
}

bool CKWebGPURasterizerContext::Screen(Surface &s, WGPUTextureView src, const char *entry, const Params &params,
                                       CKRECT r, unsigned flags, unsigned stencil) {
    EndPass();
    const std::string fn(entry);
    bool clear = fn == "clear" || fn == "clearZ", vol = fn == "mip3";
    bool sample = fn == "post" || fn == "present" || fn == "mip" || vol;
    bool uniform = fn != "present" && fn != "mip";
    auto key = fn + ":" + std::to_string(s.format) + ":" + std::to_string(s.samples) + ":" + std::to_string(flags) +
               (s.depthOnly ? "depth"
                : s.zview   ? "z"
                            : "");
    auto &pipeline = effects[key];
    if (!pipeline) {
        WGPURenderPipelineDescriptor d = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        d.vertex.module = screen.get();
        d.vertex.entryPoint = StringView("vs");
        d.multisample.count = s.samples;
        WGPUFragmentState f = WGPU_FRAGMENT_STATE_INIT;
        f.module = screen.get();
        f.entryPoint = StringView(entry);
        d.fragment = &f;
        WGPUColorTargetState c = WGPU_COLOR_TARGET_STATE_INIT;
        if (!s.depthOnly) {
            c.format = s.format;
            c.writeMask = clear ? ((flags & CKRST_CTXCLEAR_COLOR) ? 15 : 0) : fn == "quantize" ? flags : 15;
            f.targetCount = 1;
            f.targets = &c;
        }
        WGPUDepthStencilState z = WGPU_DEPTH_STENCIL_STATE_INIT;
        if (s.zview) {
            z.format = s.depthOnly ? WGPUTextureFormat_Depth32Float : WGPUTextureFormat_Depth24PlusStencil8;
            z.depthCompare = WGPUCompareFunction_Always;
            z.depthWriteEnabled =
                fn != "quantize" && (flags & CKRST_CTXCLEAR_DEPTH) ? WGPUOptionalBool_True : WGPUOptionalBool_False;
            if (clear && !s.depthOnly && (flags & CKRST_CTXCLEAR_STENCIL))
                z.stencilBack.passOp = z.stencilFront.passOp = WGPUStencilOperation_Replace;
            d.depthStencil = &z;
        }
        pipeline.reset(wgpuDeviceCreateRenderPipeline(device.get(), &d), wgpuRenderPipelineRelease);
        if (!pipeline)
            return false;
    }
    WGPUBindGroupEntry entries[3] = {WGPU_BIND_GROUP_ENTRY_INIT, WGPU_BIND_GROUP_ENTRY_INIT,
                                     WGPU_BIND_GROUP_ENTRY_INIT};
    unsigned count = 0;
    Ref<WGPUBuffer> buffer;
    if (uniform) {
        buffer = NewBuffer(sizeof(params), WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst);
        wgpuQueueWriteBuffer(queue.get(), buffer.get(), 0, &params, sizeof(params));
        entries[count].binding = 0;
        entries[count].size = sizeof(params);
        entries[count++].buffer = buffer.get();
    }
    if (src) {
        entries[count].binding = vol ? 3 : 1;
        entries[count++].textureView = src;
    }
    Ref<WGPUSampler> linear;
    if (sample) {
        CKSamplerDesc desc = {CKRST_FILTER_LINEAR, CKRST_FILTER_LINEAR, CKRST_FILTER_NONE,
                              CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP};
        linear = Sampler(desc, false);
        entries[count].binding = 2;
        entries[count++].sampler = linear.get();
    }
    WGPUBindGroupDescriptor g = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    g.layout = wgpuRenderPipelineGetBindGroupLayout(pipeline.get(), 0);
    g.entries = entries;
    g.entryCount = count;
    auto group = wgpuDeviceCreateBindGroup(device.get(), &g);
    wgpuBindGroupLayoutRelease(g.layout);
    if (!group)
        return false;
    auto p = BeginPass(s);
    wgpuRenderPassEncoderSetPipeline(p, pipeline.get());
    wgpuRenderPassEncoderSetBindGroup(p, 0, group, 0, nullptr);
    wgpuBindGroupRelease(group);
    wgpuRenderPassEncoderSetViewport(p, float(r.left), float(r.top), float(r.right - r.left), float(r.bottom - r.top),
                                     clear ? params.extra[0] : 0, clear ? params.extra[0] : 1);
    if (s.zview && !s.depthOnly)
        wgpuRenderPassEncoderSetStencilReference(p, stencil & 255);
    wgpuRenderPassEncoderDraw(p, 3, 1, 0, 0);
    EndPass();
    return true;
}
