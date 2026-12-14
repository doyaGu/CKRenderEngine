#ifndef CKWEBGPUINTERNAL_H
#define CKWEBGPUINTERNAL_H

#include "CKWebGPURasterizer.h"
#include "CKFFShaderInterface.h"
#include "CKJitWGSL.h"

#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <type_traits>
#include <vector>

template <class T>
using CKWebGPURef = std::shared_ptr<std::remove_pointer_t<T>>;

inline WGPUStringView CKWebGPUStringView(const char *text)
{
    return {text, strlen(text)};
}

struct CKWebGPUTexture {
    CKWebGPURef<WGPUTexture> Name;
    CKWebGPURef<WGPUTextureView> View;
    WGPUTextureFormat Format = WGPUTextureFormat_BGRA8Unorm;
    int Width = 0;
    int Height = 0;
    int Depth = 1;
    int Levels = 1;
    bool Cube = false;
    bool Volume = false;
    bool GenerateMips = false;
};

struct CKWebGPUSurface {
    CKWebGPURef<WGPUTexture> Color;
    CKWebGPURef<WGPUTexture> Depth;
    CKWebGPURef<WGPUTexture> MSAA;
    CKWebGPURef<WGPUTextureView> View;
    CKWebGPURef<WGPUTextureView> DepthView;
    CKWebGPURef<WGPUTextureView> Resolve;
    WGPUTextureFormat Format = WGPUTextureFormat_BGRA8Unorm;
    int Width = 0;
    int Height = 0;
    int Samples = 1;
    uint32_t Slice = WGPU_DEPTH_SLICE_UNDEFINED;
    bool Owned = false;
    bool DepthOnly = false;
};

struct CKWebGPUBuffer {
    CKWebGPURef<WGPUBuffer> Handle;
    std::vector<unsigned char> Bytes;
};

struct CKWebGPUReadback {
    CKWebGPURef<WGPUBuffer> Handle;
    CKRECT Rect{};
    bool Cropped = false;
    unsigned Pitch = 0;
    CKReadbackCallback Callback = nullptr;
    void *User = nullptr;
    std::atomic<int> Status{0};
    bool RGBA = false;
};

struct CKWebGPUProgram {
    CKJitWGSLLayout Layout;
    CKFFProgramDesc Desc;
    CKWebGPURef<WGPURenderPipeline> Pipeline;
    CKWebGPURef<WGPUBindGroupLayout> Bindings;
    std::map<std::vector<unsigned>, CKWebGPURef<WGPUBindGroup>> Groups;
};

struct CKWebGPUUploadStream {
    CKWebGPURef<WGPUBuffer> Buffer;
    size_t Capacity = 0;
    size_t Offset = 0;
    CKWebGPURef<WGPUBindGroup> Group;
};

struct CKWebGPUUploadPage {
    CKWebGPUUploadStream Vertices;
    CKWebGPUUploadStream Indices;
    CKWebGPUUploadStream Constants;
};

struct CKWebGPUDeviceEvents {
    std::atomic<bool> Lost{false};
    std::atomic<CKQWORD> Completed{0};
};

struct CKWebGPUScreenParams {
    float Color[4]{};
    float Rect[4]{};
    float Extra[4]{};
};

#endif // CKWEBGPUINTERNAL_H
