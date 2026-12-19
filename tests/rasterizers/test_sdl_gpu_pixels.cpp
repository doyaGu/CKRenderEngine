// Pixel coverage for the complete SDL_gpu rasterizer.
#include "XBuffer.h"
#include "CKSdlGpuRasterizerContext.h"
#include "CKSdlGpuNativeShaders.h"
#include "CKSdlGpuShaders.h"
#include "CKSdlGpuShaderPack.h"
#include "CKSdlGpuPresentStage.h"
#include <SDL3/SDL.h>
#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif
#include <cstdio>
#include <cstring>
#include <algorithm>

bool CheckSdlGpuNegativePitchUploads(CKSdlGpuRasterizerContext &backend);
bool CheckSdlGpuPackedMipChannels(CKSdlGpuRasterizerContext &backend);

static bool CheckReadback(CKSdlGpuRasterizerContext &backend, const CKSdlGpuReadbackTicket &ticket,
                          const XBuffer<CKDWORD> &expected, unsigned tolerance, const char *name)
{
    const XArray<CKBYTE> &data = backend.GetReadbackData(ticket);
    if (backend.PollReadback(ticket, TRUE) != CKRST_READBACK_READY || data.Size() != expected.Size() * 4) return false;
    for (size_t i = 0; i < expected.Size(); ++i) {
        CKDWORD pixel = 0;
        std::memcpy(&pixel, data.Begin() + i * 4, 4);
        for (unsigned channel = 0; channel < 32; channel += 8)
            if (unsigned(std::abs(int((pixel >> channel) & 255) - int((expected[i] >> channel) & 255))) > tolerance) {
                std::fprintf(stderr, "%s pixel %u: %08x expected %08x (tolerance %u)\n", name,
                    unsigned(i), unsigned(pixel), unsigned(expected[i]), tolerance);
                return false;
            }
    }
    return true;
}

static bool CheckExactCopyMatchesBlit(SDL_Window *window)
{
    const char *driver = SDL_getenv("CKRE_SDL_GPU_DRIVER");
    if (driver && SDL_strcmp(driver, "auto") == 0) driver = nullptr;
#ifdef _WIN32
    if (!driver) driver = CKRE_ENABLE_DIRECTX ? "direct3d12" : "vulkan";
#endif
    SDL_GPUDevice *device = SDL_CreateGPUDevice(
        SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV | SDL_GPU_SHADERFORMAT_MSL, true, driver);
    if (!device) {
        std::fprintf(stderr, "copy equivalence device: %s\n", SDL_GetError());
        return false;
    }

    bool claimed = false;
    SDL_GPUTexture *source = nullptr, *copied = nullptr, *blitted = nullptr;
    SDL_GPUTransferBuffer *upload = nullptr, *copyDownload = nullptr, *blitDownload = nullptr;
    SDL_GPUCommandBuffer *commands = nullptr;
    SDL_GPUFence *fence = nullptr;
    auto cleanup = [&]() {
        if (commands) SDL_CancelGPUCommandBuffer(commands);
        if (fence) SDL_ReleaseGPUFence(device, fence);
        if (upload) SDL_ReleaseGPUTransferBuffer(device, upload);
        if (copyDownload) SDL_ReleaseGPUTransferBuffer(device, copyDownload);
        if (blitDownload) SDL_ReleaseGPUTransferBuffer(device, blitDownload);
        if (source) SDL_ReleaseGPUTexture(device, source);
        if (copied) SDL_ReleaseGPUTexture(device, copied);
        if (blitted) SDL_ReleaseGPUTexture(device, blitted);
        if (claimed) SDL_ReleaseWindowFromGPUDevice(device, window);
        SDL_DestroyGPUDevice(device);
    };
    auto fail = [&](const char *operation) {
        std::fprintf(stderr, "copy equivalence %s: %s\n", operation, SDL_GetError());
        cleanup();
        return false;
    };

    if (!SDL_ClaimWindowForGPUDevice(device, window)) return fail("claim window");
    claimed = true;
    constexpr unsigned width = 17, height = 13, bytes = width * height * 4;
    SDL_GPUTextureCreateInfo textureInfo = {};
    textureInfo.type = SDL_GPU_TEXTURETYPE_2D;
    textureInfo.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    textureInfo.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    textureInfo.width = width; textureInfo.height = height;
    textureInfo.layer_count_or_depth = textureInfo.num_levels = 1;
    textureInfo.sample_count = SDL_GPU_SAMPLECOUNT_1;
    source = SDL_CreateGPUTexture(device, &textureInfo);
    copied = SDL_CreateGPUTexture(device, &textureInfo);
    blitted = SDL_CreateGPUTexture(device, &textureInfo);
    if (!source || !copied || !blitted) return fail("create texture");

    SDL_GPUTransferBufferCreateInfo transferInfo = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, bytes, 0};
    upload = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    transferInfo.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    copyDownload = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    blitDownload = SDL_CreateGPUTransferBuffer(device, &transferInfo);
    if (!upload || !copyDownload || !blitDownload) return fail("create transfer buffer");

    XBuffer<CKDWORD> expected(width * height);
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            expected[y * width + x] = ((x * 29 + y * 17) & 255) |
                (((x * 11 + y * 37) & 255) << 8) |
                (((x * 43 + y * 7) & 255) << 16) |
                (((x * 3 + y * 19) & 255) << 24);
        }
    }
    void *mapped = SDL_MapGPUTransferBuffer(device, upload, false);
    if (!mapped) return fail("map upload");
    std::memcpy(mapped, expected.Data(), bytes);
    SDL_UnmapGPUTransferBuffer(device, upload);

    commands = SDL_AcquireGPUCommandBuffer(device);
    if (!commands) return fail("acquire commands");
    SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) return fail("begin upload");
    SDL_GPUTextureTransferInfo uploadLocation = {upload, 0, 0, 0};
    SDL_GPUTextureRegion sourceRegion = {};
    sourceRegion.texture = source; sourceRegion.w = width; sourceRegion.h = height; sourceRegion.d = 1;
    SDL_UploadToGPUTexture(copy, &uploadLocation, &sourceRegion, false);
    SDL_EndGPUCopyPass(copy);

    copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) return fail("begin exact copy");
    SDL_GPUTextureLocation sourceLocation = {}, destinationLocation = {};
    sourceLocation.texture = source; destinationLocation.texture = copied;
    SDL_CopyGPUTextureToTexture(copy, &sourceLocation, &destinationLocation, width, height, 1, false);
    SDL_EndGPUCopyPass(copy);

    SDL_GPUBlitInfo blit = {};
    blit.source = {source, 0, 0, 0, 0, width, height};
    blit.destination = {blitted, 0, 0, 0, 0, width, height};
    blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
    blit.flip_mode = SDL_FLIP_NONE;
    blit.filter = SDL_GPU_FILTER_LINEAR;
    SDL_BlitGPUTexture(commands, &blit);

    copy = SDL_BeginGPUCopyPass(commands);
    if (!copy) return fail("begin download");
    SDL_GPUTextureRegion copiedRegion = sourceRegion, blittedRegion = sourceRegion;
    copiedRegion.texture = copied; blittedRegion.texture = blitted;
    SDL_GPUTextureTransferInfo copyDestination = {copyDownload, 0, 0, 0};
    SDL_GPUTextureTransferInfo blitDestination = {blitDownload, 0, 0, 0};
    SDL_DownloadFromGPUTexture(copy, &copiedRegion, &copyDestination);
    SDL_DownloadFromGPUTexture(copy, &blittedRegion, &blitDestination);
    SDL_EndGPUCopyPass(copy);

    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    commands = nullptr;
    if (!fence || !SDL_WaitForGPUFences(device, true, &fence, 1)) return fail("submit/wait");
    if (!SDL_QueryGPUFence(device, fence)) {
        SDL_SetError("A completed GPU fence must remain signaled");
        return fail("query completed fence");
    }
    const void *copyBytes = SDL_MapGPUTransferBuffer(device, copyDownload, false);
    const void *blitBytes = SDL_MapGPUTransferBuffer(device, blitDownload, false);
    if (!copyBytes || !blitBytes) {
        if (copyBytes) SDL_UnmapGPUTransferBuffer(device, copyDownload);
        if (blitBytes) SDL_UnmapGPUTransferBuffer(device, blitDownload);
        return fail("map download");
    }
    const bool exact = std::memcmp(copyBytes, expected.Data(), bytes) == 0 &&
                       std::memcmp(blitBytes, expected.Data(), bytes) == 0 &&
                       std::memcmp(copyBytes, blitBytes, bytes) == 0;
    if (!exact) {
        const auto *copyPixels = static_cast<const CKDWORD *>(copyBytes);
        const auto *blitPixels = static_cast<const CKDWORD *>(blitBytes);
        for (unsigned i = 0; i < width * height; ++i) {
            if (copyPixels[i] == expected[i] && blitPixels[i] == expected[i] && copyPixels[i] == blitPixels[i]) continue;
            std::fprintf(stderr, "copy equivalence pixel %u: copy=%08x blit=%08x expected=%08x\n",
                         i, unsigned(copyPixels[i]), unsigned(blitPixels[i]), unsigned(expected[i]));
            break;
        }
    }
    SDL_UnmapGPUTransferBuffer(device, copyDownload);
    SDL_UnmapGPUTransferBuffer(device, blitDownload);
    cleanup();
    if (exact) std::puts("SDL_gpu exact copy and 1:1 linear blit are byte-identical for every test pixel");
    return exact;
}

// The embedded shader format of the device.
static SDL_GPUShaderFormat NativeShaderFormat(CKSdlGpuRasterizerContext &backend)
{
    return CKSdlGpuShaderPayloadFormat(backend.GetCaps().ShaderFormat, backend.GetCaps().ShaderProfile);
}

static bool CheckGenericProgram(CKSdlGpuRasterizerContext &backend)
{
    CKShaderDesc vertex, fragment;
    const auto format = NativeShaderFormat(backend);
    CKDWORD vs = 0, fs = 0, program = 0, texture = 0, output = 0, target = 0;
    if (!CKSdlGpuNativeVolumeShaders(format, vertex, fragment) ||
        backend.CreateShader(&vertex, &vs) != CK_OK || backend.CreateShader(&fragment, &fs) != CK_OK) return false;
    auto desc = CKSdlGpuNativeProgram(vs, fs, CKSDL_NATIVE_VOLUME);
    desc.Uniforms[0].Slot = 28; desc.Uniforms[1].Slot = 29;
    desc.Samplers[0].Slot = 7; // one sampler is an ordinary volume input, at an arbitrary logical slot
    if (backend.CreateProgram(&desc, &program) != CK_OK) return false;
    desc = CKFFProgramDesc(); // the program owns declarations and shader references
    backend.DestroyObject(vs, CKRST_OBJ_SHADER); backend.DestroyObject(fs, CKRST_OBJ_SHADER);

    CKTextureDesc image;
    VxPixelFormat2ImageDesc(_32_ARGB8888, image.Format);
    image.Format.Width = image.Format.Height = 4; image.Format.BytesPerLine = 16;
    image.Depth = 2; image.MipMapCount = 1;
    image.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA | CKRST_TEXTURE_VOLUMEMAP;
    if (backend.CreateTexture(&image, nullptr, &texture) != CK_OK) return false;
    XBuffer<CKDWORD> pixels(16, 0xffff0000);
    VxImageDescEx upload = image.Format; upload.Image = reinterpret_cast<CKBYTE *>(pixels.Data());
    for (unsigned z = 0; z < 2; ++z)
        if (backend.UpdateTexture(texture, 0, z, nullptr, &upload) != CK_OK) return false;
    image.Depth = 1; image.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA | CKRST_TEXTURE_RENDERTARGET;
    if (backend.CreateTexture(&image, nullptr, &output) != CK_OK) return false;
    CKRenderTargetDesc attachment; attachment.ColorTexture = output;
    if (backend.CreateRenderTarget(&attachment, &target) != CK_OK) return false;
    CKRenderPassDesc pass; pass.RenderTarget = target; pass.Rect = {0, 0, 4, 4};
    pass.ClearFlags = CKRST_CTXCLEAR_COLOR;
    if (backend.BeginPass(&pass) != CK_OK) return false;
    CKFFPipelineState state;
    CKFFTextureBindings bindings;
    CKFFConstantSet constants;
    auto submit = [&](const CKDrawCommand *source) {
        CKDrawCommand packet = *source;
        packet.Pipeline = state;
        packet.Textures = &bindings;
        packet.Constants = &constants;
        return backend.Draw(&packet);
    };
    state.State = CKDrawStateBuilder().Depth(FALSE, FALSE, VXCMP_ALWAYS).Cull(VXCULL_NONE).
        NoBlend().Topology(VX_TRIANGLELIST).Build();
    state.ScissorEnabled = TRUE; state.Scissor = {0, 0, 2, 4};
    CKSamplerDesc sampler = {CKRST_FILTER_NEAREST, CKRST_FILTER_NEAREST, CKRST_FILTER_NONE,
        CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP, CKRST_ADDRESS_CLAMP, 0, CKRST_COMPARE_NONE};
    bindings[7].Texture = texture; bindings[7].Sampler = sampler;
    const float position[4] = {}, volume[8] = {4, 4, 2, 0, 4, 4, 1, 0};
    if (constants.Set(28, position, sizeof(position)) != CK_OK ||
        constants.Set(29, volume, sizeof(volume)) != CK_OK ||
        constants.Set(29, volume, 16) != CK_OK) return false; // preserve the trailing vector
    CKDrawCommand draw; draw.Program = program; draw.VertexCount = 3; // no vertex buffer/layout
    if (submit(&draw) != CK_OK) return false;
    std::fill(pixels.begin(), pixels.end(), 0xff0000ff);
    if (backend.UpdateTexture(texture, 0, 0, nullptr, &upload) != CK_OK) return false;
    state.Scissor = {2, 0, 4, 4};
    if (submit(&draw) != CK_OK) return false;
    CKReadbackDesc read; CKSdlGpuReadbackTicket ticket;
    if (backend.ReadTexture(output, 0, &read, &ticket) != CK_OK) return false;
    // Repeated bindings/constants, A-B-A values and automatic batch splitting
    // must all preserve the draw at which each slice was selected.
    CKSdlGpuReadbackTicket repeated;
    if (backend.BeginPass(&pass) != CK_OK) return false;
    float sliceParams[8] = {4, 4, 2, 0, 4, 4, 2, 0};
    for (unsigned x = 0; x < 4; ++x) {
        state.Scissor = {int(x), 0, int(x + 1), 4};
        sliceParams[7] = float(x % 2);
        if (constants.Set(29, sliceParams, sizeof(sliceParams)) != CK_OK) return false;
        for (unsigned i = 0; i < 128; ++i) if (submit(&draw) != CK_OK) return false;
    }
    if (backend.ReadTexture(output, 0, &read, &repeated) != CK_OK) return false;

    // Switch compatible pipelines with first a changed uniform offset, then
    // a changed texture, then both. Each column preserves one draw's bindings.
    CKDWORD green = 0;
    CKTextureDesc alternate = image;
    alternate.Depth = 2;
    alternate.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA | CKRST_TEXTURE_VOLUMEMAP;
    if (backend.CreateTexture(&alternate, nullptr, &green) != CK_OK) return false;
    for (unsigned i = 0; i < 16; ++i) pixels[i] = 0xff00ff00;
    for (unsigned z = 0; z < 2; ++z)
        if (backend.UpdateTexture(green, 0, z, nullptr, &upload) != CK_OK) return false;
    CKSdlGpuReadbackTicket switched;
    const CKDrawState original = state.State;
    if (backend.BeginPass(&pass) != CK_OK) return false;
    for (int x = 0; x < 4; ++x) {
        state.Scissor = {x, 0, x + 1, 4};
        state.State = original;
        if (x % 2) state.State.Lo &= ~CKRST_STATE_WRITE_G;
        bindings[7].Texture = x == 2 ? green : texture;
        sliceParams[7] = (x == 1 || x == 2) ? 1.0f : 0.0f;
        if (constants.Set(29, sliceParams, sizeof(sliceParams)) != CK_OK || submit(&draw) != CK_OK) return false;
    }
    state.State = original;
    if (backend.ReadTexture(output, 0, &read, &switched) != CK_OK) return false;
    backend.DestroyObject(green, CKRST_OBJ_TEXTURE);
    backend.DestroyObject(program, CKRST_OBJ_PROGRAM); backend.DestroyObject(texture, CKRST_OBJ_TEXTURE);
    backend.DestroyObject(target, CKRST_OBJ_FRAMEBUFFER); backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
    if (backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
    for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
        pixels[y * 4 + x] = x < 2 ? 0xffff0000 : 0xff800080;
    if (!CheckReadback(backend, ticket, pixels, 1, "generic program ordered update")) return false;
    for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
        pixels[y * 4 + x] = x % 2 ? 0xffff0000 : 0xff0000ff;
    if (!CheckReadback(backend, repeated, pixels, 0, "immutable uniform versions across 512 draws")) return false;
    const CKDWORD columns[4] = {0xff0000ff, 0xffff0000, 0xff00ff00, 0xff0000ff};
    for (unsigned i = 0; i < 16; ++i) pixels[i] = columns[i % 4];
    if (!CheckReadback(backend, switched, pixels, 0, "bindings across compatible pipeline changes")) return false;
    std::puts("SDL_gpu batch reuse: 512 ordered draws, repeated and changed constants, automatic pass continuation passed");
    std::puts("SDL_gpu generic program: procedural input, logical sampler 7, byte slots 28/29, ordered slice update and retained resources passed");

    // Use the existing textured shader to exercise real two-stream/indexed
    // geometry, including descriptors whose memory could be reused next frame.
    auto failGeometryStep = [](const char *step, CKERROR status) {
        std::fprintf(stderr,
                     "SDL_gpu generic geometry failed at %s (CKERROR=%d)\n",
                     step, (int)status);
        return false;
    };
    CKFFShaderSet shaders;
    if (!CKSdlGpuShaderSet(format, shaders))
        return failGeometryStep("load present shaders",
                                CKERR_INVALIDPARAMETER);
    CKERROR status = backend.CreateShader(
        &shaders.Shaders[CKRST_SHADER_PRESENT_VERTEX], &vs);
    if (status != CK_OK)
        return failGeometryStep("create present vertex shader", status);
    status = backend.CreateShader(
        &shaders.Shaders[CKRST_SHADER_PRESENT_FRAGMENT], &fs);
    if (status != CK_OK)
        return failGeometryStep("create present fragment shader", status);
    desc = CKFFBuildProgramInterface(vs, fs, TRUE);
    status = backend.CreateProgram(&desc, &program);
    if (status != CK_OK)
        return failGeometryStep("create present program", status);
    backend.DestroyObject(vs, CKRST_OBJ_SHADER); backend.DestroyObject(fs, CKRST_OBJ_SHADER);
    CKVertexElementDesc element = {CKRST_ATTRIB_POSITION, CKRST_ATTRIBTYPE_FLOAT, 3, FALSE, FALSE, 0};
    CKVertexLayoutDesc layoutDesc = {&element, 1, 12};
    CKDWORD positionLayout = 0, texcoordLayout = 0, otherLayout = 0;
    status = backend.CreateVertexLayout(&layoutDesc, &positionLayout);
    if (status != CK_OK)
        return failGeometryStep("create position layout", status);
    status = backend.CreateVertexLayout(&layoutDesc, &otherLayout);
    if (status != CK_OK)
        return failGeometryStep("create alternate position layout", status);
    element.Attrib = CKRST_ATTRIB_TEXCOORD0; element.Count = 2; layoutDesc.Stride = 8;
    status = backend.CreateVertexLayout(&layoutDesc, &texcoordLayout);
    if (status != CK_OK)
        return failGeometryStep("create texcoord layout", status);
    status = backend.CreateTexture(&image, nullptr, &output);
    if (status != CK_OK)
        return failGeometryStep("create geometry target texture", status);
    attachment.ColorTexture = output;
    status = backend.CreateRenderTarget(&attachment, &target);
    if (status != CK_OK)
        return failGeometryStep("create geometry target", status);
    pass.RenderTarget = target;
    status = backend.BeginPass(&pass);
    if (status != CK_OK)
        return failGeometryStep("begin geometry pass", status);
    state.ScissorEnabled = FALSE;
    bindings[CKFF_SLOT_PRESENT] = CKFFTextureSlot();
    const float present[4] = {0.25f, 0.25f, 0, 0};
    if (CKFFSetConstants(
            &constants, CKRST_BLOCK_PRESENT_PARAMS, present, 1) != CK_OK)
        return failGeometryStep("set present constants",
                                CKERR_INVALIDPARAMETER);
    const float positions[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
    const float texcoords[6] = {0, 1, 2, 1, 0, -1};
    const CKWORD indices[3] = {0, 1, 2};
    auto allocate = [&](CKTransientVertexData &vertices, CKTransientVertexData &uv,
                        CKTransientIndexData &index, unsigned vertexCount = 3) {
        if (!backend.AllocTransientVertices(vertexCount, positionLayout, &vertices) ||
            !backend.AllocTransientVertices(vertexCount, texcoordLayout, &uv) ||
            !backend.AllocTransientIndices(3, FALSE, &index)) return false;
        std::memset(vertices.Data, 0, vertexCount * 12);
        std::memset(uv.Data, 0, vertexCount * 8);
        std::memcpy(vertices.Data, positions, sizeof(positions));
        std::memcpy(uv.Data, texcoords, sizeof(texcoords));
        std::memcpy(index.Data, indices, sizeof(indices));
        return true;
    };
    CKTransientVertexData vertices, uv;
    CKTransientIndexData index;
    if (!allocate(vertices, uv, index))
        return failGeometryStep("allocate initial transient geometry",
                                CKERR_INVALIDPARAMETER);
    draw = CKDrawCommand(); draw.Program = program; draw.Layout = positionLayout;
    draw.Stream1Layout = texcoordLayout; draw.VertexCount = draw.IndexCount = 3;
    draw.TransientVertices = &vertices; draw.Stream1Transient = &uv; draw.TransientIndices = &index;
    status = submit(&draw);
    if (status != CK_OK)
        return failGeometryStep("submit initial two-stream draw", status);
    auto rejected = [&](const CKDrawCommand &candidate, const char *name) {
        if (submit(&candidate) == CKERR_INVALIDPARAMETER) return true;
        std::fprintf(stderr, "SDL_gpu accepted invalid transient descriptor: %s\n", name);
        return false;
    };
    CKTransientVertexData badVertices = vertices;
    CKDrawCommand badDraw = draw; badDraw.TransientVertices = &badVertices;
    badVertices.Token = 0;
    if (!rejected(badDraw, "zero vertex token")) return false;
    badVertices = vertices; badVertices.Token = index.Token;
    if (!rejected(badDraw, "wrong vertex token")) return false;
    badVertices = vertices; ++badVertices.Count;
    if (!rejected(badDraw, "vertex allocation size")) return false;
    badVertices = vertices; badVertices.Data = const_cast<float *>(positions);
    if (!rejected(badDraw, "vertex allocation pointer")) return false;
    badVertices = vertices; badVertices.Layout = otherLayout;
    if (!rejected(badDraw, "vertex allocation layout")) return false;
    badVertices = vertices; badDraw.Layout = otherLayout;
    if (!rejected(badDraw, "draw layout disagrees with allocation")) return false;
    CKTransientVertexData badUv = uv; ++badUv.Count;
    badDraw = draw; badDraw.Stream1Transient = &badUv;
    if (!rejected(badDraw, "stream 1 allocation size")) return false;
    CKTransientIndexData badIndex = index;
    badDraw = draw; badDraw.TransientIndices = &badIndex;
    badIndex.Token = vertices.Token;
    if (!rejected(badDraw, "wrong index token")) return false;
    badIndex = index; ++badIndex.Count;
    if (!rejected(badDraw, "index allocation size")) return false;
    badIndex = index; badIndex.Data = const_cast<CKWORD *>(indices);
    if (!rejected(badDraw, "index allocation pointer")) return false;
    badIndex = index; badIndex.Index32 = TRUE;
    if (!rejected(badDraw, "index allocation format")) return false;
    if (backend.ReadTexture(output, 0, &read, &ticket) != CK_OK ||
        backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK ||
        !CheckReadback(backend, ticket, XBuffer<CKDWORD>(16, 0xffffffff), 0, "two-stream transient draw")) return false;

    // Distinct geometry in several batches of one submission and in many
    // in-flight submissions must survive staging-buffer reuse. Defer every
    // readback wait until all batches have been encoded and submitted.
    struct GeometryCapture { CKSdlGpuReadbackTicket Ticket; CKDWORD Color; };
    XBuffer<GeometryCapture> geometryCaptures;
    for (unsigned frame = 0; frame < 12; ++frame) {
        for (unsigned batch = 0; batch < 3; ++batch) {
            CKTransientVertexData pooledVertices, pooledUv;
            CKTransientIndexData pooledIndex;
            const unsigned vertexCount = frame % 3 == 1 ? 8192 : 3;
            if (!allocate(pooledVertices, pooledUv, pooledIndex, vertexCount)) return false;
            const bool visible = (frame + batch) % 2 == 0;
            if (!visible) {
                auto *positions = static_cast<float *>(pooledVertices.Data);
                for (unsigned vertex = 0; vertex < 3; ++vertex) positions[vertex * 3] += 10;
            }
            CKDrawCommand pooledDraw = draw;
            pooledDraw.VertexCount = vertexCount;
            pooledDraw.TransientVertices = &pooledVertices;
            pooledDraw.Stream1Transient = &pooledUv;
            pooledDraw.TransientIndices = &pooledIndex;
            pass.ClearFlags = CKRST_CTXCLEAR_COLOR;
            pass.ClearColor = 0xff223344;
            GeometryCapture capture;
            capture.Color = visible ? 0xffffffff : pass.ClearColor;
            if (backend.BeginPass(&pass) != CK_OK || submit(&pooledDraw) != CK_OK ||
                backend.ReadTexture(output, 0, &read, &capture.Ticket) != CK_OK) return false;
            geometryCaptures.PushBack(std::move(capture));
        }
        if (backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
    }
    for (const auto &capture : geometryCaptures)
        if (!CheckReadback(backend, capture.Ticket, XBuffer<CKDWORD>(16, capture.Color), 0,
                           "fence-retired transient batch")) return false;
    std::puts("SDL_gpu transient reuse: 36 ordered batches across 12 submissions passed");

#if defined(CKSDL_GPU_TEST_HOOKS)
    // No readback, idle wait or swapchain request may hide lost Vulkan cleanups.
    if (format == SDL_GPU_SHADERFORMAT_SPIRV) {
        const CKQWORD before = backend.OffscreenCleanupsForTests();
        constexpr unsigned frames = 512;
        for (unsigned frame = 0; frame < frames; ++frame) {
            CKTransientVertexData verts, coords;
            CKTransientIndexData triangles;
            if (!allocate(verts, coords, triangles)) return false;
            CKDrawCommand offscreen = draw;
            offscreen.TransientVertices = &verts;
            offscreen.Stream1Transient = &coords;
            offscreen.TransientIndices = &triangles;
            if (backend.BeginPass(&pass) != CK_OK || submit(&offscreen) != CK_OK ||
                backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        }
        const Uint64 deadline = SDL_GetTicks() + 5000;
        while (backend.GetCompletedSubmitId() < backend.GetLastSubmitId()) {
            if (SDL_GetTicks() >= deadline) return false;
            SDL_Delay(1);
        }
        if (backend.OffscreenCleanupsForTests() - before < frames || backend.GetDeviceStatus() != CK_OK)
            return failGeometryStep("retire offscreen Vulkan submissions", CKERR_INVALIDOPERATION);
        std::puts("Vulkan retired 512 offscreen submissions without readback or presentation");
    }
#endif

    // A draw snapshots both streams and indices immediately, even when the
    // caller changes the same allocation again before any native pass starts.
    CKTextureDesc sampleDesc = image;
    sampleDesc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
    sampleDesc.Format.Width = 2; sampleDesc.Format.Height = 1; sampleDesc.Format.BytesPerLine = 8;
    CKDWORD colors[] = {0xffff0000, 0xff00ff00};
    VxImageDescEx samples = sampleDesc.Format; samples.Image = reinterpret_cast<CKBYTE *>(colors);
    if (backend.CreateTexture(&sampleDesc, &samples, &texture) != CK_OK) return false;
    bindings[CKFF_SLOT_PRESENT].Texture = texture; bindings[CKFF_SLOT_PRESENT].Sampler = sampler;
    for (unsigned mutation = 0; mutation < 3; ++mutation) {
        CKTransientVertexData snapshotVertices, snapshotUv;
        CKTransientIndexData snapshotIndex;
        if (!allocate(snapshotVertices, snapshotUv, snapshotIndex)) return false;
        float redUv[] = {0.25f, 0.5f, 0.25f, 0.5f, 0.25f, 0.5f};
        std::memcpy(snapshotUv.Data, redUv, sizeof(redUv));
        CKDrawCommand snapshotDraw = draw;
        snapshotDraw.TransientVertices = &snapshotVertices;
        snapshotDraw.Stream1Transient = &snapshotUv;
        snapshotDraw.TransientIndices = &snapshotIndex;
        pass.ClearColor = 0xff0000ff; pass.ClearFlags = CKRST_CTXCLEAR_COLOR;
        state.ScissorEnabled = TRUE; state.Scissor = {0, 0, 2, 4};
            if (backend.BeginPass(&pass) != CK_OK || submit(&snapshotDraw) != CK_OK) return false;
        if (mutation == 0) {
            auto *positions = static_cast<float *>(snapshotVertices.Data);
            for (unsigned vertex = 0; vertex < 3; ++vertex) positions[vertex * 3] += 10;
        } else if (mutation == 1) {
            auto *uvs = static_cast<float *>(snapshotUv.Data);
            for (unsigned vertex = 0; vertex < 3; ++vertex) uvs[vertex * 2] = 0.75f;
        } else std::memset(snapshotIndex.Data, 0, sizeof(indices)); // degenerate triangle
        state.Scissor = {2, 0, 4, 4};
        if (submit(&snapshotDraw) != CK_OK) return false;
        std::memcpy(snapshotVertices.Data, positions, sizeof(positions));
        std::memcpy(snapshotUv.Data, redUv, sizeof(redUv));
        std::memcpy(snapshotIndex.Data, indices, sizeof(indices));
        if (backend.ReadTexture(output, 0, &read, &ticket) != CK_OK ||
            backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
            pixels[y * 4 + x] = x < 2 ? colors[0] : mutation == 1 ? colors[1] : pass.ClearColor;
        if (!CheckReadback(backend, ticket, pixels, 0, "transient draw-time snapshot")) return false;
    }
    bindings[CKFF_SLOT_PRESENT] = CKFFTextureSlot();
    backend.DestroyObject(texture, CKRST_OBJ_TEXTURE);
    state.ScissorEnabled = FALSE;
    std::puts("SDL_gpu transient snapshots: position, UV and index mutations between deferred draws passed");

    // Both index widths validate only the requested subrange, including its
    // last element. Persistent updates and transient writes must be rechecked.
    for (bool wide : {false, true}) for (bool persistent : {false, true}) {
        CKTransientVertexData boundsVertices, boundsUv;
        CKTransientIndexData unusedIndex, boundsIndex;
        if (!allocate(boundsVertices, boundsUv, unusedIndex) ||
            !backend.AllocTransientIndices(5, wide ? TRUE : FALSE, &boundsIndex)) return false;
        const unsigned indexSize = wide ? 4 : 2;
        auto writeIndex = [&](unsigned offset, CKDWORD value) {
            std::memcpy(static_cast<CKBYTE *>(boundsIndex.Data) + offset * indexSize, &value, indexSize);
        };
        writeIndex(0, 65535); writeIndex(1, 0); writeIndex(2, 1); writeIndex(3, 2); writeIndex(4, 65535);
        CKDWORD indexBuffer = 0;
        if (persistent) {
            CKBufferDesc buffer;
            buffer.Kind = CKRST_BUFFER_INDEX; buffer.Size = 5 * indexSize;
            buffer.Index32 = wide ? TRUE : FALSE; buffer.Dynamic = TRUE; buffer.InitialData = boundsIndex.Data;
            if (backend.CreateBuffer(&buffer, &indexBuffer) != CK_OK) return false;
        }
        auto updateIndexBuffer = [&](unsigned first, unsigned count) {
            if (!persistent) return true;
            CKBufferUpdateDesc update;
            update.Kind = CKRST_BUFFER_INDEX;
            update.Buffer = indexBuffer;
            update.Offset = first * indexSize;
            update.Size = count * indexSize;
            update.Data = static_cast<CKBYTE *>(boundsIndex.Data) + update.Offset;
            return backend.UpdateBuffer(&update) == CK_OK;
        };
        CKDrawCommand boundsDraw = draw;
        boundsDraw.TransientVertices = &boundsVertices; boundsDraw.Stream1Transient = &boundsUv;
        boundsDraw.TransientIndices = persistent ? nullptr : &boundsIndex;
        boundsDraw.IndexBuffer = indexBuffer; boundsDraw.StartIndex = 1;
        if (backend.BeginPass(&pass) != CK_OK || submit(&boundsDraw) != CK_OK) return false;
        for (CKDWORD invalid : {CKDWORD(3), CKDWORD(wide ? 0x10000 : 0xffff)}) {
            writeIndex(3, invalid);
            if (!updateIndexBuffer(3, 1)) return false;
            if (!rejected(boundsDraw, "out-of-range final index")) return false;
        }
        writeIndex(3, 2);
        if (!updateIndexBuffer(3, 1)) return false;
        if (submit(&boundsDraw) != CK_OK || backend.ReadTexture(output, 0, &read, &ticket) != CK_OK ||
            backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK ||
            !CheckReadback(backend, ticket, XBuffer<CKDWORD>(16, 0xffffffff), 0, "validated index subrange")) return false;
        if (indexBuffer) backend.DestroyObject(indexBuffer, CKRST_OBJ_INDEXBUFFER);
    }
    std::puts("SDL_gpu index bounds: 16/32-bit transient/persistent ranges and modified final indices passed");

    pass.ClearFlags = 0;
    if (backend.BeginPass(&pass) != CK_OK || !rejected(draw, "previous frame before reallocation")) return false;
    CKTransientVertexData currentVertices, currentUv;
    CKTransientIndexData currentIndex;
    if (!allocate(currentVertices, currentUv, currentIndex) ||
        !rejected(draw, "previous frame after reallocation")) return false;
    draw.TransientVertices = &currentVertices; draw.Stream1Transient = &currentUv;
    draw.TransientIndices = &currentIndex;
    badVertices = currentVertices; badVertices.Token = vertices.Token;
    badDraw = draw; badDraw.TransientVertices = &badVertices;
    if (!rejected(badDraw, "old vertex token with reused current storage")) return false;
    badUv = currentUv; badUv.Token = uv.Token;
    badDraw = draw; badDraw.Stream1Transient = &badUv;
    if (!rejected(badDraw, "old stream 1 token with reused current storage")) return false;
    badIndex = currentIndex; badIndex.Token = index.Token;
    badDraw = draw; badDraw.TransientIndices = &badIndex;
    if (!rejected(badDraw, "old index token with reused current storage") || submit(&draw) != CK_OK) return false;
    backend.DestroyObject(program, CKRST_OBJ_PROGRAM); backend.DestroyObject(target, CKRST_OBJ_FRAMEBUFFER);
    backend.DestroyObject(output, CKRST_OBJ_TEXTURE); backend.DestroyObject(positionLayout, CKRST_OBJ_VERTEXLAYOUT);
    backend.DestroyObject(texcoordLayout, CKRST_OBJ_VERTEXLAYOUT); backend.DestroyObject(otherLayout, CKRST_OBJ_VERTEXLAYOUT);
    if (backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
    std::puts("SDL_gpu transient geometry: two streams, indices, descriptor identity and submission expiry passed");
    return true;
}

static bool CheckCompressedMips(CKSdlGpuRasterizerContext &backend)
{
    if (!backend.SupportsTexture2D(_DXT2) || !backend.SupportsTexture2D(_DXT4)) return false;
    const VX_PIXELFORMAT formats[] = {_DXT1, _DXT2, _DXT3, _DXT4, _DXT5};
    const CKDWORD beforePixels[] = {0x80800000, 0x88e70000, 0x88ff0000, 0x80f50000, 0x80ff0000};
    const CKDWORD afterPixels[] = {0x90801000, 0x90cd1c00, 0x90ef1000, 0x88d81e00, 0x88ef1000};
    for (unsigned format = 0; format < 5; ++format) for (bool cube : {false, true}) {
        CKTextureDesc desc;
        VxPixelFormat2ImageDesc(formats[format], desc.Format);
        desc.Format.Width = desc.Format.Height = 4;
        desc.MipMapCount = CKRST_MIPMAP_GENERATE;
        desc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA | (cube ? CKRST_TEXTURE_CUBEMAP : 0);
        CKDWORD texture = 0, output = 0;
        if (backend.CreateTexture(&desc, nullptr, &texture) != CK_OK) return false;
        unsigned char block[16] = {};
        if (!format) {
            block[0] = 31; block[3] = 248;
            for (unsigned y = 0; y < 4; ++y) block[4 + y] = 0xf5; // red, red, transparent, transparent
        } else {
            block[9] = formats[format] == _DXT2 || formats[format] == _DXT4 ? 0x78 : 0xf8;
            if (formats[format] == _DXT2 || formats[format] == _DXT3) std::memset(block, 0x88, 8);
            else block[0] = 128;
        }
        VxImageDescEx upload = desc.Format;
        upload.Image = block; upload.TotalImageSize = format ? 16 : 8;
        for (unsigned layer = 0; layer < (cube ? 6u : 1u); ++layer)
            if (backend.UpdateTexture(texture, 0, layer, nullptr, &upload) != CK_OK) return false;
        CKTextureDesc readDesc;
        VxPixelFormat2ImageDesc(_32_ARGB8888, readDesc.Format);
        readDesc.Format.Width = readDesc.Format.Height = 1;
        readDesc.MipMapCount = 1; readDesc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
        if (backend.CreateTexture(&readDesc, nullptr, &output) != CK_OK) return false;
        auto capture = [&](unsigned layer, CKSdlGpuReadbackTicket &ticket) {
            CKReadbackDesc read;
            return backend.Blit(output, 0, 0, 0, 0, texture, 2, layer, nullptr) == CK_OK &&
                   backend.ReadTexture(output, 0, &read, &ticket) == CK_OK;
        };
        CKSdlGpuReadbackTicket before, after, other;
        if (!capture(0, before)) return false;
        CKDWORD green = 0xff00ff00;
        upload = readDesc.Format; upload.BytesPerLine = 4; upload.Image = reinterpret_cast<CKBYTE *>(&green);
        CKRECT patch = {3, 3, 4, 4};
        if (backend.UpdateTexture(texture, 0, 0, &patch, &upload) != CK_OK || !capture(0, after) ||
            (cube && !capture(5, other)) || backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        if (!CheckReadback(backend, before, {beforePixels[format]}, 0, "compressed old mip") ||
            !CheckReadback(backend, after, {afterPixels[format]}, 0, "compressed patched mip") ||
            (cube && !CheckReadback(backend, other, {beforePixels[format]}, 0, "compressed untouched face"))) return false;
        backend.DestroyObject(texture, CKRST_OBJ_TEXTURE); backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
    }
    for (VX_PIXELFORMAT format : {_DXT2, _DXT4}) {
        CKTextureDesc desc;
        VxPixelFormat2ImageDesc(format, desc.Format);
        desc.Format.Width = desc.Format.Height = 4;
        desc.MipMapCount = CKRST_MIPMAP_GENERATE;
        desc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
        CKDWORD texture = 0, output = 0;
        if (backend.CreateTexture(&desc, nullptr, &texture) != CK_OK) return false;
        unsigned char block[16] = {};
        block[9] = 0xf8; // red endpoint; every other texel has zero alpha
        if (format == _DXT2) std::memset(block, 0x0f, 8);
        else {
            block[0] = 255;
            uint64_t indices = 0;
            for (unsigned i = 0; i < 16; ++i) indices |= uint64_t(i & 1) << (i * 3);
            for (unsigned i = 0; i < 6; ++i) block[2 + i] = (unsigned char)(indices >> (i * 8));
        }
        VxImageDescEx upload = desc.Format;
        upload.Image = block; upload.TotalImageSize = sizeof(block);
        if (backend.UpdateTexture(texture, 0, 0, nullptr, &upload) != CK_OK) return false;
        CKTextureDesc readDesc;
        VxPixelFormat2ImageDesc(_32_ARGB8888, readDesc.Format);
        readDesc.Format.Width = readDesc.Format.Height = 2;
        readDesc.MipMapCount = 1; readDesc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
        if (backend.CreateTexture(&readDesc, nullptr, &output) != CK_OK ||
            backend.Blit(output, 0, 0, 0, 0, texture, 1, 0, nullptr) != CK_OK) return false;
        CKReadbackDesc read;
        CKSdlGpuReadbackTicket ticket;
        if (backend.ReadTexture(output, 0, &read, &ticket) != CK_OK ||
            backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        if (!CheckReadback(backend, ticket, {0x80ff0000, 0x80ff0000, 0x80ff0000, 0x80ff0000},
                           0, "premultiplied alpha-weighted mip")) return false;
        backend.DestroyObject(texture, CKRST_OBJ_TEXTURE); backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
    }
    for (VX_PIXELFORMAT format : {_DXT2, _DXT4}) {
        CKTextureDesc desc;
        VxPixelFormat2ImageDesc(format, desc.Format);
        desc.Format.Width = desc.Format.Height = 4;
        desc.MipMapCount = 2;
        desc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
        CKDWORD texture = 0, output = 0;
        if (backend.CreateTexture(&desc, nullptr, &texture) != CK_OK) return false;
        unsigned char block[16] = {};
        block[9] = 0x78;
        if (format == _DXT2) std::memset(block, 0x88, 8);
        else block[0] = 128;
        VxImageDescEx upload = desc.Format;
        upload.Width = upload.Height = 2;
        upload.Image = block; upload.TotalImageSize = sizeof(block);
        if (backend.UpdateTexture(texture, 1, 0, nullptr, &upload) != CK_OK) return false;
        CKTextureDesc readDesc;
        VxPixelFormat2ImageDesc(_32_ARGB8888, readDesc.Format);
        readDesc.Format.Width = readDesc.Format.Height = 2;
        readDesc.MipMapCount = 1; readDesc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
        if (backend.CreateTexture(&readDesc, nullptr, &output) != CK_OK ||
            backend.Blit(output, 0, 0, 0, 0, texture, 1, 0, nullptr) != CK_OK) return false;
        CKReadbackDesc read;
        CKSdlGpuReadbackTicket ticket;
        if (backend.ReadTexture(output, 0, &read, &ticket) != CK_OK ||
            backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        const CKDWORD expected = format == _DXT2 ? 0x88e70000 : 0x80f50000;
        if (!CheckReadback(backend, ticket, {expected, expected, expected, expected}, 0,
                           "premultiplied explicit mip")) return false;
        backend.DestroyObject(texture, CKRST_OBJ_TEXTURE); backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
    }
    std::puts("SDL_gpu DXT1-5 uploads and mips preserve alpha, individual patches, old readbacks and cube faces");
    return true;
}

static bool CheckGpuVolumeMips(CKSdlGpuRasterizerContext &backend)
{
    const unsigned dimensions[][3] = {{4, 4, 4}, {7, 5, 3}, {1, 1, 5}};
    for (const auto &size : dimensions) {
        const unsigned width = size[0], height = size[1], depth = size[2];
        CKTextureDesc desc;
        VxPixelFormat2ImageDesc(_32_ARGB8888, desc.Format);
        desc.Format.Width = width; desc.Format.Height = height; desc.Format.BytesPerLine = width * 4;
        desc.Depth = depth; desc.MipMapCount = CKRST_MIPMAP_GENERATE;
        desc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA | CKRST_TEXTURE_VOLUMEMAP | CKRST_TEXTURE_RENDERTARGET;
        CKDWORD texture = 0, source = 0, framebuffer = 0;
        if (backend.CreateTexture(&desc, nullptr, &texture) != CK_OK) return false;
        XBuffer<CKDWORD> base(size_t(width) * height * depth);
        VxImageDescEx upload = desc.Format;
        for (unsigned z = 0; z < depth; ++z) {
            for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x)
                base[(z * height + y) * width + x] = 0x80000000u | ((x * 17 + z * 9) << 16) | ((y * 21) << 8) | (z * 43);
            upload.Image = reinterpret_cast<CKBYTE *>(base.Data() + z * width * height);
            if (backend.UpdateTexture(texture, 0, z, nullptr, &upload) != CK_OK) return false;
        }
        struct Capture { CKSdlGpuReadbackTicket Ticket; XBuffer<CKDWORD> Expected; unsigned Tolerance = 1; };
        XBuffer<Capture> captures;
        // Independent CPU box-filter reference checks every generated texel and
        // every slice, including axes that have already shrunk to one texel.
        auto capture = [&]() {
            auto previous = base;
            unsigned pw = width, ph = height, pd = depth, mip = 0;
            while (pw > 1 || ph > 1 || pd > 1) {
                ++mip;
                const unsigned w = std::max(1u, pw / 2), h = std::max(1u, ph / 2), d = std::max(1u, pd / 2);
                XBuffer<CKDWORD> next(size_t(w) * h * d);
                for (unsigned z = 0; z < d; ++z) for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
                    unsigned sums[4] = {}, count = 0;
                    for (unsigned iz = z * pd / d; iz < (z + 1) * pd / d; ++iz)
                        for (unsigned iy = y * ph / h; iy < (y + 1) * ph / h; ++iy)
                            for (unsigned ix = x * pw / w; ix < (x + 1) * pw / w; ++ix) {
                                CKDWORD pixel = previous[(iz * ph + iy) * pw + ix];
                                for (unsigned c = 0; c < 4; ++c) sums[c] += (pixel >> (c * 8)) & 255;
                                ++count;
                            }
                    for (unsigned c = 0; c < 4; ++c) next[(z * h + y) * w + x] |= ((sums[c] + count / 2) / count) << (c * 8);
                }
                CKTextureDesc readDesc = desc;
                readDesc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
                readDesc.Depth = 1; readDesc.MipMapCount = 1;
                readDesc.Format.Width = w; readDesc.Format.Height = h;
                CKDWORD output = 0;
                if (backend.CreateTexture(&readDesc, nullptr, &output) != CK_OK) return false;
                for (unsigned z = 0; z < d; ++z) {
                    Capture result;
                    CKReadbackDesc read;
                    if (backend.Blit(output, 0, 0, 0, 0, texture, mip, z, nullptr) != CK_OK ||
                        backend.ReadTexture(output, 0, &read, &result.Ticket) != CK_OK) return false;
                    result.Expected.Assign(next.begin() + z * w * h, next.begin() + (z + 1) * w * h);
                    captures.PushBack(std::move(result));
                }
                backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
                previous = std::move(next); pw = w; ph = h; pd = d;
            }
            return true;
        };
        if (!capture()) return false;
        CKTextureDesc sourceDesc = desc;
        sourceDesc.Flags = CKRST_TEXTURE_RGB; sourceDesc.Depth = 1; sourceDesc.MipMapCount = 1;
        XBuffer<CKDWORD> green(width * height, 0xff00ff00);
        upload.Image = reinterpret_cast<CKBYTE *>(green.Data());
        if (backend.CreateTexture(&sourceDesc, &upload, &source) != CK_OK ||
            backend.Blit(texture, 0, depth - 1, 0, 0, source, 0, 0, nullptr) != CK_OK) return false;
        std::copy(green.begin(), green.end(), base.begin() + (depth - 1) * width * height);
        if (!capture()) return false;
        CKDWORD blue = 0xff0000ff;
        upload.Width = upload.Height = 1; upload.BytesPerLine = 4; upload.Image = reinterpret_cast<CKBYTE *>(&blue);
        CKRECT patch = {int(width - 1), int(height - 1), int(width), int(height)};
        if (backend.UpdateTexture(texture, 0, depth - 1, &patch, &upload) != CK_OK) return false;
        base.Back() = blue;
        if (!capture()) return false;
        CKRenderTargetDesc target;
        target.ColorTexture = texture; target.ColorLayer = 1;
        if (backend.CreateRenderTarget(&target, &framebuffer) != CK_OK) return false;
        CKRenderPassDesc pass;
        pass.RenderTarget = framebuffer; pass.Rect = {0, 0, int(width), int(height)};
        pass.ClearFlags = CKRST_CTXCLEAR_COLOR; pass.ClearColor = 0xffff0000;
        if (backend.BeginPass(&pass) != CK_OK) return false;
        std::fill(base.begin() + width * height, base.begin() + 2 * width * height, 0xffff0000);
        if (!capture()) return false;
        // Reopen the same volume attachment after its copy/resolve boundary.
        // A rectangular clear must load the previous slice and preserve its
        // remaining texels, all other slices, and previously queued readbacks.
        pass.Rect = {0, 0, 1, 1}; pass.ClearColor = 0xff0000ff;
        if (backend.BeginPass(&pass) != CK_OK) return false;
        base[width * height] = pass.ClearColor;
        if (!capture()) return false;
        CKDWORD output = 0;
        if (backend.CreateTexture(&sourceDesc, nullptr, &output) != CK_OK) return false;
        for (unsigned z = 0; z < depth; ++z) {
            Capture result;
            CKReadbackDesc read;
            if (backend.Blit(output, 0, 0, 0, 0, texture, 0, z, nullptr) != CK_OK ||
                backend.ReadTexture(output, 0, &read, &result.Ticket) != CK_OK) return false;
            result.Expected.Assign(base.begin() + z * width * height, base.begin() + (z + 1) * width * height);
            result.Tolerance = 0;
            captures.PushBack(std::move(result));
        }
        backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
        if (backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        for (const auto &result : captures)
            if (!CheckReadback(backend, result.Ticket, result.Expected, result.Tolerance, "GPU volume mip")) return false;
        backend.DestroyObject(framebuffer, CKRST_OBJ_RENDERTARGET);
        backend.DestroyObject(texture, CKRST_OBJ_TEXTURE); backend.DestroyObject(source, CKRST_OBJ_TEXTURE);
    }
    std::puts("SDL_gpu volume GPU copy / patch / RTT / continued rectangular clear pass for 4x4x4, 7x5x3 and 1x1x5; old tickets retained");
    return true;
}

static bool CheckGeneratedMips(CKSdlGpuRasterizerContext &backend)
{
    for (unsigned kind = 0; kind < 3; ++kind) {
        CKTextureDesc desc;
        VxPixelFormat2ImageDesc(_32_ARGB8888, desc.Format);
        desc.Format.Width = desc.Format.Height = 4;
        desc.Format.BytesPerLine = 16;
        desc.Depth = kind == 2 ? 4 : 1;
        desc.Flags = CKRST_TEXTURE_RGB | (kind == 1 ? CKRST_TEXTURE_CUBEMAP :
            (kind == 2 ? CKRST_TEXTURE_VOLUMEMAP : 0));
        desc.MipMapCount = CKRST_MIPMAP_GENERATE;
        CKDWORD texture = 0, readTexture = 0;
        if (backend.CreateTexture(&desc, nullptr, &texture) != CK_OK) return false;
        CKDWORD pixels[16];
        VxImageDescEx upload = desc.Format;
        upload.Image = reinterpret_cast<CKBYTE *>(pixels);
        const unsigned layers = kind == 1 ? 6 : (kind == 2 ? 4 : 1);
        for (unsigned layer = 0; layer < layers; ++layer) {
            for (auto &pixel : pixels) pixel = layer & 1 ? 0xff0000ff : 0xffff0000;
            if (backend.UpdateTexture(texture, 0, layer, nullptr, &upload) != CK_OK) return false;
        }
        CKTextureDesc readDesc = desc;
        readDesc.Flags = CKRST_TEXTURE_RGB;
        readDesc.Format.Width = readDesc.Format.Height = 1;
        readDesc.MipMapCount = 1; readDesc.Depth = 1;
        if (backend.CreateTexture(&readDesc, nullptr, &readTexture) != CK_OK) return false;
        auto capture = [&](unsigned layer, CKSdlGpuReadbackTicket &ticket) {
            CKReadbackDesc read;
            return backend.Blit(readTexture, 0, 0, 0, 0, texture, 2, layer, nullptr) == CK_OK &&
                backend.ReadTexture(readTexture, 0, &read, &ticket) == CK_OK;
        };
        CKSdlGpuReadbackTicket before, after, other;
        if (!capture(0, before)) return false;
        for (unsigned i = 0; i < 4; ++i) pixels[i] = 0xff00ff00;
        upload.Width = upload.Height = 2; upload.BytesPerLine = 8;
        CKRECT region = {0, 0, 2, 2};
        if (backend.UpdateTexture(texture, 0, 0, &region, &upload) != CK_OK || !capture(0, after)) return false;
        if (kind == 1 && !capture(5, other)) return false;
        if (backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
        auto check = [&](const CKSdlGpuReadbackTicket &ticket, CKDWORD expected) {
            if (backend.PollReadback(ticket, TRUE) != CKRST_READBACK_READY) return false;
            CKDWORD pixel = 0;
            std::memcpy(&pixel, backend.GetReadbackData(ticket).Begin(), 4);
            if (pixel != expected)
                std::fprintf(stderr, "generated mip kind=%u: %08x expected %08x\n", kind, unsigned(pixel), unsigned(expected));
            return pixel == expected;
        };
        // Cube faces use the DX8 byte-truncating mip reduction.
        const CKDWORD patchedMip = kind == 1 ? 0xffbf3f00 :
                                   kind == 2 ? 0xff701080 : 0xffbf4000;
        if (!check(before, kind == 2 ? 0xff800080 : 0xffff0000) ||
            !check(after, patchedMip) ||
            (other && !check(other, 0xff0000ff))) return false;
        backend.DestroyObject(texture, CKRST_OBJ_TEXTURE);
        backend.DestroyObject(readTexture, CKRST_OBJ_TEXTURE);
    }
    std::puts("SDL_gpu generated 2D/cube/volume mips preserve ordered patches and other faces");
    return true;
}

static bool CheckGpuWrittenMips(CKSdlGpuRasterizerContext &backend)
{
    // Multiples of four keep both bilinear stages integral in UNORM8. This
    // checks invalidation exactly without depending on a driver's fractional
    // interpolation rounding (255 * 3/4 can differ by one stored channel unit).
    CKTextureDesc desc;
    VxPixelFormat2ImageDesc(_32_ARGB8888, desc.Format);
    desc.Format.Width = desc.Format.Height = 4; desc.Format.BytesPerLine = 16;
    desc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_RENDERTARGET;
    desc.MipMapCount = CKRST_MIPMAP_GENERATE;
    CKDWORD target = 0, source = 0, framebuffer = 0, pixels[16];
    if (backend.CreateTexture(&desc, nullptr, &target) != CK_OK) return false;
    VxImageDescEx upload = desc.Format;
    upload.Image = reinterpret_cast<CKBYTE *>(pixels);
    for (auto &pixel : pixels) pixel = 0xffff0000;
    if (backend.UpdateTexture(target, 0, 0, nullptr, &upload) != CK_OK) return false;
    desc.MipMapCount = 1; desc.Flags = CKRST_TEXTURE_RGB;
    for (auto &pixel : pixels) pixel = 0xff00fc00;
    if (backend.CreateTexture(&desc, &upload, &source) != CK_OK ||
        backend.Blit(target, 0, 0, 0, 0, source, 0, 0, nullptr) != CK_OK) return false;
    CKSdlGpuReadbackTicket copied, patched, rendered;
    CKReadbackDesc read;
    if (backend.ReadTexture(target, 2, &read, &copied) != CK_OK) return false;
    for (auto &pixel : pixels) pixel = 0xff0000fc;
    upload.Width = upload.Height = 2; upload.BytesPerLine = 8;
    CKRECT rect = {0, 0, 2, 2};
    if (backend.UpdateTexture(target, 0, 0, &rect, &upload) != CK_OK ||
        backend.ReadTexture(target, 2, &read, &patched) != CK_OK) return false;
    CKRenderTargetDesc targetDesc;
    targetDesc.ColorTexture = target;
    if (backend.CreateRenderTarget(&targetDesc, &framebuffer) != CK_OK) return false;
    CKRenderPassDesc pass;
    pass.RenderTarget = framebuffer; pass.Rect = {0, 0, 4, 4};
    pass.ClearFlags = CKRST_CTXCLEAR_COLOR; pass.ClearColor = 0xffff0000;
    if (backend.BeginPass(&pass) != CK_OK || backend.ReadTexture(target, 2, &read, &rendered) != CK_OK ||
        backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK) return false;
    auto check = [&](const CKSdlGpuReadbackTicket &ticket, CKDWORD expected) {
        if (backend.PollReadback(ticket, TRUE) != CKRST_READBACK_READY) return false;
        CKDWORD pixel = 0;
        std::memcpy(&pixel, backend.GetReadbackData(ticket).Begin(), 4);
        if (pixel != expected) std::fprintf(stderr, "GPU-written mip: %08x expected %08x\n", unsigned(pixel), unsigned(expected));
        return pixel == expected;
    };
    if (!check(copied, 0xff00fc00) || !check(patched, 0xff00bd3f) || !check(rendered, 0xffff0000)) return false;
    backend.DestroyObject(framebuffer, CKRST_OBJ_RENDERTARGET);
    backend.DestroyObject(target, CKRST_OBJ_TEXTURE);
    backend.DestroyObject(source, CKRST_OBJ_TEXTURE);
    std::puts("SDL_gpu copy / patch / RTT regenerate mips without stale CPU data");
    return true;
}

static bool CheckPackedTextureResult(CKERROR error, const char *operation)
{
    if (error == CK_OK) return true;
    fprintf(stderr, "packed texture %s failed: %d (%s)\n", operation, int(error), SDL_GetError());
    return false;
}

static bool CheckPackedTextureUploads(CKSdlGpuRasterizerContext &backend)
{
    const VX_PIXELFORMAT targets[] = {_16_RGB565, _16_ARGB1555};
    const VX_PIXELFORMAT sources[] = {_16_RGB565, _16_ARGB1555, _32_ARGB8888, _32_ABGR8888};
    const CKDWORD colors[] = {0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff};
    const CKWORD rgb565[] = {0xf800, 0x07e0, 0x001f, 0xffff};
    const CKWORD argb1555[] = {0xfc00, 0x83e0, 0x801f, 0xffff};
    const unsigned width = 32, height = 32;
    for (VX_PIXELFORMAT targetFormat : targets) {
        for (VX_PIXELFORMAT sourceFormat : sources) {
            CKTextureDesc desc;
            VxPixelFormat2ImageDesc(targetFormat, desc.Format);
            desc.Format.Width = width; desc.Format.Height = height;
            desc.MipMapCount = 2;
            desc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA;
            CKDWORD texture = 0;
            VxImageDescEx source;
            VxPixelFormat2ImageDesc(sourceFormat, source);
            const unsigned bytes = source.BitsPerPixel / 8;
            XArray<CKBYTE> pixels;
            for (unsigned mip = 0; mip < 2; ++mip) {
                source.Width = width >> mip; source.Height = height >> mip;
                source.BytesPerLine = source.Width * bytes + 8;
                pixels.Resize(source.BytesPerLine * source.Height);
                memset(pixels.Begin(), 0x6d, pixels.Size());
                source.Image = pixels.Begin();
                CKTextureDesc outputDesc;
                VxPixelFormat2ImageDesc(_32_ARGB8888, outputDesc.Format);
                outputDesc.Format.Width = source.Width; outputDesc.Format.Height = source.Height;
                outputDesc.MipMapCount = 1;
                outputDesc.Flags = CKRST_TEXTURE_RGB | CKRST_TEXTURE_ALPHA | CKRST_TEXTURE_RENDERTARGET;
                CKDWORD output = 0, mipCopy = 0;
                if (!CheckPackedTextureResult(backend.CreateTexture(&outputDesc, nullptr, &output), "create output")) return false;
                if (mip != 0) {
                    CKTextureDesc copyDesc = desc;
                    copyDesc.Format.Width = source.Width; copyDesc.Format.Height = source.Height;
                    copyDesc.MipMapCount = 1;
                    if (!CheckPackedTextureResult(backend.CreateTexture(&copyDesc, nullptr, &mipCopy), "create mip copy")) return false;
                }
                for (unsigned phase = 0; phase < 2; ++phase) {
                    for (unsigned y = 0; y < unsigned(source.Height); ++y) {
                        for (unsigned x = 0; x < unsigned(source.Width); ++x) {
                            const unsigned index = (x + 3 * y + phase) % 4;
                            CKDWORD color = colors[index];
                            if (sourceFormat == _16_RGB565) color = rgb565[index];
                            else if (sourceFormat == _16_ARGB1555) color = argb1555[index];
                            else if (sourceFormat == _32_ABGR8888)
                                color = (color & 0xff00ff00) | ((color & 0xff) << 16) | ((color >> 16) & 0xff);
                            memcpy(source.Image + y * source.BytesPerLine + x * bytes, &color, bytes);
                        }
                    }
                    if (mip == 0 && phase == 0) {
                        if (!CheckPackedTextureResult(backend.CreateTexture(&desc, &source, &texture), "create with data")) return false;
                    } else if (!CheckPackedTextureResult(backend.UpdateTexture(texture, mip, 0, nullptr, &source), "update")) return false;
                    CKDWORD readSource = texture;
                    if (mip != 0) {
                        // Format conversion reads mip zero; snapshot the packed mip without conversion first.
                        if (!CheckPackedTextureResult(backend.Blit(mipCopy, 0, 0, 0, 0, texture, mip, 0, nullptr), "copy mip")) return false;
                        readSource = mipCopy;
                    }
                    if (!CheckPackedTextureResult(backend.Blit(output, 0, 0, 0, 0, readSource, 0, 0, nullptr), "blit")) return false;
                    CKReadbackDesc read;
                    CKSdlGpuReadbackTicket ticket;
                    if (!CheckPackedTextureResult(backend.ReadTexture(output, 0, &read, &ticket), "readback") ||
                        !CheckPackedTextureResult(backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr), "submit") ||
                        backend.PollReadback(ticket, TRUE) != CKRST_READBACK_READY) return false;
                    const XArray<CKBYTE> &result = backend.GetReadbackData(ticket);
                    if (result.Size() != source.Width * source.Height * 4) return false;
                    for (unsigned y = 0; y < unsigned(source.Height); ++y) {
                        for (unsigned x = 0; x < unsigned(source.Width); ++x) {
                            CKDWORD color;
                            memcpy(&color, result.Begin() + (y * source.Width + x) * 4, sizeof(color));
                            if (color != colors[(x + 3 * y + phase) % 4]) {
                                fprintf(stderr, "packed texture upload %d -> %d mip %u phase %u at %u,%u: %08x\n",
                                        int(sourceFormat), int(targetFormat), mip, phase, x, y, unsigned(color));
                                return false;
                            }
                        }
                    }
                }
                backend.DestroyObject(output, CKRST_OBJ_TEXTURE);
                if (mipCopy) backend.DestroyObject(mipCopy, CKRST_OBJ_TEXTURE);
            }
            backend.DestroyObject(texture, CKRST_OBJ_TEXTURE);
        }
    }
    puts("SDL_gpu 16-bit texture creation, updates and mips preserve native storage and padded source rows");
    return true;
}

static int Run(SDL_Window *window, const char *focus)
{
    if (!focus && !CheckExactCopyMatchesBlit(window)) return 26;
    CKSdlGpuRasterizerContext backend;
    CKRasterizerInitParameters init;
    init.Window = window; init.Width = 640; init.Height = 480;
    // The owner controls fullscreen; the backend only claims its window.
    const SDL_WindowFlags ownerFlags = SDL_GetWindowFlags(window);
    init.Fullscreen = TRUE;
    if (backend.Init(&init) != CK_OK) return 1;
    if (!CheckSdlGpuNegativePitchUploads(backend)) return 29;
    if (focus && strcmp(focus, "--negative-pitch") == 0) return 0;
    if (!CheckSdlGpuPackedMipChannels(backend)) return 30;
    if (!CheckPackedTextureUploads(backend)) return 28;
    if (focus) return 0;
    if (backend.Submit(static_cast<CKPresentSync>(99), FALSE, nullptr) != CKERR_INVALIDPARAMETER ||
        backend.GetDeviceStatus() != CK_OK) return 25;
    SDL_SyncWindow(window);
    if ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != (ownerFlags & SDL_WINDOW_FULLSCREEN)) {
        std::fprintf(stderr, "backend changed the owner's fullscreen state\n");
        return 12;
    }
    CKTextureDesc texture;
    VxPixelFormat2ImageDesc(_32_ARGB8888, texture.Format);
    texture.Format.Width = texture.Format.Height = 4;
    texture.Flags = CKRST_TEXTURE_VALID | CKRST_TEXTURE_RGB;
    CKDWORD previous = 0, replacement = 0;
    if (backend.CreateTexture(&texture, nullptr, &previous) != CK_OK) return 13;
    if (backend.Submit(CKRST_PRESENT_IMMEDIATE, FALSE, nullptr) != CK_OK) return 14;
    backend.Shutdown();
    init.Fullscreen = FALSE;
    if (backend.Init(&init) != CK_OK || backend.IsNativeObjectAlive(previous, CKRST_OBJ_TEXTURE) ||
        backend.CreateTexture(&texture, nullptr, &replacement) != CK_OK || replacement == previous) return 15;
    if (backend.DestroyObject(replacement, CKRST_OBJ_TEXTURE) != CK_OK) return 16;
    std::puts("SDL_gpu owner window, device reinitialization and stale handle rejection passed");
    if (!CheckGeneratedMips(backend)) return 17;
    if (!CheckGpuWrittenMips(backend)) return 19;
    if (!CheckCompressedMips(backend)) return 20;
    if (!CheckGpuVolumeMips(backend)) return 21;
    if (!CheckGenericProgram(backend)) return 22;
    CKRenderPassDesc swapchainPass;
    swapchainPass.Rect = {0, 0, 640, 480};
    swapchainPass.ClearFlags = CKRST_CTXCLEAR_COLOR;
    swapchainPass.ClearColor = 0xff203040;
    if (backend.BeginPass(&swapchainPass) != CK_OK ||
        backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CKERR_INVALIDOPERATION ||
        backend.Submit(CKRST_PRESENT_UNCHANGED, TRUE, nullptr) != CK_OK) return 25;
    CKSdlGpuPresentStage present;
    CKFFShaderSet shaders;
    if (!CKSdlGpuShaderSet(NativeShaderFormat(backend), shaders)) return 23;
    present.Init(&backend, shaders);
    if (!present.EnsureSceneTarget(640, 480, 0) || !present.EnsureNativeTarget(640, 480) || !present.EnsureResources()) return 2;
    CKDepthTextureDesc sampledDepthDesc;
    sampledDepthDesc.Width = 640; sampledDepthDesc.Height = 480;
    sampledDepthDesc.Format = CKRST_DEPTHFMT_D16;
    CKDWORD sampledDepth = 0, sampledDepthTarget = 0;
    if (backend.CreateDepthTexture(&sampledDepthDesc, &sampledDepth) != CK_OK) return 28;
    CKRenderTargetDesc sampledTargetDesc;
    sampledTargetDesc.ColorTexture = present.SceneTarget().ColorTexture;
    sampledTargetDesc.DepthTexture = sampledDepth;
    if (backend.CreateRenderTarget(&sampledTargetDesc, &sampledDepthTarget) != CK_OK) return 28;
    CKRenderPassDesc depthPass;
    depthPass.Rect = {0, 0, 640, 480}; depthPass.RenderTarget = sampledDepthTarget;
    depthPass.ClearFlags = CKRST_CTXCLEAR_COLOR | CKRST_CTXCLEAR_DEPTH;
    depthPass.ClearZ = 0.25f;
    if (backend.BeginPass(&depthPass) != CK_OK) return 28;
    depthPass.RenderTarget = present.NativeTarget().FrameBuffer;
    depthPass.ClearFlags = CKRST_CTXCLEAR_COLOR;
    if (backend.BeginPass(&depthPass) != CK_OK ||
        present.SubmitCopy(sampledDepth, 640, 480) != CK_OK) return 28;
    CKSdlGpuReadbackTicket depthTicket;
    CKReadbackDesc depthRead;
    if (backend.ReadTexture(present.NativeTarget().ColorTexture, 0,
                            &depthRead, &depthTicket) != CK_OK ||
        backend.Submit(CKRST_PRESENT_UNCHANGED, FALSE, nullptr) != CK_OK ||
        backend.PollReadback(depthTicket, TRUE) != CKRST_READBACK_READY) return 28;
    CKDWORD depthPixel = 0;
    std::memcpy(&depthPixel, backend.GetReadbackData(depthTicket).Begin() +
                             240 * depthRead.RowPitch + 320 * 4, 4);
    const unsigned depthRed = (depthPixel >> 16) & 255;
    if (depthRed < 62 || depthRed > 66) {
        std::fprintf(stderr, "sampled D16 depth pixel: %08x expected red=64\n", unsigned(depthPixel));
        return 28;
    }
    backend.DestroyObject(sampledDepthTarget, CKRST_OBJ_RENDERTARGET);
    backend.DestroyObject(sampledDepth, CKRST_OBJ_TEXTURE);
    std::puts("SDL_gpu D16 render target can be sampled in a later pass");
    CKRenderPassDesc pass;
    pass.Rect = {0, 0, 640, 480}; pass.RenderTarget = present.SceneTarget().FrameBuffer;
    pass.ClearFlags = CKRST_CTXCLEAR_COLOR | CKRST_CTXCLEAR_DEPTH; pass.ClearColor = 0xff20b060;
    if (backend.BeginPass(&pass) != CK_OK) return 3;
    pass.RenderTarget = present.NativeTarget().FrameBuffer; pass.ClearFlags = 0;
    if (backend.BeginPass(&pass) != CK_OK || present.SubmitResolve(FALSE, 0) != CK_OK) return 4;
    CKSdlGpuReadbackTicket ticket;
    CKReadbackDesc read;
    if (backend.ReadTexture(present.NativeTarget().ColorTexture, 0, &read, &ticket) != CK_OK) return 5;
    pass.RenderTarget = 0;
    if (backend.PresentTexture(present.NativeTarget().ColorTexture, 640, 480,
                               CKRST_PRESENT_VSYNC) != CK_OK ||
        backend.Submit(CKRST_PRESENT_VSYNC, TRUE, nullptr) != CK_OK) return 6;
    if (backend.PollReadback(ticket, TRUE) != CKRST_READBACK_READY) return 7;
    CKDWORD center = 0;
    std::memcpy(&center, backend.GetReadbackData(ticket).Begin() +
                             240 * read.RowPitch + 320 * 4,
                4);
    if (center != 0xff20b060) { std::fprintf(stderr, "resolve pixel: %08x expected ff20b060\n", unsigned(center)); return 8; }
    // Wrap even the extended Vulkan ring repeatedly before draining it.
    for (unsigned i = 0; i < 32; ++i) {
        if (backend.PresentTexture(present.NativeTarget().ColorTexture, 640, 480,
                                   CKRST_PRESENT_IMMEDIATE) != CK_OK ||
            backend.Submit(CKRST_PRESENT_IMMEDIATE, TRUE, nullptr) != CK_OK) return 24;
    }
#if defined(CKSDL_GPU_TEST_HOOKS)
    const unsigned immediateFrames = backend.FramesInFlightForTests();
    std::printf("SDL_gpu immediate frame limit: %u\n", immediateFrames);
    const char *expected = SDL_getenv("CKRE_TEST_EXPECT_IMMEDIATE_FRAMES");
    if (expected && SDL_atoi(expected) != int(immediateFrames)) return 26;
#endif
    if (backend.PresentTexture(present.NativeTarget().ColorTexture, 640, 480,
                               CKRST_PRESENT_VSYNC) != CK_OK ||
        backend.Submit(CKRST_PRESENT_VSYNC, TRUE, nullptr) != CK_OK) return 24;
#if defined(CKSDL_GPU_TEST_HOOKS)
    if (backend.FramesInFlightForTests() != 2) return 27;
#endif
    std::printf("SDL_gpu native resolve, presentation and fence readback passed; window=%u size=640x480\n", SDL_GetWindowID(window));
    std::fflush(stdout);
    const Uint64 end = SDL_GetTicks() + (SDL_getenv("CKRE_GPU_TEST_HOLD") ? 120000 : 1500);
    while (SDL_GetTicks() < end) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) if (event.type == SDL_EVENT_QUIT) return 0;
        if (backend.PresentTexture(present.NativeTarget().ColorTexture, 640, 480,
                                   CKRST_PRESENT_VSYNC) != CK_OK ||
            backend.Submit(CKRST_PRESENT_VSYNC, TRUE, nullptr) != CK_OK) return 9;
        SDL_Delay(10);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *focus = argc > 2 ? argv[2] : nullptr;
    if (focus && strcmp(focus, "--negative-pitch") != 0 && strcmp(focus, "--texture-uploads") != 0) return 31;
    if (!SDL_Init(SDL_INIT_VIDEO)) return 10;
    SDL_Window *window = SDL_CreateWindow("SDL_gpu rasterizer pixel tests", 640, 480, SDL_WINDOW_RESIZABLE);
    if (!window) { SDL_Quit(); return 11; }
    SDL_ShowWindow(window); SDL_RaiseWindow(window);
    SDL_SyncWindow(window);
    SDL_PumpEvents();
    if (SDL_getenv("CKRE_GPU_TEST_INTERACTIVE_START")) {
        SDL_SetWindowTitle(window, "SDL_gpu native tests - press Enter to start");
        const Uint64 deadline = SDL_GetTicks() + 120000;
        bool start = false;
        while (!start && SDL_GetTicks() < deadline) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_EVENT_QUIT) { SDL_DestroyWindow(window); SDL_Quit(); return 18; }
                if (event.type == SDL_EVENT_KEY_DOWN && event.key.windowID == SDL_GetWindowID(window) &&
                    event.key.key == SDLK_RETURN && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS)) start = true;
            }
            SDL_Delay(10);
        }
        if (!start) { SDL_DestroyWindow(window); SDL_Quit(); return 18; }
        SDL_SetWindowTitle(window, "SDL_gpu rasterizer pixel tests");
    }
    const SDL_WindowFlags visibleFlags = SDL_GetWindowFlags(window);
    // Pixel readbacks require a visible drawable. Desktop focus belongs to
    // the user; the interactive Enter check above verifies keyboard focus.
    if (visibleFlags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) {
        std::fprintf(stderr, "visible GPU acceptance requires a shown window (flags=0x%llx)\n",
                     static_cast<unsigned long long>(visibleFlags));
        SDL_DestroyWindow(window); SDL_Quit(); return 27;
    }
    std::puts("SDL_gpu visible acceptance window is shown");
    const int result = Run(window, focus);
    SDL_DestroyWindow(window); SDL_Quit();
    return result;
}
