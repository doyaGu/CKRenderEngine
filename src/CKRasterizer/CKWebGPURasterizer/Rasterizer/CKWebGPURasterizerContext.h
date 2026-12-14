#pragma once

#include "CKWebGPURasterizer.h"
#include "CKJitWGSL.h"
#include "CKFFNativeFragmentJit.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <memory>
#include <cstring>

#include "CKFixedFunctionPipeline.h"
#include "CKFFBufferUseTracker.h"
#include "CKFFContextState.h"
#include "CKFFResourceStore.h"
#include "CKRasterizerContextData.h"
#include "CKFFShaderInterface.h"
#include <array>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include <type_traits>

template <class T> using Ref = std::shared_ptr<std::remove_pointer_t<T>>;
inline WGPUStringView StringView(const char *s) { return {s, strlen(s)}; }

class CKWebGPURasterizerDriver final : public CKRasterizerDriver {
  public:
    explicit CKWebGPURasterizerDriver(CKRasterizer *owner);
    CKRasterizerContext *CreateContext() override;
    void Publish(const CKRasterizerDeviceCaps &caps, unsigned anisotropy);
};

class CKWebGPURasterizerContext final : public CKRasterizerContext {
  public:
    explicit CKWebGPURasterizerContext(CKWebGPURasterizerDriver *driver) : CKRasterizerContext(driver) {}
    ~CKWebGPURasterizerContext() override;

    CKFixedFunctionPipeline *GetFFPipelineForTests() { return &m_FFP; }

    void UseShaderClippingForTests() {
        nativeClip = nativeDepth = false;
        programs.clear();
    }
    CKWebGPUHostDevice HostForTests() const { return {instance.get(), adapter.get(), device.get()}; }
    size_t PipelineCountForTests() const { return programs.size(); }

    // --- Lifecycle ---
    CKBOOL Create(WIN_HANDLE Window, int PosX, int PosY, int Width, int Height, int Bpp, CKBOOL Fullscreen,
                  int RefreshRate, int Zbpp, int StencilBpp) override;
    CKBOOL Resize(int PosX, int PosY, int Width, int Height, CKDWORD Flags) override;
    CKBOOL SetOptions(const CKRasterizerOptions *Options) override;
    CKBOOL GetCaps(CKRasterizerCapsDesc *Caps) const override;
    CKERROR GetDeviceStatus() const override;
    CKBOOL BeginShutdown() override;
    CKBOOL IsIdle() const override;

    // --- Frame ---
    CKBOOL Clear(CKDWORD Flags, CKDWORD Color, float Z, CKDWORD Stencil, int RectCount, CKRECT *Rects) override;
    CKBOOL BeginScene() override;
    CKBOOL EndScene() override;
    CKBOOL BeginOverlayPhase() override;
    CKBOOL BackToFront(CKBOOL VSync) override;

    // --- State ---
    CKBOOL SetRenderState(VXRENDERSTATETYPE State, CKDWORD Value) override;
    CKBOOL GetRenderState(VXRENDERSTATETYPE State, CKDWORD *Value) override;
    CKBOOL SetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD Value) override;
    CKBOOL GetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD *Value) override;
    CKBOOL ResetTextureStages(int FirstStage, int StageCount) override;
    CKBOOL SetTexture(CKDWORD Texture, int Stage) override;
    CKBOOL GetTexture(int Stage, CKDWORD *Texture) override;
    CKBOOL SetTransformMatrix(VXMATRIX_TYPE Type, const VxMatrix &Mat) override;
    CKBOOL GetTransformMatrix(VXMATRIX_TYPE Type, VxMatrix &Mat) override;
    CKBOOL SetLight(CKDWORD Index, const CKLightData *Data) override;
    CKBOOL EnableLight(CKDWORD Index, CKBOOL Enable) override;
    CKBOOL SetMaterial(const CKMaterialData *Data) override;
    CKBOOL ApplyMaterial(const CKMaterialRenderState &State) override;
    CKBOOL SetViewport(const CKViewportData *Data) override;
    CKBOOL SetUserClipPlane(CKDWORD Index, const VxPlane &Plane) override;
    CKBOOL GetUserClipPlane(CKDWORD Index, VxPlane &Plane) override;
    void InitDefaultRenderStatesValue() override;

    // --- Draw ---
    CKBOOL DrawPrimitive(VXPRIMITIVETYPE Type, CKWORD *Indices, int IndexCount, VxDrawPrimitiveData *Data) override;
    CKBOOL DrawPrimitiveVB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount, CKWORD *Indices,
                           int IndexCount) override;
    CKBOOL DrawPrimitiveVBIB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD IB, CKDWORD MinVertexIndex, CKDWORD VertexCount,
                             CKDWORD StartIndex, int IndexCount) override;

    // --- Resources ---
    CKBOOL CreateTexture(const CKTextureDesc *Desc, CKDWORD *OutHandle) override;
    CKBOOL ImportTexture(const CKTextureDesc *Desc, const CKTextureImportDesc *Import, CKDWORD *OutTexture) override;
    CKBOOL LoadTexture(CKDWORD Texture, const VxImageDescEx &Image, int MipLevel, CKRST_CUBEFACE Face,
                       const CKRECT *Region) override;
    CKBOOL GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const override;
    CKBOOL CreateVertexBuffer(const CKVertexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) override;
    CKBOOL GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const override;
    CKBOOL CreateIndexBuffer(const CKIndexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) override;
    CKBOOL GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const override;
    void *LockVertexBuffer(CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount, CKRST_LOCKFLAGS Flags) override;
    CKBOOL UnlockVertexBuffer(CKDWORD VB) override;
    void *LockIndexBuffer(CKDWORD IB, CKDWORD StartIndex, CKDWORD IndexCount, CKRST_LOCKFLAGS Flags) override;
    CKBOOL UnlockIndexBuffer(CKDWORD IB) override;
    CKBOOL DeleteObject(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type) override;
    CKBOOL FlushObjects(CKRST_OBJECTMASK TypeMask) override;
    CKBOOL SetResourceName(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type, CKSTRING Name) override;

    // --- Targets, readback, copies ---
    CKBOOL SetTargetTexture(CKDWORD Texture, int Width, int Height, CKRST_CUBEFACE Face) override;
    CKBOOL SetBackBufferTexture(CKDWORD Texture) override;
    CKBOOL CopyToTexture(CKDWORD Texture, const VxRect *Src, const VxRect *Dst, CKRST_CUBEFACE Face) override;
    int CopyToMemoryBuffer(const CKRECT *Rect, VXBUFFER_TYPE Buffer, VxImageDescEx &Image) override;
    int CopyFromMemoryBuffer(const CKRECT *Rect, VXBUFFER_TYPE Buffer, const VxImageDescEx &Image) override;
    CKBOOL RequestReadback(const CKRECT *Rect, VXBUFFER_TYPE Buffer, CKReadbackCallback Callback, void *User) override;

    void SetDiagnosticContext(const CKRenderDiagnosticHandle *context) override {
        CKRasterizerContext::SetDiagnosticContext(context);
        m_FFP.SetDiagnosticContext(context);
    }

  private:
    using VertexBufferData = CKFFVertexBufferData;
    using IndexBufferData = CKFFIndexBufferData;
    struct Texture {
        Ref<WGPUTexture> name;
        Ref<WGPUTextureView> view;
        WGPUTextureFormat format = WGPUTextureFormat_BGRA8Unorm;
        int width = 0, height = 0, depth = 1, levels = 1;
        bool cube = false, volume = false, generate = false;
    };
    struct Surface {
        Ref<WGPUTexture> color, depth, msaa;
        Ref<WGPUTextureView> view, zview, resolve;
        WGPUTextureFormat format = WGPUTextureFormat_BGRA8Unorm;
        int width = 0, height = 0, samples = 1;
        uint32_t slice = WGPU_DEPTH_SLICE_UNDEFINED;
        bool owned = false, depthOnly = false;
    };
    struct Buffer {
        Ref<WGPUBuffer> gpu;
        std::vector<unsigned char> bytes;
    };
    struct Pending {
        Ref<WGPUBuffer> gpu;
        CKRECT rect{};
        bool cropped = false;
        unsigned pitch = 0;
        CKReadbackCallback callback = nullptr;
        void *user = nullptr;
        std::atomic<int> status{0};
        bool rgba = false;
    };
    struct Program {
        CKJitWGSLLayout layout;
        CKFFProgramDesc desc;
        Ref<WGPURenderPipeline> pipeline;
        Ref<WGPUBindGroupLayout> bindings;
        std::map<std::vector<unsigned>, Ref<WGPUBindGroup>> groups;
    };
    struct Stream {
        Ref<WGPUBuffer> buffer;
        size_t capacity = 0, offset = 0;
        Ref<WGPUBindGroup> group;
    };
    struct Page {
        Stream vertices, indices, constants;
    };
    struct Events {
        std::atomic<bool> lost{false};
        std::atomic<CKQWORD> completed{0};
    };
    std::shared_ptr<Events> events = std::make_shared<Events>();
    SDL_Window *window = nullptr;
    SDL_ThreadID thread = 0;
    void *metalView = nullptr;
    Ref<WGPUInstance> instance;
    Ref<WGPUSurface> surface;
    Ref<WGPUAdapter> adapter;
    Ref<WGPUDevice> device;
    Ref<WGPUQueue> queue;
    Ref<WGPUCommandEncoder> encoder;
    Ref<WGPURenderPassEncoder> pass;
    Ref<WGPUBindGroupLayout> constantLayout;
    Ref<WGPUShaderModule> screen;
    WGPUSurfaceConfiguration config = WGPU_SURFACE_CONFIGURATION_INIT;
    WGPUPresentMode fastMode = WGPUPresentMode_Fifo;
    uint32_t alignment = 256;
    bool nativeDepth = false, nativeClip = false, bc = false;
    bool Ready() const { return m_Created && !m_ShuttingDown && !events->lost && SDL_GetCurrentThreadID() == thread; }
    bool InitDevice();
    bool MakeSurface();
    void Pump();
    bool Present(bool);
    void EndPass();
    WGPUCommandEncoder Encoder();
    WGPURenderPassEncoder BeginPass(Surface &s);
    void Submit();
    Ref<WGPUBuffer> NewBuffer(size_t, WGPUBufferUsage);
    Ref<WGPUTexture> NewTexture(int, int, int, int, int, WGPUTextureFormat, WGPUTextureUsage, bool = false);
    Ref<WGPUTextureView> View(WGPUTexture, int = 0, int = 0, bool = false);
    Ref<WGPUShaderModule> Shader(const char *, const char *label = "WebGPU postprocessing");
    struct Params {
        float color[4]{}, rect[4]{}, extra[4]{};
    };
    bool Screen(Surface &, WGPUTextureView, const char *, const Params &, CKRECT, unsigned = 0, unsigned = 0);
    bool CreateSurface(Surface &, int, int, int, const Texture * = nullptr, int = 0, bool = false);
    void DeleteSurface(Surface &s) { s = {}; }
    void Resolve(Surface &) { EndPass(); }
    bool SupportsSamples(unsigned n) const { return n <= 1 || n == 4; }
    void BindTarget() { m_FrameState.Open = TRUE; }
    std::shared_ptr<Pending> Snapshot(const CKRECT *);
    bool ReadPixels(Pending &, VxImageDescEx &);
    unsigned Upload(Stream &, WGPUBufferUsage, const void *, unsigned, unsigned);
    Ref<WGPUSampler> Sampler(const CKSamplerDesc &, bool);
    bool Build(Program &, const CKFFDraw &, const CKFFNativeFragmentKey &, WGPUPrimitiveTopology);
    bool Bind(Program &, const CKFFDraw &);
    std::map<std::string, Program> programs;
    std::map<std::string, Ref<WGPURenderPipeline>> effects;
    std::vector<std::pair<CKSamplerDesc, Ref<WGPUSampler>>> samplers;
    Page pages[3];
    CKQWORD submitted = 0;
    CKQWORD GetCompletedSubmitId() { return events->completed; }
    CKRasterizerDeviceCaps caps;
    int maxTarget = 0, maxCube = 0, maxVolume = 0, anisotropy = 16;
    CKDWORD nextHandle = 0;
    std::map<CKDWORD, Texture> textures;
    std::map<CKDWORD, Buffer> buffers;
    std::map<std::pair<CKDWORD, int>, Surface> targets;
    Surface native, scene;
    Surface *target = nullptr;
    CKRasterizerOptions frameOptions;
    std::deque<std::shared_ptr<Pending>> readbacks;
    bool deliveringReadbacks = false;
    void Diag(CKRST_DIAGNOSTIC kind) { ++m_Stats.Diagnostics[kind]; }
    bool ConfigureWindowTargets(int width, int height, CKDWORD backBuffer);
    bool PrepareFrameTarget();
    void UpdateTargetExtents();
    Surface &Current();
    CKRECT LogicalTargetRect() const;
    bool Composite();
    void FinishFrame();
    void DeliverReadbacks();
    void CancelReadbacks();
    bool ReadRegion(const CKRECT *requested, CKRECT &region);
    bool StoreTexture(const CKTextureDesc *desc, const CKWebGPUTextureImportData *external, CKDWORD *out);
    void GenerateMips(Texture &texture);
    CKDWORD Allocate();
    CKERROR CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle);
    CKERROR UpdateBuffer(const CKBufferUpdateDesc *update);
    CKERROR DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type);
    bool ValidatePrimitive(VXPRIMITIVETYPE type, int count);
    bool CheckDeviceForDraw();
    bool EnsureDrawPass();
    void CountDraw(VXPRIMITIVETYPE type, int count);
    CKRST_DIAGNOSTIC DrawRejectDiagnostic() const;
    void RecordDrawApproximations();
    CKBOOL SubmitVertexBuffer(VXPRIMITIVETYPE Type, CKDWORD VBHandle, const VertexBufferData &VB, CKDWORD IBHandle,
                              CKDWORD BaseVertex, CKDWORD VertexCount, CKDWORD StartIndex, CKDWORD IndexCount,
                              const CKWORD *Indices = NULL);
    CKBOOL SubmitPreparedDraw();
    bool Draw(const CKFFDraw &draw);
    CKFixedFunctionPipeline m_FFP;
    CKFFResourceStore m_PublicResources;
    CKFFBufferUseTracker m_BufferUses;
    CKFFFrameState m_FrameState;
    CKFFRenderTargetState m_TargetState;
    CKDWORD m_BackBufferTexture = 0;
    CKDWORD m_FrameDrawCalls = 0, m_FramePrimitives = 0, m_FramePasses = 0;
    CKDWORD m_FrameClears = 0, m_FrameTextureUploads = 0, m_FrameBufferUploads = 0;
};
