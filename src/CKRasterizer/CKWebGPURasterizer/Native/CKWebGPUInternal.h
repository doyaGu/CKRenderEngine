#ifndef CKWEBGPUINTERNAL_H
#define CKWEBGPUINTERNAL_H

#include "CKWebGPURasterizer.h"
#include "CKFFShaderInterface.h"
#include "CKJitWGSL.h"
#include "XArray.h"
#include "XClassArray.h"
#include "XNHashTable.h"

#include <SDL3/SDL_stdinc.h>
#include <atomic>
#include <cstring>
#include <memory>
#include <type_traits>

template <class T>
using CKWebGPURef = std::shared_ptr<typename std::remove_pointer<T>::type>;

inline WGPUStringView CKWebGPUStringView(const char *text)
{
    return {text, strlen(text)};
}

struct CKWebGPUSampler {
    CKSamplerDesc Desc;
    CKWebGPURef<WGPUSampler> Handle;
};

// Pipeline and bind group keys contain embedded zeros. Compare the complete
// byte sequence, including when two different descriptors have the same hash.
class CKWebGPUKey {
public:
    void Reset() { m_Bytes.Resize(0); }

    template <class T>
    void Append(const T &value)
    {
        static_assert(std::is_trivially_copyable<T>::value, "GPU keys require trivially copyable fields");
        const int offset = m_Bytes.Size();
        const int size = offset + int(sizeof(T));
        if (size > m_Bytes.Allocated())
            m_Bytes.Reserve(size * 2);
        m_Bytes.Resize(size);
        memcpy(m_Bytes.Begin() + offset, &value, sizeof(T));
    }

    bool operator==(const CKWebGPUKey &other) const
    {
        return m_Bytes.Size() == other.m_Bytes.Size() &&
               (!m_Bytes.Size() || !memcmp(m_Bytes.Begin(), other.m_Bytes.Begin(), m_Bytes.Size()));
    }

    struct Hash {
        int operator()(const CKWebGPUKey &key) const
        {
            return int(SDL_crc32(0, key.m_Bytes.Begin(), key.m_Bytes.Size()));
        }
    };

private:
    XArray<CKBYTE> m_Bytes;
};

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
    XArray<CKBYTE> Bytes;
    CKQWORD LastRead = 0;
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
    XNHashTable<CKWebGPURef<WGPUBindGroup>, CKWebGPUKey, CKWebGPUKey::Hash> Groups;
};

struct CKWebGPUUploadStream {
    CKWebGPURef<WGPUBuffer> Buffer;
    unsigned Capacity = 0;
    XArray<CKBYTE> Pending{0};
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

struct CKWebGPUPassState {
    CKWebGPURef<WGPURenderPipeline> Pipeline;
    CKWebGPURef<WGPUBindGroup> Textures;
    CKRECT Scissor{};
    float MinDepth = 0.f;
    float MaxDepth = 1.f;
    unsigned Stencil = 0;
};

struct CKWebGPUClear {
    CKDWORD Flags;
    WGPUColor Color;
    float Depth;
    CKDWORD Stencil;
};

struct CKWebGPUScreenParams {
    float Color[4];
    float Rect[4];
    float Extra[4];
};

#endif // CKWEBGPUINTERNAL_H
