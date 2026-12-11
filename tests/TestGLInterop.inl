// Included by the OpenGL variant of the shared rasterizer pixel fixture.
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
    gl.ColorMask(0, 1, 0, 1);
    CKGLState before = {};
    before.Save(gl);
    gl.ActiveTexture(GL_TEXTURE3);
    auto verify = [&] {
        TestCheck(SDL_GL_GetCurrentContext() == owner, "restore host current context");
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
    SetDiffuseState(ctx);
    BeginFrame(ctx, CKRST_CTXCLEAR_COLOR);
    TestCheck(DrawColorTriangle(ctx, kCenterTriangle, kGreen), "draw to host texture");
    EndFrame(ctx);
    verify();
    Pixels pixels;
    ReadBackbuffer(ctx, pixels);
    ExpectCenter(pixels, 0, 255, 0, "external backbuffer reflects the draw");
    verify();
    TestCheck(ctx->Resize(0, 0, 64, 64, 0), "reset at the original resolution");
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
    TestCheck(b.Driver->DestroyContext(ctx), "destroy borrowed context");
    verify();
    SDL_ClearProperty(props, CKGL_CONTEXT_PROPERTY);
    gl.DeleteBuffers(1, &buffer);
    gl.DeleteSamplers(1, &sampler);
    gl.DeleteVertexArrays(1, &vao);
    gl.DeleteTextures(1, &name);
    SDL_GL_DestroyContext(owner);
}

void BackendGLInterop()
{
    RunBackendPixelCheck(CheckGLInterop);
}
