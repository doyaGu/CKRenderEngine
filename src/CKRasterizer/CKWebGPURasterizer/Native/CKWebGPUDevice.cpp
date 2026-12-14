#include "CKWebGPURasterizerContext.h"
#include "CKWebGPUScreen.h"
#ifdef CKWEBGPU_NATIVE
#include <webgpu/wgpu.h>
#elif defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

namespace {
void Report(WGPUStringView message) {
    if (message.data)
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "WebGPU: %.*s", int(message.length), message.data);
}
template <class T> struct Request {
    std::atomic<bool> done{false};
    T result = nullptr;
    template <class Status> static void Callback(Status, T value, WGPUStringView message, void *u, void *) {
        auto &r = *static_cast<Request *>(u);
        if (!value)
            Report(message);
        r.result = value;
        r.done = true;
    }
};
} // namespace

bool CKWebGPURasterizerContext::MakeSurface() {
    auto props = SDL_GetWindowProperties(window);
    WGPUSurfaceDescriptor d = WGPU_SURFACE_DESCRIPTOR_INIT;
#ifdef _WIN32
    WGPUSurfaceSourceWindowsHWND win = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
    win.hinstance = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr);
    win.hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!win.hwnd)
        return false;
    d.nextInChain = &win.chain;
#elif defined(__APPLE__)
    if (!metalView)
        metalView = SDL_Metal_CreateView(window);
    if (!metalView)
        return false;
    WGPUSurfaceSourceMetalLayer layer = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
    layer.layer = SDL_Metal_GetLayer(metalView);
    d.nextInChain = &layer.chain;
#elif defined(__EMSCRIPTEN__)
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas.selector = StringView(SDL_GetStringProperty(props, SDL_PROP_WINDOW_EMSCRIPTEN_CANVAS_ID_STRING, "#canvas"));
    d.nextInChain = &canvas.chain;
#else
    WGPUSurfaceSourceWaylandSurface wl = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    WGPUSurfaceSourceXlibWindow x = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    wl.display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    wl.surface = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    x.display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
    x.window = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    if (!wl.surface && !x.window)
        return false;
    d.nextInChain = wl.surface ? &wl.chain : &x.chain;
#endif
    auto handle = wgpuInstanceCreateSurface(instance.get(), &d);
    if (!handle)
        return false;
    surface.reset(handle, wgpuSurfaceRelease);
    return true;
}

void CKWebGPURasterizerContext::Pump() {
#ifdef CKWEBGPU_NATIVE
    if (device)
        wgpuDevicePoll(device.get(), false, nullptr);
#else
    wgpuInstanceProcessEvents(instance.get());
#endif
}

bool CKWebGPURasterizerContext::InitDevice() {
    auto *host = static_cast<CKWebGPUHostDevice *>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(window), CKWEBGPU_DEVICE_PROPERTY, nullptr));
    if (host) {
        if (!host->Instance || !host->Adapter || !host->Device)
            return SDL_SetError("Incomplete borrowed WebGPU device");
        wgpuInstanceAddRef(host->Instance);
        wgpuAdapterAddRef(host->Adapter);
        wgpuDeviceAddRef(host->Device);
        instance.reset(host->Instance, wgpuInstanceRelease);
        adapter.reset(host->Adapter, wgpuAdapterRelease);
        device.reset(host->Device, wgpuDeviceRelease);
    } else {
        auto i = wgpuCreateInstance(nullptr);
        if (!i)
            return SDL_SetError("Cannot create WebGPU instance");
        instance.reset(i, wgpuInstanceRelease);
    }
    if (!MakeSurface())
        return SDL_SetError("Cannot create WebGPU surface");
    if (!device) {
        auto wait = [&](auto &request) {
            while (!request.done) {
                Pump();
#ifdef __EMSCRIPTEN__
                emscripten_sleep(1);
#else
                SDL_Delay(1);
#endif
            }
        };
        Request<WGPUAdapter> a;
        WGPURequestAdapterOptions opts = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
        opts.compatibleSurface = surface.get();
        WGPURequestAdapterCallbackInfo ai = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
        ai.mode = WGPUCallbackMode_AllowSpontaneous;
        ai.userdata1 = &a;
        ai.callback = a.Callback<WGPURequestAdapterStatus>;
        wgpuInstanceRequestAdapter(instance.get(), &opts, ai);
        wait(a);
        if (!a.result)
            return SDL_SetError("No compatible WebGPU adapter");
        adapter.reset(a.result, wgpuAdapterRelease);
        std::vector<WGPUFeatureName> features;
        for (auto f :
             {WGPUFeatureName_DepthClipControl, WGPUFeatureName_TextureCompressionBC, WGPUFeatureName_ClipDistances})
            if (wgpuAdapterHasFeature(adapter.get(), f))
                features.push_back(f);
        WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
        desc.requiredFeatureCount = features.size();
        desc.requiredFeatures = features.data();
        desc.uncapturedErrorCallbackInfo.callback = [](WGPUDevice const *, WGPUErrorType, WGPUStringView msg, void *,
                                                       void *) { Report(msg); };
        desc.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
        desc.deviceLostCallbackInfo.userdata1 = new std::shared_ptr<Events>(events);
        desc.deviceLostCallbackInfo.callback = [](WGPUDevice const *, WGPUDeviceLostReason reason, WGPUStringView msg,
                                                  void *ptr, void *) {
            auto owner = static_cast<std::shared_ptr<Events> *>(ptr);
            (*owner)->lost = true;
            delete owner;
            if (reason != WGPUDeviceLostReason_Destroyed)
                Report(msg);
        };
        Request<WGPUDevice> dev;
        WGPURequestDeviceCallbackInfo di = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
        di.mode = WGPUCallbackMode_AllowSpontaneous;
        di.userdata1 = &dev;
        di.callback = dev.Callback<WGPURequestDeviceStatus>;
        wgpuAdapterRequestDevice(adapter.get(), &desc, di);
        wait(dev);
        if (!dev.result)
            return SDL_SetError("WebGPU device request failed");
        device.reset(dev.result, wgpuDeviceRelease);
    }
    queue.reset(wgpuDeviceGetQueue(device.get()), wgpuQueueRelease);
    if (!queue)
        return false;
    nativeDepth = wgpuDeviceHasFeature(device.get(), WGPUFeatureName_DepthClipControl);
    nativeClip = wgpuDeviceHasFeature(device.get(), WGPUFeatureName_ClipDistances);
    bc = wgpuDeviceHasFeature(device.get(), WGPUFeatureName_TextureCompressionBC);
    WGPULimits limits = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(device.get(), &limits) != WGPUStatus_Success)
        return false;
    maxTarget = maxCube = caps.MaxTextureSize = limits.maxTextureDimension2D;
    maxVolume = limits.maxTextureDimension3D;
    alignment = limits.minUniformBufferOffsetAlignment;
    WGPUSurfaceCapabilities sc = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(surface.get(), adapter.get(), &sc) != WGPUStatus_Success)
        return false;
    if (!sc.formatCount) {
        wgpuSurfaceCapabilitiesFreeMembers(sc);
        return false;
    }
    config.device = device.get();
    config.format = sc.formats[0];
    config.usage = WGPUTextureUsage_RenderAttachment;
    for (size_t i = 0; i < sc.formatCount; i++)
        if (sc.formats[i] == WGPUTextureFormat_BGRA8Unorm || sc.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            config.format = sc.formats[i];
            break;
        }
    if (sc.alphaModeCount)
        config.alphaMode = sc.alphaModes[0];
    fastMode = WGPUPresentMode_Fifo;
    for (size_t i = 0; i < sc.presentModeCount; i++)
        if (sc.presentModes[i] == WGPUPresentMode_Immediate || sc.presentModes[i] == WGPUPresentMode_Mailbox)
            fastMode = sc.presentModes[i];
    wgpuSurfaceCapabilitiesFreeMembers(sc);
    WGPUBindGroupLayoutEntry entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
    entry.buffer.type = WGPUBufferBindingType_Uniform;
    entry.buffer.hasDynamicOffset = true;
    WGPUBindGroupLayoutDescriptor layout = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    layout.entries = &entry;
    layout.entryCount = 1;
    constantLayout.reset(wgpuDeviceCreateBindGroupLayout(device.get(), &layout), wgpuBindGroupLayoutRelease);
    screen = Shader(screenShader);
    return screen && constantLayout;
}

bool CKWebGPURasterizerContext::Present(bool sync) {
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window, &width, &height);
    if (width <= 0 || height <= 0 || SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)
        return true;
    if (!surface && !MakeSurface())
        return false;
    auto mode = sync ? WGPUPresentMode_Fifo : fastMode;
    if (config.width != unsigned(width) || config.height != unsigned(height) || config.presentMode != mode) {
        config.width = width;
        config.height = height;
        config.presentMode = mode;
        wgpuSurfaceConfigure(surface.get(), &config);
    }
    WGPUSurfaceTexture frame = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(surface.get(), &frame);
    Surface dst;
    if (frame.texture)
        dst.color.reset(frame.texture, wgpuTextureRelease);
    switch (frame.status) {
    case WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal:
        break;
    case WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal:
        config.width = 0;
        break;
    case WGPUSurfaceGetCurrentTextureStatus_Timeout:
        return true;
    case WGPUSurfaceGetCurrentTextureStatus_Outdated:
        config.width = 0;
        return true;
    case WGPUSurfaceGetCurrentTextureStatus_Lost:
        config.width = 0;
        surface.reset();
        return MakeSurface();
    default:
#ifdef CKWEBGPU_NATIVE
        if (unsigned(frame.status) == unsigned(WGPUSurfaceGetCurrentTextureStatus_Occluded))
            return true;
#endif
        return SDL_SetError("WebGPU surface acquisition failed (%u)", unsigned(frame.status));
    }
    dst.width = width;
    dst.height = height;
    dst.format = config.format;
    dst.view = View(frame.texture);
    if (!Screen(dst, native.view.get(), "present", {}, CKFFMakeRect(width, height)))
        return false;
    Submit();
#ifndef __EMSCRIPTEN__
    wgpuSurfacePresent(surface.get());
#endif
    return true;
}

WGPUCommandEncoder CKWebGPURasterizerContext::Encoder() {
    if (!encoder)
        encoder.reset(wgpuDeviceCreateCommandEncoder(device.get(), nullptr), wgpuCommandEncoderRelease);
    return encoder.get();
}
void CKWebGPURasterizerContext::EndPass() {
    if (pass) {
        wgpuRenderPassEncoderEnd(pass.get());
        pass.reset();
    }
    m_FrameState.PassOpen = FALSE;
}
void CKWebGPURasterizerContext::Submit() {
    EndPass();
    if (!encoder)
        return;
    auto cmd = wgpuCommandEncoderFinish(encoder.get(), nullptr);
    encoder.reset();
    wgpuQueueSubmit(queue.get(), 1, &cmd);
    wgpuCommandBufferRelease(cmd);
    m_BufferUses.MarkSubmitted(++submitted);
    using Fence = std::pair<std::shared_ptr<Events>, CKQWORD>;
    WGPUQueueWorkDoneCallbackInfo cb = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    cb.mode = WGPUCallbackMode_AllowSpontaneous;
    cb.userdata1 = new Fence(events, submitted);
    cb.callback = [](WGPUQueueWorkDoneStatus status, WGPUStringView, void *ptr, void *) {
        std::unique_ptr<Fence> f(static_cast<Fence *>(ptr));
        if (status != WGPUQueueWorkDoneStatus_Success)
            f->first->lost = true;
        auto &counter = f->first->completed;
        auto old = counter.load();
        while (old < f->second && !counter.compare_exchange_weak(old, f->second)) {
        }
    };
    wgpuQueueOnSubmittedWorkDone(queue.get(), cb);
}
Ref<WGPUShaderModule> CKWebGPURasterizerContext::Shader(const char *src, const char *label) {
    WGPUShaderSourceWGSL code = WGPU_SHADER_SOURCE_WGSL_INIT;
    code.code = StringView(src);
    WGPUShaderModuleDescriptor d = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    d.label = StringView(label);
    d.nextInChain = &code.chain;
    return {wgpuDeviceCreateShaderModule(device.get(), &d), wgpuShaderModuleRelease};
}
Ref<WGPUBuffer> CKWebGPURasterizerContext::NewBuffer(size_t size, WGPUBufferUsage usage) {
    WGPUBufferDescriptor d = WGPU_BUFFER_DESCRIPTOR_INIT;
    d.size = size;
    d.usage = usage;
    return {wgpuDeviceCreateBuffer(device.get(), &d), wgpuBufferRelease};
}
