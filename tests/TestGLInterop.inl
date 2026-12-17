// Included by the OpenGL variant of the shared rasterizer pixel fixture.
void CheckGLProgramCache()
{
    using namespace CKGLProgramCache;
    Header header{};
    XArray<unsigned char> data;
    data.Resize(sizeof(Header) + 16);
    data.Memset(0x5a);
    Seal(data, 123, 7);
    TestCheck(Validate(data, 123, header) && header.Length == 16 && header.Format == 7, "valid binary");
    TestCheck(!Validate(data, 124, header), "binary moved to another shader key");
    for (int i = 0; i < data.Size(); ++i) {
        data[i] ^= 1;
        TestCheck(!Validate(data, 123, header), "damaged header or payload");
        data[i] ^= 1;
    }
    data.PushBack(0);
    TestCheck(!Validate(data, 123, header), "trailing data");
    data.Resize(data.Size() - 2);
    TestCheck(!Validate(data, 123, header), "truncated payload");
    data.Resize(4);
    TestCheck(!Validate(data, 123, header), "legacy format");
}

GLsync APIENTRY FailFrameFence(GLenum, GLbitfield) { return nullptr; }
GLenum APIENTRY FailFrameWait(GLsync, GLbitfield, GLuint64) { return GL_WAIT_FAILED; }

void CheckGLUniformRollover(CKRasterizerContext *ctx)
{
    // A changing world matrix writes at least 256 bytes per draw. Cross the
    // 1 MiB page in one frame, leaving both the first and last draws visible.
    const VxVector triangle[] = {{-0.5f, -1.f, 0.5f}, {0.5f, -1.f, 0.5f}, {0.f, 1.f, 0.5f}};
    Pixels pixels;
    RenderAndRead(ctx, CKRST_CTXCLEAR_COLOR, nullptr, [&]() {
        VxMatrix world = VxMatrix::Identity();
        world[3][0] = -0.5f;
        ctx->SetTransformMatrix(VXMATRIX_WORLD, world);
        TestCheck(DrawColorTriangle(ctx, triangle, kRed), "first GL uniform range");
        for (int i = 0; i < 4096; ++i) {
            world[3][0] = 2.f + (i & 1);
            ctx->SetTransformMatrix(VXMATRIX_WORLD, world);
            TestCheck(DrawColorTriangle(ctx, triangle, kBlue), "advance GL uniform range");
        }
        world[3][0] = 0.5f;
        ctx->SetTransformMatrix(VXMATRIX_WORLD, world);
        TestCheck(DrawColorTriangle(ctx, triangle, kGreen), "last GL uniform range");
        ctx->SetTransformMatrix(VXMATRIX_WORLD, VxMatrix::Identity());
    }, pixels);
    TestCheck(PixelNear(pixels, kWidth / 4, kHeight / 2, 255, 0, 0) &&
              PixelNear(pixels, kWidth * 3 / 4, kHeight / 2, 0, 255, 0), "GL uniform page rollover");
}

void CheckGLInterop(Backend &b)
{
    SDL_GLContext owner = SDL_GL_CreateContext(b.Window);
    CKGLFunctions gl;
    TestCheck(owner && gl.Load(), "host OpenGL context");
    auto props = SDL_GetWindowProperties(b.Window);
    TestCheck(SDL_SetPointerProperty(props, CKGL_CONTEXT_PROPERTY, owner), "offer a host context");

    GLuint name = 0, vao = 0, sampler = 0, buffer = 0;
    gl.GenTextures(1, &name);
    gl.ActiveTexture(GL_TEXTURE3);
    gl.BindTexture(GL_TEXTURE_2D, name);
    gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    gl.GenVertexArrays(1, &vao);
    gl.BindVertexArray(vao);
    gl.GenSamplers(1, &sampler);
    gl.BindSampler(3, sampler);
    gl.GenBuffers(1, &buffer);
    gl.BindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
    gl.BufferData(GL_PIXEL_PACK_BUFFER, 1024, nullptr, GL_STREAM_READ);
    gl.BindBufferBase(GL_UNIFORM_BUFFER, 3, buffer);
    gl.PixelStorei(GL_PACK_ROW_LENGTH, 19);
    gl.PixelStorei(GL_UNPACK_ALIGNMENT, 8);
    gl.Enable(GL_BLEND);
    gl.Enable(GL_SCISSOR_TEST);
    gl.Viewport(1, 2, 17, 9);
    gl.Scissor(2, 4, 11, 8);
    gl.DepthMask(GL_FALSE);
    gl.ColorMaski(0, 0, 1, 0, 1);
    gl.ColorMaski(1, 1, 0, 1, 0);
    gl.Disablei(GL_BLEND, 1);
    if (gl.BlendFuncSeparatei) {
        gl.BlendFuncSeparatei(1, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
        gl.BlendEquationSeparatei(1, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT);
    }
    CKGLState before = {};
    before.Save(gl);
    gl.ActiveTexture(GL_TEXTURE3);
    auto verify = [&] {
        TestCheck(SDL_GL_GetCurrentContext() == owner, "restore host current context");
        // Check attachment one independently of the engine's state snapshot.
        GLboolean mask[4] = {};
        gl.GetBooleani_v(GL_COLOR_WRITEMASK, 1, mask);
        TestCheck(mask[0] && !mask[1] && mask[2] && !mask[3] && !gl.IsEnabledi(GL_BLEND, 1),
                  "preserve per-attachment color masks and blend enables");
        if (gl.BlendFuncSeparatei) {
            GLint src = 0, eq = 0;
            gl.GetIntegeri_v(GL_BLEND_SRC_RGB, 1, &src);
            gl.GetIntegeri_v(GL_BLEND_EQUATION_ALPHA, 1, &eq);
            TestCheck(src == GL_SRC_ALPHA && eq == GL_FUNC_REVERSE_SUBTRACT,
                      "preserve per-attachment blend factors and equations");
        }
        CKGLState after = {};
        after.Save(gl);
        gl.ActiveTexture(GL_TEXTURE3);
        TestCheck(gl.GetError() == GL_NO_ERROR, "host operations have no pending GL errors");
        TestCheck(!memcmp(&before, &after, sizeof(after)), "restore host bindings, pixel transfer and render state");
    };
    auto *ctx = b.Driver->CreateContext();
    auto create = [&] {
        return ctx->Create((WIN_HANDLE)b.Window, 0, 0, 64, 64, 32, FALSE, 0, 24, 8);
    };
    TestCheck(ctx && create(), "borrow context");
    verify();
    CKTextureDesc desc;
    desc.Flags = CKRST_TEXTURE_RENDERTARGET | CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
    VxPixelFormat2ImageDesc(_32_ARGB8888, desc.Format);
    desc.Format.Width = desc.Format.Height = 64;
    desc.MipMapCount = 1;
    CKDWORD handle = 0;
    auto import = [&] { return CKGLImportTexture(ctx, &desc, owner, name, GL_TEXTURE_2D, &handle); };
    TestCheck(!CKGLImportTexture(b.Context, &desc, owner, name, GL_TEXTURE_2D, &handle), "reject another context");
    verify();
    desc.Depth = 2;
    TestCheck(!import() && !handle, "reject an array described as a 2D texture");
    desc.Depth = 1;
    desc.Format.Width = 32;
    TestCheck(!import() && !handle, "reject incorrect size");
    desc.Format.Width = 64;
    desc.MipMapCount = 2;
    TestCheck(!import(), "reject an absent mip level");
    desc.MipMapCount = 1;
    TestCheck(!CKGLImportTexture(ctx, &desc, owner, name, GL_TEXTURE_3D, &handle), "reject incorrect target");
    CKBOOL worker = TRUE;
    std::thread wrong([&] { worker = import(); });
    wrong.join();
    TestCheck(!worker && !handle, "reject import on a worker");
    TestCheck(import() && handle && ctx->SetBackBufferTexture(handle), "bind host texture");
    verify();
    TestCheck(!ctx->DeleteObject(handle, CKRST_OBJ_TEXTURE), "protect bound backbuffer");
    CKDWORD alias = 0;
    TestCheck(CKGLImportTexture(ctx, &desc, owner, name, GL_TEXTURE_2D, &alias) && alias != handle,
              "second handle to the same host storage");
    TestCheck(!ctx->SetTargetTexture(alias, 0, 0, CKRST_CUBEFACE_XPOS) &&
              !ctx->CopyToTexture(alias, nullptr, nullptr, CKRST_CUBEFACE_XPOS),
              "another handle cannot overwrite the bound backbuffer");
    TestCheck(ctx->DeleteObject(alias, CKRST_OBJ_TEXTURE), "release the alias");
    CKRasterizerCapsDesc caps;
    CKRasterizerNativeCapsDesc driverCaps;
    TestCheck(ctx->GetCaps(&caps) && b.Driver->GetNativeCaps(&driverCaps) &&
              caps.MaxMSAASamples == driverCaps.MaxMSAASamples &&
              (caps.Features & CKRST_CAPS_STENCIL_WRITE_MASK) &&
              bool(caps.Features & CKRST_CAPS_MSAA) == (caps.MaxMSAASamples > 1) &&
              bool(driverCaps.Features & CKRST_CAPS_MSAA) == (caps.MaxMSAASamples > 1),
              "published caps agree with GL context capabilities");
    CKRasterizerOptions options;
    options.RenderScale = 0.75f;
    options.MSAASamples = caps.MaxMSAASamples;
    TestCheck(ctx->SetOptions(&options), "highest probed MSAA count");
    options.MSAASamples = 3;
    TestCheck(!ctx->SetOptions(&options), "invalid sample count preserves the supported settings");
    SetDiffuseState(ctx);
    BeginFrame(ctx, CKRST_CTXCLEAR_COLOR);
    TestCheck(!ctx->Resize(0, 0, 16, 16, 0) && !ctx->SetBackBufferTexture(0),
              "active frame prevents replacement of presentation surfaces");
    TestCheck(DrawColorTriangle(ctx, kCenterTriangle, kGreen), "draw to host texture");
    EndFrame(ctx);
    verify();
    Pixels pixels;
    ReadBackbuffer(ctx, pixels);
    ExpectCenter(pixels, 0, 255, 0, "external backbuffer reflects the draw");
    verify();
    SetDiffuseState(b.Context);
    BeginFrame(b.Context, CKRST_CTXCLEAR_COLOR);
    TestCheck(DrawColorTriangle(b.Context, kCenterTriangle, kBlue), "draw on the independent device");
    EndFrame(b.Context);
    ReadBackbuffer(b.Context, pixels);
    ExpectCenter(pixels, 0, 0, 255, "independent device has its own presentation surface");
    verify();
    CheckGLUniformRollover(b.Context);
    static_cast<CKGLRasterizerContext *>(b.Context)->UseMutableBuffersForTests();
    CheckGLUniformRollover(b.Context);
    verify();
    ReadBackbuffer(ctx, pixels);
    ExpectCenter(pixels, 0, 255, 0, "the borrowed device retained the original frame");
    verify();
    TestCheck(ctx->Resize(8, 9, 0, 0, VX_RESIZE_NOSIZE), "move without resizing");
    auto moved = ReadContextDesc(ctx);
    TestCheck(moved.PosX == 8 && moved.PosY == 9 && moved.Width == 64 && moved.Height == 64 &&
              !ctx->DeleteObject(handle, CKRST_OBJ_TEXTURE), "a move preserves the custom backbuffer");
    TestCheck(!ctx->Resize(3, 5, 32, 32, ~0u) && !ctx->Resize(0, 0, INT_MAX, 64, 0),
              "reject unknown flags and oversized targets");
    ReadBackbuffer(ctx, pixels);
    ExpectCenter(pixels, 0, 255, 0, "failed resize retains existing pixels");

    CKTextureDesc small = desc;
    small.Format.Width = small.Format.Height = 8;
    CKDWORD temporary = 0;
    TestCheck(ctx->CreateTexture(&small, &temporary) &&
              !ctx->SetBackBufferTexture(temporary) &&
              ctx->SetTargetTexture(temporary, 0, 0, CKRST_CUBEFACE_XPOS), "temporary RTT selection");
    TestCheck(!ctx->BeginOverlayPhase(), "reject native overlay on an RTT");
    TestCheck(ctx->Clear(CKRST_CTXCLEAR_COLOR, 0x400000ff, 1.f, 0, 0, nullptr) &&
              ctx->BackToFront(FALSE), "render a temporary RTT");
    ReadBackbuffer(ctx, pixels);
    ExpectCenter(pixels, 0, 255, 0, "custom backbuffer survives a temporary RTT");
    TestCheck(ctx->Resize(0, 0, 64, 64, VX_RESIZE_NOMOVE), "reset while a temporary RTT is bound");
    auto reset = ReadContextDesc(ctx);
    TestCheck(reset.PosX == 8 && reset.PosY == 9, "reset honors NOMOVE");
    ReadBackbuffer(ctx, pixels);
    TestCheck(pixels.Width == 8 && pixels.Height == 8, "temporary target survives a window reset");
    TestCheck(ctx->SetTargetTexture(0, 0, 0, CKRST_CUBEFACE_XPOS) &&
              ctx->DeleteObject(temporary, CKRST_OBJ_TEXTURE), "release temporary target");
    ReadBackbuffer(ctx, pixels);
    TestCheck(pixels.Width == 64 && pixels.Height == 64, "reset restores the native target");
    verify();
    TestCheck(ctx->DeleteObject(handle, CKRST_OBJ_TEXTURE) && gl.IsTexture(name),
              "same-size reset detaches the imported backbuffer");
    TestCheck(import() && ctx->SetBackBufferTexture(handle), "reattach after reset");
    TestCheck(ctx->Resize(0, 0, 32, 32, 0), "resize detaches the backbuffer");
    CKTextureDesc stored;
    TestCheck(ctx->GetTextureDesc(handle, &stored) && ctx->DeleteObject(handle, CKRST_OBJ_TEXTURE) &&
              gl.IsTexture(name), "release only the imported handle");
    CKDWORD stale = handle;
    TestCheck(import() && handle != stale && !ctx->SetTexture(stale, 0), "reject a stale handle");
    stale = handle;
    TestCheck(ctx->BeginShutdown() && gl.IsTexture(name), "host resources survive shutdown");
    verify();
    TestCheck(create() && import() && stale != handle && !ctx->GetTextureDesc(stale, &stored),
              "recreate with fresh handles");
    ReadbackCapture pending[2];
    BeginFrame(ctx, CKRST_CTXCLEAR_COLOR);
    for (auto &snapshot : pending)
        TestCheck(ctx->RequestReadback(nullptr, VXBUFFER_BACKBUFFER, ReadbackCapture::Callback, &snapshot),
                  "queue an unfinished host readback");
    TestCheck(ctx->BeginShutdown() && ctx->BeginShutdown(), "idempotent shutdown with pending host reads");
    for (const auto &snapshot : pending)
        TestCheck(snapshot.Calls == 1 && !snapshot.Success, "cancel each host read exactly once");
    for (int failure = 0; failure < 2; ++failure) {
        TestCheck(create(), "recreate after shutdown or failed sync");
        ReadbackCapture capture;
        BeginFrame(ctx, CKRST_CTXCLEAR_COLOR);
        TestCheck(ctx->RequestReadback(nullptr, VXBUFFER_BACKBUFFER, ReadbackCapture::Callback, &capture) &&
                  ctx->EndScene(), "queue readback before losing the frame fence");
        static_cast<CKGLRasterizerContext *>(ctx)->SetSyncForTests(
            failure ? nullptr : FailFrameFence, failure ? FailFrameWait : nullptr);
        TestCheck(!ctx->BackToFront(FALSE) && ctx->GetDeviceStatus() != CK_OK && !ctx->BeginScene(),
                  "failed fence never retires in-flight streaming storage");
        TestCheck(ctx->BeginShutdown() && capture.Calls == 1 && !capture.Success,
                  "failed device cancels pending work once");
        verify();
    }
    TestCheck(b.Driver->DestroyContext(ctx), "destroy borrowed context");
    verify();
    SDL_ClearProperty(props, CKGL_CONTEXT_PROPERTY);
    gl.DeleteBuffers(1, &buffer);
    gl.DeleteSamplers(1, &sampler);
    gl.DeleteVertexArrays(1, &vao);
    gl.DeleteTextures(1, &name);
    SDL_GL_DestroyContext(owner);
}

bool SDLCALL FailGLBind(SDL_Window *, SDL_GLContext)
{
    return false;
}

void CheckGLReadbackLifecycle(Backend &b)
{
    struct Probe {
        Backend &backend;
        int calls = 0;
        bool completed = false;
        static void Callback(void *user, const CKRECT *, VXBUFFER_TYPE, const VxImageDescEx *image, CKBOOL ok)
        {
            auto &probe = *static_cast<Probe *>(user);
            ++probe.calls;
            probe.completed = ok && image;
            auto &b = probe.backend;
            TestCheck(!b.Driver->DestroyContext(b.Context), "reject destruction inside a readback callback");
        }
    };
    Probe complete{b}, cancelled{b};
    auto *ctx = static_cast<CKGLRasterizerContext *>(b.Context);
    BeginFrame(ctx, CKRST_CTXCLEAR_COLOR);
    TestCheck(ctx->RequestReadback(nullptr, VXBUFFER_BACKBUFFER, Probe::Callback, &complete),
              "queue readback for reentrant destroy");
    EndFrame(ctx);
    Pixels pixels;
    ReadBackbuffer(ctx, pixels);
    const Uint64 deadline = SDL_GetTicks() + 5000;
    while (!complete.calls && SDL_GetTicks() < deadline) {
        TestCheck(ctx->BackToFront(FALSE), "submit the pending readback");
        SDL_Delay(1);
    }
    TestCheck(complete.calls == 1 && complete.completed, "completion leaves the context alive");

    BeginFrame(ctx, CKRST_CTXCLEAR_COLOR);
    TestCheck(ctx->RequestReadback(nullptr, VXBUFFER_BACKBUFFER, Probe::Callback, &cancelled),
              "queue readback before bind failure");
    TestCheck(ctx->EndScene(), "end the scene without submitting");
    TestCheck(SDL_GL_MakeCurrent(nullptr, nullptr), "detach before exercising the bind failure");
    ctx->SetMakeCurrentForTests(FailGLBind);
    TestCheck(!ctx->BeginShutdown(), "device cleanup reports the failed bind");
    TestCheck(cancelled.calls == 1 && !cancelled.completed, "failure is delivered without a current GL context");
    TestCheck(!ctx->BeginShutdown() && cancelled.calls == 1, "repeated bind failure does not redeliver");
    ctx->SetMakeCurrentForTests(SDL_GL_MakeCurrent);
    TestCheck(b.Driver->DestroyContext(ctx), "driver can finish cleanup outside callback dispatch");
    b.Context = nullptr;
    TestCheck(cancelled.calls == 1 && complete.calls == 1, "each request finishes exactly once");
}

void BackendGLInterop()
{
    RunBackendPixelCheck(CheckGLInterop);
}
