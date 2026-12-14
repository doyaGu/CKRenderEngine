void BackendWebGPUInterop()
{
    TestCheck(SDL_Init(SDL_INIT_VIDEO), "initialize SDL");
    Backend owner, guest;
    TestCheck(OpenBackend(owner, kWidth, kHeight), "open host device");
    auto host = static_cast<CKWebGPURasterizerContext *>(owner.Context)->HostForTests();
    TestCheck(OpenBackend(guest, kWidth, kHeight, &host), "borrow host device");
    auto *ctx = static_cast<CKWebGPURasterizerContext *>(guest.Context);
    TestCheck(ctx->HostForTests().Device == host.Device, "device identity");

    WGPUTextureDescriptor native = WGPU_TEXTURE_DESCRIPTOR_INIT;
    native.dimension = WGPUTextureDimension_2D;
    native.size = {kWidth, kHeight, 1};
    native.format = WGPUTextureFormat_RGBA8Unorm;
    native.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc;
    CKTextureDesc desc;
    VxPixelFormat2ImageDesc(_32_ARGB8888, desc.Format);
    desc.Format.Width = kWidth;
    desc.Format.Height = kHeight;
    desc.Flags = CKRST_TEXTURE_RENDERTARGET;
    CKDWORD handle = 0;
    auto texture = wgpuDeviceCreateTexture(host.Device, &native);
    TestCheck(!CKWebGPUImportTexture(ctx, &desc, host.Device, texture, &handle) && !handle,
              "reject non-renderable texture");
    wgpuTextureRelease(texture);
    native.usage |= WGPUTextureUsage_RenderAttachment;
    texture = wgpuDeviceCreateTexture(host.Device, &native);
    desc.Format.Width++;
    TestCheck(!CKWebGPUImportTexture(ctx, &desc, host.Device, texture, &handle), "reject wrong extent");
    desc.Format.Width--;
    TestCheck(CKWebGPUImportTexture(ctx, &desc, host.Device, texture, &handle), "import host target");
    TestCheck(ctx->SetBackBufferTexture(handle), "use host backbuffer");
    SetDiffuseState(ctx);
    Pixels pixels;
    for (int i = 0; i < 2; ++i) {
        RenderAndRead(ctx, CKRST_CTXCLEAR_COLOR, nullptr, [&]() {
            TestCheck(DrawColorTriangle(ctx, kCenterTriangle, kRed), "draw to external texture");
        }, pixels);
        ExpectCenter(pixels, 255, 0, 0, "imported RGBA backbuffer read as BGRA");
        TestCheck(ctx->PipelineCountForTests() == 1, "same material reuses the pipeline");
    }
    TestCheck(!ctx->DeleteObject(handle, CKRST_OBJ_TEXTURE), "protect bound target");
    TestCheck(ctx->Resize(0, 0, kWidth + 1, kHeight, 0) && ctx->DeleteObject(handle, CKRST_OBJ_TEXTURE),
              "resize unbinds the target");
    TestCheck(CKWebGPUImportTexture(ctx, &desc, host.Device, texture, &handle), "reimport for shutdown");
    CloseBackend(guest);
    TestCheck(CKWebGPUImportTexture(owner.Context, &desc, host.Device, texture, &handle),
              "host resources survive guest shutdown");
    wgpuTextureRelease(texture);
    TestCheck(owner.Context->DeleteObject(handle, CKRST_OBJ_TEXTURE), "release final reference");
    CloseBackend(owner);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
