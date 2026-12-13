#ifndef CKSDLGPURASTERIZERCONTEXT_H
#define CKSDLGPURASTERIZERCONTEXT_H

// Concrete SDL_GPU CKRasterizerContext. Fixed-function CPU state and native
// SDL_GPU resource/submission state have one owner.

#include "CKBuiltinShaders.h"
#include "CKRasterizer.h"
#include "CKRasterizerContextData.h"
#include "CKFixedFunctionPipeline.h"
#include "CKFFBufferUseTracker.h"
#include "CKFFBufferData.h"
#include "CKFFContextState.h"
#include "CKFFResourceStore.h"
#include "CKFFShaderCache.h"
#include "CKSdlGpuFFJitManifest.h"
#include "CKSdlGpuConfiguration.h"
#include "CKSdlGpuPresentStage.h"
#include "CKSdlGpuRasterizer.h"
#include "CKSdlGpuShaders.h"
#include "XSHashTable.h"

#include <memory>
#include <deque>

#include "CKSdlGpuInternal.h"
#include "CKSdlGpuFFJitStats.h"
#include "CKSdlGpuFFJitSnapshot.h"
#include "CKSdlGpuFFJitUsage.h"
#include "CKSdlGpuWorker.h"

class CKSdlGpuRasterizerContext;
struct CKSdlGpuReadback;
struct CKSdlGpuSubmissionStats;
typedef std::shared_ptr<CKSdlGpuReadback> CKSdlGpuReadbackTicket;

typedef void (*CKSdlGpuContextReadyFunction)(
    void *User, CKSdlGpuRasterizerContext &Context);

// ===========================================================================
// CKSdlGpuRasterizerContext
// ===========================================================================

class CKSdlGpuRasterizerContext final : public CKRasterizerContext {
public:
    using CKRasterizerContext::BackToFront;

    CKSdlGpuRasterizerContext();
    CKSdlGpuRasterizerContext(CKRasterizerDriver *Driver,
                              CKSdlGpuContextReadyFunction Ready = NULL,
                              void *ReadyUser = NULL);
    ~CKSdlGpuRasterizerContext() override;

    // Native SDL_GPU operations remain methods of the concrete Context.
    CKERROR Init(const CKRasterizerInitParameters *Desc);
    void Shutdown();
    CKERROR Resize(int PosX, int PosY, int Width, int Height);
    const CKRasterizerDeviceCaps &GetCaps() const;
    CKBOOL IsNativeIdle() const;
    void SetDebugFlags(CKDWORD Flags);
    CKERROR ConfigureTexture(CKSdlGpuTexture &Texture,
                             const CKTextureDesc &Desc,
                             CKBOOL Imported) const;
    CKERROR CreateTexture(const CKTextureDesc *Desc,
                          const VxImageDescEx *Data, CKDWORD *Out);
    CKERROR UpdateTexture(CKDWORD Texture, CKDWORD Mip, CKDWORD Face,
                          const CKRECT *Region, const VxImageDescEx *Data);
    CKERROR CreateDepthTexture(const CKDepthTextureDesc *Desc, CKDWORD *Out);
    CKERROR CreateRenderTarget(const CKRenderTargetDesc *Desc,
                               CKDWORD *Out);
    CKERROR CreateBuffer(const CKBufferDesc *Desc, CKDWORD *Out);
    CKERROR UpdateBuffer(const CKBufferUpdateDesc *Desc);
    CKERROR CreateVertexLayout(const CKVertexLayoutDesc *Desc, CKDWORD *Out);
    CKBOOL SupportsTexture2D(VX_PIXELFORMAT Format) const;
    CKERROR CreateShader(const CKShaderDesc *Desc, CKDWORD *Out);
    CKERROR CreateProgram(const CKFFProgramDesc *Desc, CKDWORD *Out);
    CKBOOL IsNativeObjectAlive(CKDWORD Object, CKDWORD Type) const;
    CKERROR DestroyObject(CKDWORD Object, CKDWORD Type);
    CKERROR SetObjectName(CKDWORD Object, CKDWORD Type, const char *Name);
    CKERROR BeginPass(const CKRenderPassDesc *Desc);
    CKBOOL AllocTransientVertices(CKDWORD Count, CKDWORD Layout,
                                  CKTransientVertexData *Out);
    CKBOOL AllocTransientIndices(CKDWORD Count, CKBOOL Index32,
                                 CKTransientIndexData *Out);
    CKERROR Draw(const CKDrawCommand *Draw);
    CKERROR Blit(CKDWORD DstTexture, CKDWORD DstMip, CKDWORD DstLayer,
                 CKDWORD DstX, CKDWORD DstY, CKDWORD SrcTexture,
                 CKDWORD SrcMip, CKDWORD SrcLayer, const CKRECT *SrcRect);
    CKERROR PresentTexture(CKDWORD Texture, CKDWORD Width, CKDWORD Height,
                           CKPresentSync Sync);
    CKERROR Submit(CKPresentSync Sync, CKBOOL PresentWindow, CKDWORD *SubmissionNumber);
    CKQWORD GetLastSubmitId() const;
    CKQWORD GetCompletedSubmitId();
    CKERROR ReadTexture(CKDWORD Texture, CKDWORD Mip,
                        CKReadbackDesc *Readback,
                        CKSdlGpuReadbackTicket *Ticket);
    CKReadbackState PollReadback(
        const CKSdlGpuReadbackTicket &Ticket, CKBOOL Wait);
    const XArray<CKBYTE> &GetReadbackData(
        const CKSdlGpuReadbackTicket &Ticket) const;
    uint64_t GetDrawApproximationMask() const;
    const CKSdlGpuSubmissionStats &GetSubmissionStats() const;
    CKSdlGpuFFJitStats GetFFJitStats() const { return m_FFJitStats; }
    bool CopyFFJitSnapshot(CKSdlGpuFFJitSnapshotV1 &snapshot) const {
        if (!Ready()) return false;
#define CKSDL_GPU_COPY_SNAPSHOT(Name) snapshot.Name = m_FFJitStats.Name;
        CKSDL_GPU_FF_JIT_SNAPSHOT_V1_FIELDS(CKSDL_GPU_COPY_SNAPSHOT)
#undef CKSDL_GPU_COPY_SNAPSHOT
        return true;
    }

    // --- Lifecycle ---
    CKBOOL Create(WIN_HANDLE Window, int PosX, int PosY, int Width, int Height,
                  int Bpp, CKBOOL Fullscreen, int RefreshRate, int Zbpp, int StencilBpp) override;
    CKBOOL Resize(int PosX, int PosY, int Width, int Height, CKDWORD Flags) override;
    CKBOOL SetOptions(const CKRasterizerOptions *Options) override;
    CKBOOL GetCaps(CKRasterizerCapsDesc *Caps) const override;
    CKERROR GetDeviceStatus() const override;
    CKBOOL BeginShutdown() override;
    CKBOOL IsIdle() const override;

    // --- Frame ---
    CKBOOL Clear(CKDWORD Flags, CKDWORD Color, float Z, CKDWORD Stencil,
                 int RectCount, CKRECT *Rects) override;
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
    CKBOOL DrawPrimitiveVB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD StartVertex,
                           CKDWORD VertexCount, CKWORD *Indices, int IndexCount) override;
    CKBOOL DrawPrimitiveVBIB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD IB,
                             CKDWORD MinVertexIndex, CKDWORD VertexCount,
                             CKDWORD StartIndex, int IndexCount) override;

    // --- Resources ---
    CKBOOL CreateTexture(const CKTextureDesc *Desc, CKDWORD *OutHandle) override;
    CKBOOL ImportTexture(const CKTextureDesc *Desc,
                         const CKTextureImportDesc *Import,
                         CKDWORD *OutTexture) override;
    CKBOOL LoadTexture(CKDWORD Texture, const VxImageDescEx &Image, int MipLevel,
                       CKRST_CUBEFACE Face, const CKRECT *Region) override;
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
    CKBOOL RequestReadback(const CKRECT *Rect, VXBUFFER_TYPE Buffer,
                           CKReadbackCallback Callback, void *User) override;

    void SetDiagnosticContext(const CKRenderDiagnosticHandle *context) override {
        CKRasterizerContext::SetDiagnosticContext(context);
        m_FFP.SetDiagnosticContext(context);
    }

    // --- Diagnostics ---
    // --- Test access ---
    CKFixedFunctionPipeline *GetFFPipelineForTests() { return &m_FFP; }
    CKBOOL RegisterTextureForTests(CKDWORD Handle, const CKTextureDesc &Desc) {
        return m_PublicResources.InsertTexture(Handle, Desc);
    }
    CKDWORD GetTargetForTests() const { return m_TargetState.Texture; }
    CKBOOL IsInSceneForTests() const { return m_FrameState.IsSceneActive(); }
    CKBOOL IsOverlayPhaseForTests() const { return m_FrameState.IsOverlayActive(); }
    CKDWORD GetPassCountForTests() const { return m_FramePasses; }
    int GetLiveResourceCountForTests(CKDWORD TypeMask) const;
    CKDWORD GetBackBufferTextureForTests() const { return m_BackBufferTexture; }
    CKDWORD GetNativeTargetTextureForTests() const {
        return m_Present.NativeTarget().ColorTexture;
    }
#if defined(CKSDL_GPU_TEST_HOOKS)
    void DisablePresentResourcesForTests() {
        m_Present.DisableResourcesForTests();
    }
    void RestorePresentResourcesForTests() {
        m_Present.RestoreResourcesForTests();
    }
#endif
    SDL_GPUTexture *GetNativeTextureForTests(CKDWORD Handle) const {
        const std::shared_ptr<CKSdlGpuTexture> texture = Textures.Get(Handle);
        return texture ? texture->Image.get() : NULL;
    }
    CKBOOL IsBorrowedTextureForTests(CKDWORD Handle) const {
        const std::shared_ptr<CKSdlGpuTexture> texture = Textures.Get(Handle);
        return texture && texture->Borrowed ? TRUE : FALSE;
    }
    const CKSdlGpuSubmissionStats &GetPendingSubmissionStatsForTests() const {
        return FrameStats;
    }
    const CKLightData &GetLightForTests(CKDWORD Index) const { return m_FFP.GetLight((int)Index); }
    CKBOOL IsLightEnabledForTests(CKDWORD Index) const { return m_FFP.IsLightEnabled((int)Index); }
    const CKMaterialData &GetMaterialForTests() const { return m_FFP.GetMaterial(); }
    const CKViewportData &GetViewportForTests() const { return m_FFP.GetViewport(); }
    const CKRasterizerOptions &GetOptionsForTests() const { return m_Options; }
    CKERROR FlushPendingCommandsForTests();
    CKERROR AcquireSwapchainForTests();
    void CollectForTests();
    // Observe a cached texture's lifetime without retaining it past shutdown.
    std::weak_ptr<CKSdlGpuTexture> GetDepthPadForTests() const {
        return DepthPads.Size() ? DepthPads.Back().Texture : std::weak_ptr<CKSdlGpuTexture>();
    }
    std::weak_ptr<SDL_GPUGraphicsPipeline> GetLastPipelineForTests() const {
        return PendingPipelines.Size() ? PendingPipelines.Back() : std::weak_ptr<SDL_GPUGraphicsPipeline>();
    }
    CKBOOL CompleteEmptySubmissionsForTests();
    // Runs background jobs and completes them with a spent budget.
    CKBOOL CollectJobsWithinBudgetForTests();
    // Waits for background compilation, then completes it as a frame
    // boundary would without a budget, until completing it queues no more.
    // Call between frames.
    CKBOOL FinishBackgroundWorkForTests(Sint32 TimeoutMs);
    // False when CKRE_SDL_GPU_FF_JIT=0 or the compiler emits no format of
    // the device, as on Metal.
    CKBOOL IsFFJitEnabledForTests() const { return m_FFJitFormat != SDL_GPU_SHADERFORMAT_INVALID; }
    SDL_GPUShaderFormat GetShaderFormatForTests() const { return ShaderFormat; }
    void SetShaderDepthClampForTests() { ShaderDepthClamp = true; }
    const char *GetDeviceNameForTests() const {
        return SDL_GetStringProperty(SDL_GetGPUDeviceProperties(Device), SDL_PROP_GPU_DEVICE_NAME_STRING, "");
    }
    struct FFJitCounts {
        CKDWORD Queued = 0, Ready = 0, Rejected = 0, Programs = 0, Pipelines = 0;
        CKDWORD Candidates = 0, DrawKeys = 0;
        // Precompiled shaders the worker has created for the manifest.
        CKDWORD Shaders = 0;
        // The pipelines of precompiled programs.
        CKDWORD Precompiled = 0;
        // The sampler slots the ready shaders bind.
        CKDWORD Samplers = 0;
        CKDWORD PositionTPrograms = 0, PositionTPipelines = 0;
        CKDWORD UnlitPrograms = 0, UnlitPipelines = 0;
        CKDWORD LitPrograms = 0, LitPipelines = 0;
    };
    FFJitCounts CountFFJitProgramsForTests() const;
    struct PipelineCacheCounts {
        CKDWORD Slots = 0, Entries = 0, Ready = 0, Pending = 0, Failed = 0;
    };
    PipelineCacheCounts CountPipelineCacheForTests() const;
    bool SetPipelineCacheLimitForTests(int limit);
private:
    CKSdlGpuConfiguration m_Configuration;
    friend class CKSdlGpuPresentStage;
    typedef CKFFVertexBufferData VertexBufferData;
    typedef CKFFIndexBufferData IndexBufferData;

    // SDL_GPU command and resource helpers. They are private methods of the
    // concrete Context so native failure, submission and lifetime policy stay
    // local to the one owner.
    bool Ready() const {
        return Device && SDL_GetCurrentThreadID() == Thread && Error == CK_OK;
    }
    CKERROR Fail(const char *Operation);
    // The SDL payload format for a shader target, or INVALID when this
    // device cannot create it.
    SDL_GPUShaderFormat NativeShaderFormat(CK_SHADER_FORMAT Format,
                                           CK_SHADER_PROFILE Profile) const;
    bool EnsureCommands();
    CKERROR AcquireSwapchain();
    CKERROR SetPresentMode(CKPresentSync sync);
    CKERROR Flush(bool PresentWindow = true);
    // Empties the queued draw batch, keeping its storage warm.
    void ResetBatch();
    CKSdlGpuGeometryUpload UploadGeometry(const XArray<CKBYTE> &Vertices,
                                          const XArray<CKBYTE> &Indices);
    CKERROR UploadBuffer(SDL_GPUBuffer *Buffer, unsigned Offset,
                         const void *Data, unsigned Size, bool Cycle);
    CKERROR UploadTexture(CKSdlGpuTexture &Texture, unsigned Mip,
                          unsigned Layer, const CKRECT *Region,
                          const VxImageDescEx &Data);
    CKERROR UploadTexturePixels(CKSdlGpuTexture &Texture, unsigned Mip,
                                unsigned Layer, unsigned X, unsigned Y,
                                unsigned Width, unsigned Height,
                                const XArray<CKBYTE> &Pixels);
    CKERROR GenerateUploadMips(CKSdlGpuTexture &Texture, unsigned Layer);
    CKERROR GenerateGpuMips(CKSdlGpuTexture &Texture, unsigned Layer);
    CKERROR GenerateVolumeMips(CKSdlGpuTexture &Texture);
    CKERROR CopyVolumeSlice(CKSdlGpuTexture &Texture, unsigned Mip,
                            unsigned Layer, SDL_GPUTexture *Slice,
                            bool ToVolume);
    CKERROR PreserveTexture(CKSdlGpuTexture &Texture);
    CKERROR PrepareDepthPad(
        const std::shared_ptr<CKSdlGpuTexture> &Source,
        const CKSamplerDesc &Sampler,
        std::shared_ptr<CKSdlGpuTexture> &Padded,
        float Transform[4]);
    CKERROR ClearRect(SDL_GPURenderPass *Pass,
                      const CKRenderPassDesc &Desc,
                      SDL_GPUTextureFormat ColorFormat,
                      SDL_GPUTextureFormat DepthFormat,
                      SDL_GPUSampleCount Samples, CKDWORD ColorWrites = CKRST_STATE_WRITE_RGBA);
    CKERROR ConvertColorTexture(SDL_GPUTexture *Source,
                                SDL_GPUTexture *Destination,
                                SDL_GPUTextureFormat DestinationFormat,
                                unsigned Width, unsigned Height);
    CKERROR DrawColorTexture(SDL_GPURenderPass *Pass,
                             SDL_GPUTexture *Source,
                             SDL_GPUTextureFormat ColorFormat,
                             SDL_GPUTextureFormat DepthFormat,
                             SDL_GPUSampleCount Samples,
                             unsigned Width, unsigned Height,
                             const SDL_Rect &Scissor,
                             CKDWORD ColorTargetFormat,
                             CKBOOL Dither,
                             CKBOOL ExplicitQuantize,
                             CKDWORD ColorWrites = CKRST_STATE_WRITE_RGBA);
    CKERROR EnsureDitherTargets(unsigned Width, unsigned Height,
                                unsigned Samples,
                                SDL_GPUTextureFormat SourceFormat);
    CKERROR SnapshotDitherSource(SDL_GPUTexture *Source,
                                SDL_GPUTextureType SourceType,
                                unsigned SourceMip, unsigned SourceLayer,
                                unsigned Width, unsigned Height,
                                SDL_GPUTexture **Snapshot);
    // The pipeline of a draw, and the program it is of: the draw's, or its
    // fallback until the worker has created the draw program's own.
    SDL_GPUGraphicsPipeline *Pipeline(
        const CKSdlGpuDraw &Draw, SDL_GPUTextureFormat Color,
        SDL_GPUTextureFormat Depth, SDL_GPUSampleCount Samples,
        const CKSdlGpuProgram **Owner = nullptr);
    // Queues the worker's creation of the pipeline of a program for a draw,
    // unless the program has or awaits it already, or the outstanding job
    // budget is full. Deferred requests leave no entry and can retry. The
    // programs are specialized ones, and precompiled ones the manifest prewarms.
    // False only when the request was deferred.
    bool QueuePipeline(const CKSdlGpuDraw &Draw, SDL_GPUTextureFormat Color,
                       SDL_GPUTextureFormat Depth, SDL_GPUSampleCount Samples,
                       CKSdlGpuJobPriority Priority);
    // Creates the pipeline of a draw at once, or completes the worker's job
    // for it when the manifest prewarms it. Null when it cannot be created.
    CKSdlGpuPipelineEntry *CreatePipeline(CKSdlGpuProgram &Program,
                                          const CKSdlGpuPipelineKey &Key,
                                          const CKSdlGpuDraw &Draw,
                                          SDL_GPUTextureFormat Color,
                                          SDL_GPUTextureFormat Depth,
                                          SDL_GPUSampleCount Samples);
    CKSdlGpuPipelineEntry *ReservePipeline(CKSdlGpuProgram &Program,
                                          const CKSdlGpuPipelineKey &Key);
    SDL_GPUGraphicsPipeline *UsePipeline(CKSdlGpuPipelineEntry &Entry);
    std::shared_ptr<SDL_GPUSampler> Sampler(const CKSamplerDesc &Desc, bool PointTexels = false);
    void PruneProgramCaches();
    void Collect();
    // Takes ownership; the worker starts with its first job. A job
    // submitted after another runs once that one has run.
    bool SubmitJob(CKSdlGpuJob *Job,
                   CKSdlGpuJobPriority Priority = CKSDLGPU_JOB_NORMAL,
                   const CKSdlGpuJob *After = nullptr);
    // Completes finished jobs in the order they ran, until BudgetNs of the
    // calling thread's time is spent; the next call completes the rest.
    // Call only at a frame boundary. Returns the number completed.
    int CollectJobs(Uint64 BudgetNs);
    bool StartWorker();
    // Creates shaders on the worker. Programs take them at once; their
    // pipelines wait for the job, and a pipeline created while drawing
    // claims it.
    class ShaderJob;
    // CreateShader, leaving the SDL shader to Job when given.
    CKERROR CreateShader(const CKShaderDesc *Desc, CKDWORD *Out, ShaderJob *Job);
    // Completes now the jobs creating a program's shaders. False when one
    // is missing.
    bool ClaimShaders(const CKSdlGpuProgram &Program);

    // Snapshot of the current target at RequestReadback, completed by an
    // owned backend ticket and delivered at a frame boundary.
    struct PendingReadback {
        CKReadbackCallback Callback;
        void *User;
        CKRECT Rect;
        CKBOOL HasRect;
        VXBUFFER_TYPE Buffer;
        CKBOOL Done;
        CKBOOL Success;
        CKDWORD Width;
        CKDWORD Height;
        CKDWORD Pitch;
        VX_PIXELFORMAT Format;
        CKBOOL YFlip;
        XArray<CKBYTE> Data;
        CKSdlGpuReadbackTicket Ticket;

        PendingReadback()
            : Callback(NULL), User(NULL), HasRect(FALSE), Buffer(VXBUFFER_BACKBUFFER), Done(FALSE),
              Success(FALSE), Width(0), Height(0), Pitch(0), Format(UNKNOWN_PF), YFlip(FALSE),
              Ticket() {
            Rect.left = Rect.top = Rect.right = Rect.bottom = 0;
        }
    };

    void Diag(CKRST_DIAGNOSTIC Kind) { ++m_Stats.Diagnostics[Kind]; }
    CKRST_DIAGNOSTIC DrawRejectDiagnostic() const;
    void RecordDrawApproximations();

    // Frame flow
    CKBOOL PrepareFrameTarget();
    CKBOOL OpenPass(CKDWORD RenderTarget, const CKRECT &Rect, CKDWORD ClearFlags, CKDWORD Color,
                    float Z, CKDWORD Stencil, const char *Name);
    CKBOOL CanContinuePass(CKDWORD RenderTarget, const CKRECT &Rect) const;
    CKBOOL EnsureDrawPass();
    CKRECT CurrentTargetRect() const;
    CKRECT WindowRect() const;
    // Engine coordinates: the logical target is the window or the
    // target texture; the physical pass rect may be scaled by RenderScale.
    CKRECT LogicalTargetRect() const;
    CKRECT ScaleToPhysical(const CKRECT &Rect) const;
    void UpdateTargetExtents();
    CKDWORD CurrentSceneFrameBuffer() const;
    CKDWORD OverlayFrameBuffer() const;
    CKDWORD CurrentPassFrameBuffer() const;
    CKRECT CurrentPassRect() const;
    CKBOOL CompositeScene();
    CKBOOL PresentInternalTarget(CKPresentSync Sync);
    void FinishFrame();
    void ApplyOptions();
    CKBOOL ReleaseTarget();
    void UpdateAlphaTestPrecision();

    // Draw helpers
    CKBOOL ValidatePrimitive(VXPRIMITIVETYPE Type, int ElementCount);
    CKBOOL CheckDeviceForDraw();
    void CountDraw(VXPRIMITIVETYPE Type, int ElementCount);
    CKBOOL SubmitVertexBuffer(VXPRIMITIVETYPE Type, CKDWORD VBHandle, const VertexBufferData &VB,
                              CKDWORD IBHandle, CKDWORD BaseVertex,
                              CKDWORD VertexCount, CKDWORD StartIndex, CKDWORD IndexCount,
                              const CKWORD *Indices = NULL);
    CKBOOL SubmitPreparedDraw();
    CKDWORD GetNativeVertexLayout(CKDWORD FormatFlags);
    void ClearNativeVertexLayouts();
    CKDWORD ResolveNativeFFProgram(
        const CKFFProgramContext &ProgramContext,
        const CKFFTextureBindingSet &Textures,
        const CKFFConstantSet *Constants,
        CKBOOL PositionTDepthPad, CKBOOL DepthClipEnabled);
    // The precompiled program of an artifact, created on first use. Job,
    // when given, creates the shaders it adds.
    CKDWORD NativeFFProgram(CKFFProgramVariant Variant,
                            const CKSdlGpuFFFragmentArtifactKey &Artifact,
                            CKBOOL PositionTDepthPad, ShaderJob *Job = nullptr);
    void ClearNativeFFPrograms();

    // Fragment programs compiled at runtime (CKSdlGpuRasterizerFFJit.cpp).
    // A draw names the key of its fragment program and of the draw state the
    // shader of its artifact branches on. The draws of keys that compile
    // alike share one resident entry, whose shader the worker compiles and
    // creates. They bind the entry's programs at once and draw with the
    // precompiled pipelines until the worker has created the programs' own,
    // right after the shader. The manifest of the device queues the
    // programs and pipelines of earlier runs at idle priority before any
    // draw asks for them, after the precompiled shaders they draw with.
    class FFJitJob;
    // The lanes and switches of a CKFFNativeFragmentKey, then the sampler
    // layout.
    enum {
        FF_JIT_KEY_LAYOUT = CKFF_FRAGMENT_PROGRAM_LANE_COUNT +
                            CKFF_NATIVE_FRAGMENT_SWITCH_WORD_COUNT,
    };
    typedef CKSdlGpuFixedKey<FF_JIT_KEY_LAYOUT + 1> FFJitKey;
    typedef CKSdlGpuFixedKeyHash<FF_JIT_KEY_LAYOUT + 1> FFJitKeyHash;
    static FFJitKey MakeFFJitKey(const CKFFNativeFragmentKey &Fragment,
                                 CKFFSamplerLayout Layout);
    // The artifact a key names: its layout, and the shader sampling and
    // comparison samplers of its switches.
    static CKSdlGpuFFFragmentArtifactKey FFJitArtifact(const FFJitKey &Key);
    struct FFJitProgram {
        enum Status { QUEUED, READY, REJECTED };
        // Canonical.
        FFJitKey Key;
        Status State = QUEUED;
        // Registered when the entry is queued, before the worker creates it.
        CKDWORD PixelShader = 0;
        CKDWORD PositionTShader[2] = {};
        CKDWORD DepthPadShader[2] = {};
        CKDWORD UnlitShader[2] = {};
        CKDWORD LitShader[2] = {};
        // A program of the shader for the draws of each precompiled program
        // they replace, whose interface and pipelines it takes.
        struct Binding {
            CKDWORD Precompiled;
            CKFFProgramVariant Variant;
            CKDWORD Program;
            CKSdlGpuProgram::VertexJitKind VertexKind;
        };
        XArray<Binding> Programs;
        CKSdlGpuFFJitUsage Usage;
        // Deterministic tie break, including the order of unused manifest keys.
        CKDWORD Rank = 0;
        // A loaded program's compilation, promoted when a draw uses it.
        CKSdlGpuJob *IdleJob = nullptr;
        // The loaded pipelines to queue once the program is compiled.
        XArray<CKSdlGpuFFJitPipelineRecord> Prewarm;
    };
    void InitFFJit();
    void LoadFFJitManifest();
    void PrewarmFFJitProgram(FFJitProgram &Entry);
    // Queues at idle priority the pipeline of a manifest record for a
    // program.
    void PrewarmFFJitPipeline(CKDWORD Program, const CKSdlGpuFFJitPipelineRecord &Record);
    // False when the budget deferred it.
    bool QueueFFJitPrewarm(const std::shared_ptr<CKSdlGpuProgram> &Program,
                           const CKSdlGpuFFJitPipelineRecord &Record);
    // Queues deferred prewarms while the idle budget allows.
    void RetryFFJitPrewarms();
    // Records for the next run the compiled programs and their pipelines,
    // and the pipelines drawn precompiled.
    void SaveFFJitManifest();
    CKDWORD ResolveFFJitProgram(const CKFFFragmentProgram &FragmentProgram,
                                const CKFFConstantSet *Constants,
                                const CKSdlGpuFFFragmentArtifactKey &Artifact,
                                CKFFProgramVariant Variant,
                                CKDWORD Precompiled);
    // The entry of a new draw key, or -1 while admission is deferred. Deferred
    // keys are retried: neither queue pressure nor capacity is a rejection.
    int AddFFJitDrawKey(const FFJitKey &DrawKey, CKFFNativeFragmentKey Fragment,
                        CKFFSamplerLayout Layout);
    int AddFFJitProgram(const FFJitKey &Key, CKDWORD Rank);
    int AdmitFFJitProgram(const FFJitKey &Key);
    // Reinsert the live entries in place, dropping removal tombstones.
    void RebuildFFJitCandidates();
    void RebuildFFJitKeys();
    void ReleaseFFJitProgram(FFJitProgram &Entry);
    // Queues the compilation of a new entry and registers its shader. False
    // when the entry is rejected.
    bool SubmitFFJitProgram(FFJitProgram &Entry, const CKFFNativeFragmentKey &Fragment,
                            CKFFSamplerLayout Layout, CKSdlGpuJobPriority Priority);
    // The program of an entry for the draws of a precompiled program,
    // created on first use. When it cannot be, 0 is returned and remembered
    // for that binding only; those draws stay precompiled.
    CKDWORD BindFFJitProgram(FFJitProgram &Entry, CKFFProgramVariant Variant,
                             CKDWORD Precompiled, CKSdlGpuProgram::VertexJitKind VertexKind = CKSdlGpuProgram::PRECOMPILED_VERTEX);
    CKDWORD CreateFFJitProgram(CKDWORD PixelShader,
                               CKFFProgramVariant Variant,
                               CKDWORD Precompiled, CKDWORD PositionTShader, CKDWORD DepthPadShader, CKDWORD Shader3d,
                               CKSdlGpuProgram::VertexJitKind VertexKind);
    // The DXBC vertex shader of a variant, padding depth if the fallback's
    // shader does. Created on first use, by Job when given.
    CKDWORD FFJitVertexShader(CKFFProgramVariant Variant, CKDWORD FallbackShader,
                              ShaderJob *Job);
    // The shader holds no SDL shader when the worker could not compile or
    // create it.
    void CompleteFFJitProgram(const FFJitKey &Key,
                              const std::shared_ptr<CKSdlGpuShader> &Shader);
    void ClearFFJitPrograms();

    // Readback helpers
    CKBOOL BuildReadbackImage(const PendingReadback &Readback, VxImageDescEx &Desc,
                              XArray<CKBYTE> &Pixels) const;
    // The swapchain is never read. Capture the current scene/overlay or bound
    // 2D target at the call position; backend tickets retain their own storage.
    CKBOOL CanReadNativeTarget();
    CKBOOL CanReadTargetTexture();
    CKBOOL CanReadCurrentTarget();
    CKBOOL ResolveCopySource();
    CKBOOL BlitForReadback();
    CKBOOL IssueTextureReadback(PendingReadback &Readback);
    CKBOOL CaptureReadback(PendingReadback &Readback);
    // Frame without scene content: re-presents the native target so the window
    // keeps its image while waiting, and/or blits the readback source.
    CKBOOL SubmitReadbackFrame(CKBOOL Present, CKBOOL Blit, CKDWORD *FrameNumber);
    void DeliverReadbacks();
    void CancelReadbacks();
    CKBOOL CompleteReadback(PendingReadback &Readback, CKBOOL Wait);
    CKBOOL ValidateRect(const CKRECT *Rect, CKDWORD Width, CKDWORD Height) const;

    CKSdlGpuContextReadyFunction m_Ready;
    void *m_ReadyUser;
    CKFixedFunctionPipeline m_FFP;
    CKFFShaderCache m_ShaderCache;
    CKDWORD m_NativeFFPrograms[CKFF_PROGRAM_VARIANT_COUNT]
                                [CKSDL_GPU_FF_FRAGMENT_ARTIFACT_COUNT]
                                [2] = {};
    CKDWORD m_NativeFFVertexShaders[CKFF_PROGRAM_VARIANT_COUNT] = {};
    CKDWORD m_NativeFFDepthPadVertexShaders[2] = {};
    CKDWORD m_NativeFFDepthClampVertexShaders[3] = {};
    CKDWORD m_NativeFFPixelShaders[
        CKSDL_GPU_FF_FRAGMENT_ARTIFACT_COUNT] = {};
    // INVALID when every program draws with the precompiled shaders.
    SDL_GPUShaderFormat m_FFJitFormat = SDL_GPU_SHADERFORMAT_INVALID;
    bool m_FFJitVertexEnabled = true;
    CKSdlGpuFFJitStats m_FFJitStats;
    // The job creating the precompiled shaders of the manifest, which
    // compilations run after.
    ShaderJob *m_FFShaderJob = nullptr;
    // Manifest pipelines the idle budget deferred, queued again as the
    // collected jobs free it. A destroyed program drops its records.
    struct FFJitDeferredPrewarm {
        std::weak_ptr<CKSdlGpuProgram> Program;
        CKSdlGpuFFJitPipelineRecord Record;
    };
    XClassArray<FFJitDeferredPrewarm> m_FFJitDeferredPrewarms;
    int m_FFJitDeferredPrewarmNext = 0;
    CKDWORD m_FFWorkerShaders = 0;
    // Resident slots, and the index of each canonical key's entry. Cold slots
    // can be reused once their shader compilation has finished.
    XClassArray<FFJitProgram> m_FFJitPrograms;
    XSHashTable<int, FFJitKey, FFJitKeyHash> m_FFJitKeys;
    // Recently admitted draw keys avoid repeated canonicalization. Slot reuse
    // invalidates this index; deferred keys are deliberately not remembered.
    XSHashTable<int, FFJitKey, FFJitKeyHash> m_FFJitDrawKeys;
    // Bounded FIFO of exact canonical keys seen on resident-cache misses.
    // Resident entries keep their own usage. Candidate history may expire.
    XSHashTable<CKSdlGpuFFJitUsage, FFJitKey, FFJitKeyHash> m_FFJitCandidates;
    XArray<FFJitKey> m_FFJitCandidateOrder;
    unsigned m_FFJitCandidateCursor = 0;
    uint64_t m_FFJitClock = 0;
    // DXBC programs cannot use the DXIL vertex shaders.
    CKDWORD m_FFJitVertexShaders[CKFF_PROGRAM_VARIANT_COUNT] = {};
    CKDWORD m_FFJitDepthPadVertexShaders[2] = {};
    // Empty when the manifest is disabled.
    XString m_FFJitManifest;
    uint64_t m_FFJitIdentity = 0;
    CKDWORD m_FFJitUses = 0;
    XSHashTable<CKDWORD, CKDWORD> m_NativeVertexLayouts;
    CKSdlGpuPresentStage m_Present;
    // Verbatim fixed-function state mirror.

    // Frame
    CKFFFrameState m_FrameState;
    CKDWORD m_PassTarget;
    CKDWORD m_LastDeviceFrame;     // backend frame counter after the last Present()

    // Target
    CKFFRenderTargetState m_TargetState;
    CKDWORD m_TargetFrameBuffer;
    CKDWORD m_TargetDepthTexture;
    CKDWORD m_BackBufferTexture;

    // Resources
    CKFFResourceStore m_PublicResources;
    CKFFBufferUseTracker m_BufferUses;
    CKDWORD m_CopyTexture;
    CKDWORD m_CopyWidth;
    CKDWORD m_CopyHeight;

    // Readback
    XArray<PendingReadback *> m_Readbacks;

    // Stats
    CKDWORD m_FrameDrawCalls;
    CKDWORD m_FramePrimitives;
    CKDWORD m_FramePasses;
    CKDWORD m_FrameClears;
    CKDWORD m_FrameTextureUploads;
    CKDWORD m_FrameBufferUploads;
    CKBOOL m_LayoutMismatchLogged;

    // Native SDL_GPU state is owned directly by this concrete Context.
    SDL_GPUDevice *Device = nullptr;
    bool OwnsDevice = true;
    SDL_Window *Window = nullptr; // borrowed from Player
    bool WindowClaimed = false;
    SDL_ThreadID Thread = 0;
    SDL_GPUShaderFormat ShaderFormat = 0;
    bool ExplicitCubeAnisotropy = false;
    bool ShaderDepthClamp = false;
    CKRasterizerDeviceCaps Caps;
    CKSdlGpuSubmissionStats Stats;
    CKSdlGpuSubmissionStats FrameStats;
    CKERROR Error = CK_OK;
    CKDWORD DebugFlags = 0;
    CKDWORD Submission = 0;
    CKQWORD LastSubmitId = 0;
    CKQWORD CompletedSubmitId = 0;
    uint64_t DrawApproximations = 0;
    unsigned Width = 0;
    unsigned Height = 0;
    SDL_GPUPresentMode PresentMode = SDL_GPU_PRESENTMODE_VSYNC;
    bool ImmediatePresentSupported = false;
    SDL_GPUCommandBuffer *Commands = nullptr;
    SDL_GPUTexture *Swapchain = nullptr;
    unsigned SwapWidth = 0;
    unsigned SwapHeight = 0;
    bool PresentCopySupported = false;
    bool PresentCopyLogged = false;
    bool PassOpen = false;
    CKRenderPassDesc Pass;
    std::shared_ptr<CKSdlGpuTarget> Target;
    XClassArray<CKSdlGpuDraw> Draws;
    CKSdlGpuDrawResourceBatch DrawResources;
    CKSdlGpuBinding SamplerBindings[CKFF_TEXTURE_SLOT_COUNT];
    // Draw-scoped owners of padded depth copies; see CKSdlGpuOwnerScratch.
    std::shared_ptr<CKSdlGpuTexture> DepthPadOwners[CKFF_TEXTURE_SLOT_COUNT];
    CKSdlGpuUniformBatch Uniforms;
    CKSdlGpuBindingBatch Bindings;
    CKSdlGpuTransientStorage TransientVertices;
    CKSdlGpuTransientStorage TransientIndices;
    CKDWORD NextTransientToken = 1;
    XArray<CKSdlGpuTransientVertexInfo> TransientVertexInfo;
    XArray<CKSdlGpuTransientIndexInfo> TransientIndexInfo;
    CKSdlGpuDefaultVertexTable DefaultVertexBuffers;
    std::shared_ptr<CKSdlGpuProgram> ClearProgram;
    std::shared_ptr<CKSdlGpuProgram> VolumeMipProgram;
    std::shared_ptr<CKSdlGpuProgram> DitherProgram;
    std::shared_ptr<SDL_GPUSampler> DitherSampler;
    std::shared_ptr<SDL_GPUTexture> DitherScratch;
    std::shared_ptr<SDL_GPUTexture> DitherMultisample;
    std::shared_ptr<SDL_GPUTexture> DitherResolved;
    std::shared_ptr<SDL_GPUTexture> DitherSource;
    SDL_GPUTextureFormat DitherSourceFormat = SDL_GPU_TEXTUREFORMAT_INVALID;
    unsigned DitherScratchWidth = 0;
    unsigned DitherScratchHeight = 0;
    unsigned DitherScratchSamples = 1;
    CKSdlGpuDefaultTextureTable DefaultTextures;
    XClassArray<std::shared_ptr<CKSdlGpuReadback>> Readbacks;
    // Completed submissions must destroy their owners, not retain inactive
    // elements in spare array capacity.
    std::deque<CKSdlGpuSubmission> Submissions;
    XClassArray<std::shared_ptr<CKSdlGpuGeometryBuffer>> PendingGeometry;
    struct PipelineSlot {
        std::weak_ptr<CKSdlGpuProgram> Program;
        CKSdlGpuPipelineKey Key;
    };
    // Global across JIT, fallback, public and helper programs. Weak owners
    // allow a deleted program's slots to be reused without keeping it alive.
    static constexpr int DefaultPipelineCacheLimit = 1024;
    int PipelineCacheLimit = DefaultPipelineCacheLimit;
    XClassArray<PipelineSlot> PipelineSlots;
    uint64_t PipelineClock = 0;
    XClassArray<std::shared_ptr<SDL_GPUGraphicsPipeline>> PendingPipelines;
    XClassArray<std::shared_ptr<CKSdlGpuGeometryBuffer>> FreeGeometry;
    size_t FreeGeometryBytes = 0;
    XClassArray<std::shared_ptr<CKSdlGpuBufferUploadPage>> PendingBufferUploads;
    XClassArray<std::shared_ptr<CKSdlGpuBufferUploadPage>> FreeBufferUploads;
    size_t FreeBufferUploadBytes = 0;
    XArray<CKBYTE> BatchVertices;
    XArray<CKBYTE> BatchIndices;
    CKSdlGpuSamplerTable Samplers;
    XClassArray<CKSdlGpuDepthPad> DepthPads;
    CKSdlGpuTable<CKSdlGpuTexture> Textures;
    CKSdlGpuTable<CKSdlGpuBuffer> VertexBuffers;
    CKSdlGpuTable<CKSdlGpuBuffer> IndexBuffers;
    CKSdlGpuTable<CKSdlGpuLayout> Layouts;
    CKSdlGpuTable<CKSdlGpuShader> ShaderObjects;
    CKSdlGpuTable<CKSdlGpuProgram> Programs;
    CKSdlGpuTable<CKSdlGpuTarget> Targets;
    // Last, so it stops before anything its jobs reference is destroyed.
    CKSdlGpuWorker Worker;
};

#endif // CKSDLGPURASTERIZERCONTEXT_H
