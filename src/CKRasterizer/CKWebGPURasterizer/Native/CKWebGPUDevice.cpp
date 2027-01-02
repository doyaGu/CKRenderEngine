#include "CKWebGPURasterizerContext.h"
#include "CKWebGPUScreen.h"
#ifdef CKWEBGPU_NATIVE
#include <webgpu/wgpu.h>
#elif defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

static void ReportError(WGPUStringView message)
{
    if (message.data)
        SDL_LogError(SDL_LOG_CATEGORY_RENDER, "WebGPU: %.*s", int(message.length), message.data);
}

template <class T>
struct DeviceRequest {
    std::atomic<bool> Done{false};
    T Result = nullptr;

    template <class Status>
    static void Callback(Status, T value, WGPUStringView message, void *user, void *)
    {
        auto &request = *static_cast<DeviceRequest *>(user);
        if (!value)
            ReportError(message);
        request.Result = value;
        request.Done = true;
    }
};

bool CKWebGPURasterizerContext::CreateWindowSurface()
{
    auto properties = SDL_GetWindowProperties(m_SdlWindow);
    WGPUSurfaceDescriptor surfaceDesc = WGPU_SURFACE_DESCRIPTOR_INIT;
#ifdef _WIN32
    WGPUSurfaceSourceWindowsHWND win = WGPU_SURFACE_SOURCE_WINDOWS_HWND_INIT;
    win.hinstance = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr);
    win.hwnd = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (!win.hwnd)
        return false;
    surfaceDesc.nextInChain = &win.chain;
#elif defined(__APPLE__)
    if (!m_MetalView)
        m_MetalView = SDL_Metal_CreateView(m_SdlWindow);
    if (!m_MetalView)
        return false;
    WGPUSurfaceSourceMetalLayer layer = WGPU_SURFACE_SOURCE_METAL_LAYER_INIT;
    layer.layer = SDL_Metal_GetLayer(m_MetalView);
    surfaceDesc.nextInChain = &layer.chain;
#elif defined(__EMSCRIPTEN__)
    WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas =
        WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
    canvas.selector = CKWebGPUStringView(
        SDL_GetStringProperty(properties, SDL_PROP_WINDOW_EMSCRIPTEN_CANVAS_ID_STRING, "#canvas"));
    surfaceDesc.nextInChain = &canvas.chain;
#else
    WGPUSurfaceSourceWaylandSurface wayland = WGPU_SURFACE_SOURCE_WAYLAND_SURFACE_INIT;
    WGPUSurfaceSourceXlibWindow x11 = WGPU_SURFACE_SOURCE_XLIB_WINDOW_INIT;
    wayland.display = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
    wayland.surface = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    x11.display = SDL_GetPointerProperty(properties, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
    x11.window = SDL_GetNumberProperty(properties, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    if (!wayland.surface && !x11.window)
        return false;
    surfaceDesc.nextInChain = wayland.surface ? &wayland.chain : &x11.chain;
#endif
    auto handle = wgpuInstanceCreateSurface(m_Instance.get(), &surfaceDesc);
    if (!handle)
        return false;
    m_Surface.reset(handle, wgpuSurfaceRelease);
    return true;
}

void CKWebGPURasterizerContext::ProcessDeviceEvents()
{
#ifdef CKWEBGPU_NATIVE
    if (m_Device)
        wgpuDevicePoll(m_Device.get(), false, nullptr);
#else
    wgpuInstanceProcessEvents(m_Instance.get());
#endif
}

bool CKWebGPURasterizerContext::InitDevice()
{
    auto *host = static_cast<CKWebGPUHostDevice *>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(m_SdlWindow), CKWEBGPU_DEVICE_PROPERTY, nullptr));
    if (host) {
        if (!host->Instance || !host->Adapter || !host->Device)
            return SDL_SetError("Incomplete borrowed WebGPU device");
        wgpuInstanceAddRef(host->Instance);
        wgpuAdapterAddRef(host->Adapter);
        wgpuDeviceAddRef(host->Device);
        m_Instance.reset(host->Instance, wgpuInstanceRelease);
        m_Adapter.reset(host->Adapter, wgpuAdapterRelease);
        m_Device.reset(host->Device, wgpuDeviceRelease);
    } else {
        auto instance = wgpuCreateInstance(nullptr);
        if (!instance)
            return SDL_SetError("Cannot create WebGPU instance");
        m_Instance.reset(instance, wgpuInstanceRelease);
    }
    if (!CreateWindowSurface())
        return SDL_SetError("Cannot create WebGPU surface");
    if (!m_Device) {
        const auto wait = [this](const std::atomic<bool> &done) {
            while (!done) {
                ProcessDeviceEvents();
#ifdef __EMSCRIPTEN__
                emscripten_sleep(1);
#else
                SDL_Delay(1);
#endif
            }
        };
        DeviceRequest<WGPUAdapter> adapterRequest;
        WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
        options.compatibleSurface = m_Surface.get();
        WGPURequestAdapterCallbackInfo adapterCallback = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
        adapterCallback.mode = WGPUCallbackMode_AllowSpontaneous;
        adapterCallback.userdata1 = &adapterRequest;
        adapterCallback.callback = adapterRequest.Callback<WGPURequestAdapterStatus>;
        wgpuInstanceRequestAdapter(m_Instance.get(), &options, adapterCallback);
        wait(adapterRequest.Done);
        if (!adapterRequest.Result)
            return SDL_SetError("No compatible WebGPU adapter");
        m_Adapter.reset(adapterRequest.Result, wgpuAdapterRelease);
        constexpr WGPUFeatureName optional[] = {WGPUFeatureName_DepthClipControl,
                                                WGPUFeatureName_TextureCompressionBC,
                                                WGPUFeatureName_ClipDistances};
        WGPUFeatureName features[SDL_arraysize(optional)];
        size_t count = 0;
        for (auto feature : optional)
            if (wgpuAdapterHasFeature(m_Adapter.get(), feature))
                features[count++] = feature;
        WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
        desc.requiredFeatureCount = count;
        desc.requiredFeatures = features;
        desc.uncapturedErrorCallbackInfo.callback =
            [](WGPUDevice const *, WGPUErrorType, WGPUStringView msg, void *, void *) { ReportError(msg); };
        desc.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
        desc.deviceLostCallbackInfo.userdata1 = new std::shared_ptr<CKWebGPUDeviceEvents>(m_DeviceEvents);
        desc.deviceLostCallbackInfo.callback = [](WGPUDevice const *, WGPUDeviceLostReason reason,
                                                  WGPUStringView msg, void *ptr, void *) {
            auto owner = static_cast<std::shared_ptr<CKWebGPUDeviceEvents> *>(ptr);
            (*owner)->Lost = true;
            delete owner;
            if (reason != WGPUDeviceLostReason_Destroyed)
                ReportError(msg);
        };
        DeviceRequest<WGPUDevice> deviceRequest;
        WGPURequestDeviceCallbackInfo deviceCallback = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
        deviceCallback.mode = WGPUCallbackMode_AllowSpontaneous;
        deviceCallback.userdata1 = &deviceRequest;
        deviceCallback.callback = deviceRequest.Callback<WGPURequestDeviceStatus>;
        wgpuAdapterRequestDevice(m_Adapter.get(), &desc, deviceCallback);
        wait(deviceRequest.Done);
        if (!deviceRequest.Result)
            return SDL_SetError("WebGPU device request failed");
        m_Device.reset(deviceRequest.Result, wgpuDeviceRelease);
    }
    m_Queue.reset(wgpuDeviceGetQueue(m_Device.get()), wgpuQueueRelease);
    if (!m_Queue)
        return false;
    m_SupportsDepthClipControl = wgpuDeviceHasFeature(m_Device.get(), WGPUFeatureName_DepthClipControl);
    m_SupportsClipDistances = wgpuDeviceHasFeature(m_Device.get(), WGPUFeatureName_ClipDistances);
    m_SupportsBC = wgpuDeviceHasFeature(m_Device.get(), WGPUFeatureName_TextureCompressionBC);
    WGPULimits limits = WGPU_LIMITS_INIT;
    if (wgpuDeviceGetLimits(m_Device.get(), &limits) != WGPUStatus_Success)
        return false;
    m_MaxTargetSize = m_MaxCubeSize = m_Caps.MaxTextureSize = limits.maxTextureDimension2D;
    m_MaxVolumeSize = limits.maxTextureDimension3D;
    m_UniformAlignment = limits.minUniformBufferOffsetAlignment;
    WGPUSurfaceCapabilities capabilities = WGPU_SURFACE_CAPABILITIES_INIT;
    if (wgpuSurfaceGetCapabilities(m_Surface.get(), m_Adapter.get(), &capabilities) != WGPUStatus_Success)
        return false;
    if (!capabilities.formatCount) {
        wgpuSurfaceCapabilitiesFreeMembers(capabilities);
        return false;
    }
    m_SurfaceConfig.device = m_Device.get();
    m_SurfaceConfig.format = capabilities.formats[0];
    m_SurfaceConfig.usage = WGPUTextureUsage_RenderAttachment;
    for (size_t i = 0; i < capabilities.formatCount; i++)
        if (capabilities.formats[i] == WGPUTextureFormat_BGRA8Unorm ||
            capabilities.formats[i] == WGPUTextureFormat_RGBA8Unorm) {
            m_SurfaceConfig.format = capabilities.formats[i];
            break;
        }
    if (capabilities.alphaModeCount)
        m_SurfaceConfig.alphaMode = capabilities.alphaModes[0];
    m_FastPresentMode = WGPUPresentMode_Fifo;
    for (size_t i = 0; i < capabilities.presentModeCount; i++)
        if (capabilities.presentModes[i] == WGPUPresentMode_Immediate ||
            capabilities.presentModes[i] == WGPUPresentMode_Mailbox)
            m_FastPresentMode = capabilities.presentModes[i];
    wgpuSurfaceCapabilitiesFreeMembers(capabilities);
    WGPUBindGroupLayoutEntry entry = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
    entry.buffer.type = WGPUBufferBindingType_Uniform;
    entry.buffer.hasDynamicOffset = true;
    WGPUBindGroupLayoutDescriptor layout = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
    layout.entries = &entry;
    layout.entryCount = 1;
    m_ConstantLayout.reset(wgpuDeviceCreateBindGroupLayout(m_Device.get(), &layout),
                           wgpuBindGroupLayoutRelease);
    m_ScreenShader = CreateShaderModule(screenShader);
    return m_ScreenShader && m_ConstantLayout;
}

bool CKWebGPURasterizerContext::Present(bool sync)
{
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(m_SdlWindow, &width, &height);
    if (width <= 0 || height <= 0 || SDL_GetWindowFlags(m_SdlWindow) & SDL_WINDOW_MINIMIZED)
        return true;
    if (!m_Surface && !CreateWindowSurface())
        return false;
    auto mode = sync ? WGPUPresentMode_Fifo : m_FastPresentMode;
    if (m_SurfaceConfig.width != unsigned(width) || m_SurfaceConfig.height != unsigned(height) ||
        m_SurfaceConfig.presentMode != mode) {
        m_SurfaceConfig.width = width;
        m_SurfaceConfig.height = height;
        m_SurfaceConfig.presentMode = mode;
        wgpuSurfaceConfigure(m_Surface.get(), &m_SurfaceConfig);
    }
    WGPUSurfaceTexture frame = WGPU_SURFACE_TEXTURE_INIT;
    wgpuSurfaceGetCurrentTexture(m_Surface.get(), &frame);
    CKWebGPUSurface dst;
    if (frame.texture)
        dst.Color.reset(frame.texture, wgpuTextureRelease);
    switch (frame.status) {
    case WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal:
        break;
    case WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal:
        m_SurfaceConfig.width = 0;
        break;
    case WGPUSurfaceGetCurrentTextureStatus_Timeout:
        return true;
    case WGPUSurfaceGetCurrentTextureStatus_Outdated:
        m_SurfaceConfig.width = 0;
        return true;
    case WGPUSurfaceGetCurrentTextureStatus_Lost:
        m_SurfaceConfig.width = 0;
        m_Surface.reset();
        return CreateWindowSurface();
    default:
#ifdef CKWEBGPU_NATIVE
        if (unsigned(frame.status) == unsigned(WGPUSurfaceGetCurrentTextureStatus_Occluded))
            return true;
#endif
        return SDL_SetError("WebGPU surface acquisition failed (%u)", unsigned(frame.status));
    }
    dst.Width = width;
    dst.Height = height;
    dst.Format = m_SurfaceConfig.format;
    dst.View = CreateTextureView(frame.texture);
    if (!DrawScreenPass(dst, m_BackBuffer.View.get(), "present", {}, CKFFMakeRect(width, height)))
        return false;
    Submit();
#ifndef __EMSCRIPTEN__
    wgpuSurfacePresent(m_Surface.get());
#endif
    return true;
}

WGPUCommandEncoder CKWebGPURasterizerContext::GetCommandEncoder()
{
    if (!m_CommandEncoder)
        m_CommandEncoder.reset(wgpuDeviceCreateCommandEncoder(m_Device.get(), nullptr),
                               wgpuCommandEncoderRelease);
    return m_CommandEncoder.get();
}

void CKWebGPURasterizerContext::EndPass()
{
    if (m_RenderPass) {
        wgpuRenderPassEncoderEnd(m_RenderPass.get());
        m_RenderPass.reset();
        m_PassState = {};
    }
    m_FrameState.PassOpen = FALSE;
}

void CKWebGPURasterizerContext::Submit()
{
    EndPass();
    if (!m_CommandEncoder)
        return;
    // Queue writes precede this submission. Only subsequent submissions may
    // reuse the same offsets, including after a mid-frame readback/update.
    auto &page = m_UploadPages[m_FrameNumber % 3];
    FlushUpload(page.Vertices);
    FlushUpload(page.Indices);
    FlushUpload(page.Constants);
    auto commands = wgpuCommandEncoderFinish(m_CommandEncoder.get(), nullptr);
    m_CommandEncoder.reset();
    wgpuQueueSubmit(m_Queue.get(), 1, &commands);
    wgpuCommandBufferRelease(commands);
    m_BufferUses.MarkSubmitted(++m_Submitted);

    struct Fence {
        std::shared_ptr<CKWebGPUDeviceEvents> Events;
        CKQWORD Submission;
    };

    WGPUQueueWorkDoneCallbackInfo callback = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
    callback.mode = WGPUCallbackMode_AllowSpontaneous;
    callback.userdata1 = new Fence{m_DeviceEvents, m_Submitted};
    callback.callback = [](WGPUQueueWorkDoneStatus status, WGPUStringView, void *ptr, void *) {
        std::unique_ptr<Fence> f(static_cast<Fence *>(ptr));
        if (status != WGPUQueueWorkDoneStatus_Success)
            f->Events->Lost = true;
        auto &counter = f->Events->Completed;
        auto old = counter.load();
        while (old < f->Submission && !counter.compare_exchange_weak(old, f->Submission)) {
        }
    };
    wgpuQueueOnSubmittedWorkDone(m_Queue.get(), callback);
}

CKWebGPURef<WGPUShaderModule> CKWebGPURasterizerContext::CreateShaderModule(const char *source,
                                                                            const char *label)
{
    WGPUShaderSourceWGSL code = WGPU_SHADER_SOURCE_WGSL_INIT;
    code.code = CKWebGPUStringView(source);
    WGPUShaderModuleDescriptor desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
    desc.label = CKWebGPUStringView(label);
    desc.nextInChain = &code.chain;
    return {wgpuDeviceCreateShaderModule(m_Device.get(), &desc), wgpuShaderModuleRelease};
}

CKWebGPURef<WGPUBuffer> CKWebGPURasterizerContext::CreateNativeBuffer(size_t size, WGPUBufferUsage usage)
{
    WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    desc.size = size;
    desc.usage = usage;
    return {wgpuDeviceCreateBuffer(m_Device.get(), &desc), wgpuBufferRelease};
}
