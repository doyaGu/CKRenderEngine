#ifndef CKWEBGPURASTERIZERCONTEXT_H
#define CKWEBGPURASTERIZERCONTEXT_H

#include "CKWebGPURasterizer.h"
#include "CKWebGPUInternal.h"
#include "CKFFNativeFragmentJit.h"
#include "CKRasterizerContextData.h"
#include "CKFixedFunctionPipeline.h"
#include "CKFFBufferData.h"
#include "CKFFBufferUseTracker.h"
#include "CKFFContextState.h"
#include "CKFFResourceStore.h"
#include "CKFFShaderInterface.h"
#include "XList.h"
#include "XString.h"

#include <SDL3/SDL.h>

class CKWebGPURasterizerDriver final : public CKRasterizerDriver {
public:
    explicit CKWebGPURasterizerDriver(CKRasterizer *owner);
    CKRasterizerContext *CreateContext() override;
    void Publish(const CKRasterizerDeviceCaps &caps, unsigned anisotropy);
};

class CKWebGPURasterizerContext final : public CKRasterizerContext, public CKRasterizerStateView {
public:
    explicit CKWebGPURasterizerContext(CKWebGPURasterizerDriver *driver) : CKRasterizerContext(driver) {}

    ~CKWebGPURasterizerContext() override;

    const CKDWORD *RenderStateValues() const override { return m_FFP.RenderStateValues(); }

    const CKDWORD *TextureStageValues(int stage) const override { return m_FFP.TextureStageValues(stage); }

    CKFixedFunctionPipeline *GetFFPipelineForTests() { return &m_FFP; }

    void UseShaderClippingForTests()
    {
        m_SupportsClipDistances = m_SupportsDepthClipControl = false;
        m_Programs.Clear();
    }

    CKWebGPUHostDevice HostForTests() const { return {m_Instance.get(), m_Adapter.get(), m_Device.get()}; }

    size_t PipelineCountForTests() const { return m_Programs.Size(); }

    unsigned UploadWritesForTests() const { return m_UploadWrites; }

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
    CKBOOL
    Clear(CKDWORD Flags, CKDWORD Color, float Z, CKDWORD Stencil, int RectCount, CKRECT *Rects) override;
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
    CKBOOL DrawPrimitive(VXPRIMITIVETYPE Type, CKWORD *Indices, int IndexCount,
                         VxDrawPrimitiveData *Data) override;
    CKBOOL DrawPrimitiveVB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount,
                           CKWORD *Indices, int IndexCount) override;
    CKBOOL DrawPrimitiveVBIB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD IB, CKDWORD MinVertexIndex,
                             CKDWORD VertexCount, CKDWORD StartIndex, int IndexCount) override;

    // --- Resources ---
    CKBOOL CreateTexture(const CKTextureDesc *Desc, CKDWORD *OutHandle) override;
    CKBOOL ImportTexture(const CKTextureDesc *Desc, const CKTextureImportDesc *Import,
                         CKDWORD *OutTexture) override;
    CKBOOL LoadTexture(CKDWORD Texture, const VxImageDescEx &Image, int MipLevel, CKRST_CUBEFACE Face,
                       const CKRECT *Region) override;
    CKBOOL GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const override;
    CKBOOL
    CreateVertexBuffer(const CKVertexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) override;
    CKBOOL GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const override;
    CKBOOL CreateIndexBuffer(const CKIndexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) override;
    CKBOOL GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const override;
    void *LockVertexBuffer(CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount,
                           CKRST_LOCKFLAGS Flags) override;
    CKBOOL UnlockVertexBuffer(CKDWORD VB) override;
    void *LockIndexBuffer(CKDWORD IB, CKDWORD StartIndex, CKDWORD IndexCount,
                          CKRST_LOCKFLAGS Flags) override;
    CKBOOL UnlockIndexBuffer(CKDWORD IB) override;
    CKBOOL DeleteObject(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type) override;
    CKBOOL FlushObjects(CKRST_OBJECTMASK TypeMask) override;
    CKBOOL SetResourceName(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type, CKSTRING Name) override;

    // --- Targets, readback, copies ---
    CKBOOL SetTargetTexture(CKDWORD Texture, int Width, int Height, CKRST_CUBEFACE Face) override;
    CKBOOL SetBackBufferTexture(CKDWORD Texture) override;
    CKBOOL
    CopyToTexture(CKDWORD Texture, const VxRect *Src, const VxRect *Dst, CKRST_CUBEFACE Face) override;
    int CopyToMemoryBuffer(const CKRECT *Rect, VXBUFFER_TYPE Buffer, VxImageDescEx &Image) override;
    int CopyFromMemoryBuffer(const CKRECT *Rect, VXBUFFER_TYPE Buffer, const VxImageDescEx &Image) override;
    CKBOOL RequestReadback(const CKRECT *Rect, VXBUFFER_TYPE Buffer, CKReadbackCallback Callback,
                           void *User) override;

    void SetDiagnosticContext(const CKRenderDiagnosticHandle *context) override
    {
        CKRasterizerContext::SetDiagnosticContext(context);
        m_FFP.SetDiagnosticContext(context);
    }

private:
    using VertexBufferData = CKFFVertexBufferData;
    using IndexBufferData = CKFFIndexBufferData;

    bool Ready() const
    {
        return m_Created && !m_ShuttingDown && !m_DeviceEvents->Lost &&
               SDL_GetCurrentThreadID() == m_OwnerThread;
    }

    bool InitDevice();
    bool CreateWindowSurface();
    void ProcessDeviceEvents();
    bool Present(bool sync);
    void EndPass();
    WGPUCommandEncoder GetCommandEncoder();
    WGPURenderPassEncoder BeginPass(CKWebGPUSurface &surface, const CKWebGPUClear *clear = nullptr);
    void Submit();

    CKQWORD GetCompletedSubmitId() { return m_DeviceEvents->Completed; }

    CKWebGPURef<WGPUBuffer> CreateNativeBuffer(size_t size, WGPUBufferUsage usage);
    CKWebGPURef<WGPUTexture> CreateNativeTexture(int width, int height, int layers, int levels, int samples,
                                                 WGPUTextureFormat format, WGPUTextureUsage usage,
                                                 bool volume = false);
    CKWebGPURef<WGPUTextureView> CreateTextureView(WGPUTexture texture, int level = 0, int slice = 0,
                                                   bool cube = false);
    CKWebGPURef<WGPUShaderModule> CreateShaderModule(const char *source,
                                                     const char *label = "WebGPU postprocessing");
    bool DrawScreenPass(CKWebGPUSurface &surface, WGPUTextureView source, const char *entry,
                        const CKWebGPUScreenParams &params, CKRECT rect, unsigned flags = 0,
                        unsigned stencil = 0);
    bool CreateSurface(CKWebGPUSurface &surface, int width, int height, int samples,
                       const CKWebGPUTexture *texture = nullptr, int layer = 0);

    void DeleteSurface(CKWebGPUSurface &surface) { surface = {}; }

    void Resolve(CKWebGPUSurface &) { EndPass(); }

    bool SupportsSamples(unsigned samples) const { return samples <= 1 || samples == 4; }

    void BindTarget() { m_FrameState.Open = TRUE; }

    std::shared_ptr<CKWebGPUReadback> CaptureReadback(const CKRECT *rect);
    bool ReadPixels(CKWebGPUReadback &item, VxImageDescEx &image);
    void FlushUpload(CKWebGPUUploadStream &stream);
    CKBYTE *ReserveUpload(CKWebGPUUploadStream &stream, WGPUBufferUsage usage, unsigned size,
                          unsigned alignment, unsigned bindingSize, unsigned &offset);
    bool Upload(CKWebGPUUploadStream &stream, WGPUBufferUsage usage, const void *data, unsigned size,
                unsigned &offset);
    CKWebGPURef<WGPUSampler> Sampler(const CKSamplerDesc &desc, bool comparison);
    bool BuildPipeline(CKWebGPUProgram &program, const CKFFDraw &draw, const CKFFNativeFragmentKey &key,
                       WGPUPrimitiveTopology topology);
    bool BindDrawResources(CKWebGPUProgram &program, const CKFFDraw &draw);

    // Frame targets and readback
    void RecordDiagnostic(CKRST_DIAGNOSTIC kind) { ++m_Stats.Diagnostics[kind]; }

    bool ConfigureWindowTargets(int width, int height, CKDWORD backBuffer);
    bool PrepareFrameTarget();
    void UpdateTargetExtents();
    CKWebGPUSurface &CurrentSurface();
    CKRECT LogicalTargetRect() const;
    bool Composite();
    void FinishFrame();
    void DeliverReadbacks();
    void CancelReadbacks();
    bool ReadRegion(const CKRECT *requested, CKRECT &region);

    // Texture and buffer resources
    bool StoreTexture(const CKTextureDesc *desc, const CKWebGPUTextureImportData *external, CKDWORD *out);
    void GenerateMips(CKWebGPUTexture &texture, int face = -1);
    CKDWORD AllocateHandle();
    CKERROR CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle);
    CKERROR UpdateBuffer(const CKBufferUpdateDesc *update);
    CKERROR DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type);

    // Draw submission
    bool ValidatePrimitive(VXPRIMITIVETYPE type, int count);
    bool CheckDeviceForDraw();
    bool EnsureDrawPass();
    void CountDraw(VXPRIMITIVETYPE type, int count);
    CKRST_DIAGNOSTIC DrawRejectDiagnostic() const;
    void RecordDrawApproximations();
    CKBOOL SubmitVertexBuffer(VXPRIMITIVETYPE Type, CKDWORD VBHandle, const VertexBufferData &VB,
                              CKDWORD IBHandle, CKDWORD BaseVertex, CKDWORD VertexCount, CKDWORD StartIndex,
                              CKDWORD IndexCount, const CKWORD *Indices = NULL);
    CKBOOL SubmitPreparedDraw();
    bool Draw(const CKFFDraw &draw);

    // Device and command submission
    std::shared_ptr<CKWebGPUDeviceEvents> m_DeviceEvents = std::make_shared<CKWebGPUDeviceEvents>();
    SDL_Window *m_SdlWindow = nullptr;
    SDL_ThreadID m_OwnerThread = 0;
    void *m_MetalView = nullptr;
    CKWebGPURef<WGPUInstance> m_Instance;
    CKWebGPURef<WGPUSurface> m_Surface;
    CKWebGPURef<WGPUAdapter> m_Adapter;
    CKWebGPURef<WGPUDevice> m_Device;
    CKWebGPURef<WGPUQueue> m_Queue;
    CKWebGPURef<WGPUCommandEncoder> m_CommandEncoder;
    CKWebGPURef<WGPURenderPassEncoder> m_RenderPass;
    CKWebGPUPassState m_PassState;
    CKWebGPURef<WGPUBindGroupLayout> m_ConstantLayout;
    CKWebGPURef<WGPUShaderModule> m_ScreenShader;
    WGPUSurfaceConfiguration m_SurfaceConfig = WGPU_SURFACE_CONFIGURATION_INIT;
    WGPUPresentMode m_FastPresentMode = WGPUPresentMode_Fifo;
    uint32_t m_UniformAlignment = 256;
    bool m_SupportsDepthClipControl = false;
    bool m_SupportsClipDistances = false;
    bool m_SupportsBC = false;

    // Pipeline cache, resource handles and frame targets
    CKWebGPUKey m_PipelineKey;
    CKWebGPUKey m_GroupKey;
    XNHashTable<CKWebGPUProgram, CKWebGPUKey, CKWebGPUKey::Hash> m_Programs;
    XNHashTable<CKWebGPURef<WGPURenderPipeline>, XString> m_ScreenPipelines;
    XClassArray<CKWebGPUSampler> m_Samplers;
    CKWebGPUUploadPage m_UploadPages[3];
    unsigned m_UploadWrites = 0;
    CKQWORD m_Submitted = 0;
    CKRasterizerDeviceCaps m_Caps;
    int m_MaxTargetSize = 0;
    int m_MaxCubeSize = 0;
    int m_MaxVolumeSize = 0;
    int m_MaxAnisotropy = 16;
    CKDWORD m_NextHandle = 0;
    XNHashTable<CKWebGPUTexture, CKDWORD> m_Textures;
    XNHashTable<CKWebGPUBuffer, CKDWORD> m_Buffers;
    // The active surface must keep its address across table growth and removals.
    using TargetLayers = XNHashTable<CKWebGPUSurface, int>;
    XNHashTable<TargetLayers, CKDWORD> m_RenderTargets;
    CKWebGPUSurface m_BackBuffer;
    CKWebGPUSurface m_SceneTarget;
    CKWebGPUSurface *m_ActiveTarget = nullptr;
    CKRasterizerOptions m_FrameOptions;
    XList<std::shared_ptr<CKWebGPUReadback>> m_Readbacks;
    bool m_DeliveringReadbacks = false;

    // Fixed-function state and statistics
    CKFixedFunctionPipeline m_FFP;
    CKFFResourceStore m_PublicResources;
    CKFFBufferUseTracker m_BufferUses;
    CKFFFrameState m_FrameState;
    CKFFRenderTargetState m_TargetState;
    CKDWORD m_BackBufferTexture = 0;
    CKDWORD m_FrameDrawCalls = 0;
    CKDWORD m_FramePrimitives = 0;
    CKDWORD m_FramePasses = 0;
    CKDWORD m_FrameClears = 0;
    CKDWORD m_FrameTextureUploads = 0;
    CKDWORD m_FrameBufferUploads = 0;
};

#endif // CKWEBGPURASTERIZERCONTEXT_H
