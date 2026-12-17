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
    // A long run crosses the uniform page boundary. Keep the first and
    // last draws visible so overwriting either snapshot changes the image.
    const VxVector triangle[] = {{-0.5f, -1.f, 0.5f}, {0.5f, -1.f, 0.5f}, {0.f, 1.f, 0.5f}};
    const unsigned before = ctx->UploadWritesForTests();
    RenderAndRead(ctx, CKRST_CTXCLEAR_COLOR, nullptr, [&]() {
        VxMatrix world;
        Vx3DMatrixIdentity(world);
        world[3][0] = -0.5f;
        ctx->SetTransformMatrix(VXMATRIX_WORLD, world);
        TestCheck(DrawColorTriangle(ctx, triangle, kRed), "first transient triangle");
        world[3][0] = 0.5f;
        ctx->SetTransformMatrix(VXMATRIX_WORLD, world);
        for (int i = 0; i < 510; ++i)
            TestCheck(DrawColorTriangle(ctx, triangle, kBlue), "transient triangle");
        TestCheck(DrawColorTriangle(ctx, triangle, kGreen), "last transient triangle");
        world[3][0] = 0;
        ctx->SetTransformMatrix(VXMATRIX_WORLD, world);
    }, pixels);
    TestCheck(PixelNear(pixels, kWidth / 4, kHeight / 2, 255, 0, 0) &&
              PixelNear(pixels, kWidth * 3 / 4, kHeight / 2, 0, 255, 0), "uploads survive page rollover");
    const unsigned writes = ctx->UploadWritesForTests() - before;
    TestCheckf(writes > 0 && writes <= 6, "expected batched uploads for 512 draws, got %u writes", writes);
    TestCheck(ReadStats(ctx).Passes == 1, "full clear shares the host target draw pass");

    CKIndexBufferDesc ibDesc;
    ibDesc.m_MaxIndexCount = 3;
    CKWORD indices[] = {0, 1, 2};
    CKDWORD ib = 0;
    TestCheck(ctx->CreateIndexBuffer(&ibDesc, indices, &ib), "create independent index buffer");
    RenderAndRead(ctx, CKRST_CTXCLEAR_COLOR, nullptr, [&]() {
        TestCheck(DrawColorTriangle(ctx, triangle, kRed), "draw before independent upload");
        auto *patch = static_cast<CKWORD *>(ctx->LockIndexBuffer(ib, 0, 3, CKRST_LOCK_DEFAULT));
        TestCheck(patch != nullptr, "lock independent index buffer");
        memcpy(patch, indices, sizeof(indices));
        TestCheck(ctx->UnlockIndexBuffer(ib), "update independent index buffer");
        TestCheck(DrawColorTriangle(ctx, triangle, kGreen), "draw after independent upload");
    }, pixels);
    ExpectCenter(pixels, 0, 255, 0, "draw after independent buffer update");
    TestCheck(ReadStats(ctx).Passes == 1, "unrelated buffer update keeps the render pass open");
    TestCheck(ctx->DeleteObject(ib, CKRST_OBJ_INDEXBUFFER), "release independent index buffer");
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
