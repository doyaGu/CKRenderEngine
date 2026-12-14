#ifndef CKGLRASTERIZERCONTEXT_H
#define CKGLRASTERIZERCONTEXT_H

#include "CKGLRasterizer.h"
#include "CKGLInternal.h"
#include "CKGLState.h"
#include "CKRasterizerContextData.h"
#include "CKFixedFunctionPipeline.h"
#include "CKFFBufferData.h"
#include "CKFFBufferUseTracker.h"
#include "CKFFContextState.h"
#include "CKFFResourceStore.h"
#include "CKFFShaderInterface.h"

#include <deque>
#include <map>
#include <string>
#include <vector>

class CKGLRasterizerDriver final : public CKRasterizerDriver {
public:
    explicit CKGLRasterizerDriver(CKRasterizer *owner);
    CKRasterizerContext *CreateContext() override;
    void Publish(const CKRasterizerDeviceCaps &caps, unsigned anisotropy);
};

class CKGLRasterizerContext final : public CKRasterizerContext {
public:
    explicit CKGLRasterizerContext(CKGLRasterizerDriver *driver) : CKRasterizerContext(driver) {}

    ~CKGLRasterizerContext() override;

    CKFixedFunctionPipeline *GetFFPipelineForTests() { return &m_FFP; }

    void SetSyncForTests(PFNGLFENCESYNCPROC fence, PFNGLCLIENTWAITSYNCPROC wait)
    {
        if (fence)
            m_GL.FenceSync = fence;
        if (wait)
            m_GL.ClientWaitSync = wait;
    }

    void SetMakeCurrentForTests(decltype(&SDL_GL_MakeCurrent) fn) { m_MakeCurrent = fn; }

    // --- Lifecycle ---
    CKBOOL Create(WIN_HANDLE Window,
                  int PosX,
                  int PosY,
                  int Width,
                  int Height,
                  int Bpp,
                  CKBOOL Fullscreen,
                  int RefreshRate,
                  int Zbpp,
                  int StencilBpp) override;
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
    CKBOOL DrawPrimitive(VXPRIMITIVETYPE Type,
                         CKWORD *Indices,
                         int IndexCount,
                         VxDrawPrimitiveData *Data) override;
    CKBOOL DrawPrimitiveVB(VXPRIMITIVETYPE Type,
                           CKDWORD VB,
                           CKDWORD StartVertex,
                           CKDWORD VertexCount,
                           CKWORD *Indices,
                           int IndexCount) override;
    CKBOOL DrawPrimitiveVBIB(VXPRIMITIVETYPE Type,
                             CKDWORD VB,
                             CKDWORD IB,
                             CKDWORD MinVertexIndex,
                             CKDWORD VertexCount,
                             CKDWORD StartIndex,
                             int IndexCount) override;

    // --- Resources ---
    CKBOOL CreateTexture(const CKTextureDesc *Desc, CKDWORD *OutHandle) override;
    CKBOOL ImportTexture(const CKTextureDesc *Desc,
                         const CKTextureImportDesc *Import,
                         CKDWORD *OutTexture) override;
    CKBOOL LoadTexture(CKDWORD Texture,
                       const VxImageDescEx &Image,
                       int MipLevel,
                       CKRST_CUBEFACE Face,
                       const CKRECT *Region) override;
    CKBOOL GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const override;
    CKBOOL
    CreateVertexBuffer(const CKVertexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) override;
    CKBOOL GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const override;
    CKBOOL CreateIndexBuffer(const CKIndexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) override;
    CKBOOL GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const override;
    void *LockVertexBuffer(CKDWORD VB,
                           CKDWORD StartVertex,
                           CKDWORD VertexCount,
                           CKRST_LOCKFLAGS Flags) override;
    CKBOOL UnlockVertexBuffer(CKDWORD VB) override;
    void *LockIndexBuffer(CKDWORD IB,
                          CKDWORD StartIndex,
                          CKDWORD IndexCount,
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
    CKBOOL RequestReadback(const CKRECT *Rect,
                           VXBUFFER_TYPE Buffer,
                           CKReadbackCallback Callback,
                           void *User) override;

    void SetDiagnosticContext(const CKRenderDiagnosticHandle *context) override
    {
        CKRasterizerContext::SetDiagnosticContext(context);
        m_FFP.SetDiagnosticContext(context);
    }

private:
    using VertexBufferData = CKFFVertexBufferData;
    using IndexBufferData = CKFFIndexBufferData;

    struct Access {
        CKGLRasterizerContext &Owner;
        bool Valid;

        explicit Access(CKGLRasterizerContext &context) : Owner(context), Valid(Owner.Enter()) {}

        ~Access()
        {
            if (Valid && Owner.m_AccessDepth)
                Owner.Leave();
        }

        explicit operator bool() const { return Valid; }

        Access(const Access &) = delete;
    };

    bool Enter();
    bool BindContext();
    void Leave();
    bool Ready() const;
    bool InitDevice();
    void DestroyDevice();
    bool Check(const char *operation);

    // Frame targets and readback
    void RecordDiagnostic(CKRST_DIAGNOSTIC kind) { ++m_Stats.Diagnostics[kind]; }

    bool CreateSurface(CKGLSurface &surface,
                       int width,
                       int height,
                       int samples,
                       const CKGLTexture *texture = nullptr,
                       int layer = 0,
                       bool backBuffer = false);
    bool ConfigureWindowTargets(int width, int height, CKDWORD backBuffer);
    bool ProbeSamples(int maximum);

    bool SupportsSamples(CKDWORD count) const
    {
        return count <= 1 || (CKFFSupportedMSAASamples(count, 16) && (m_SampleMask & count));
    }

    void DeleteSurface(CKGLSurface &surface);
    void Attach(GLenum attachment, const CKGLTexture &texture, int layer);
    void Resolve(CKGLSurface &surface);
    bool PrepareFrameTarget();
    void UpdateTargetExtents();
    CKGLSurface &CurrentSurface();
    CKRECT LogicalTargetRect() const;
    bool Quantize(CKFFColorTargetFormat format, bool enabled, unsigned writes);
    void ScreenPass(GLuint program, GLuint texture);
    bool Composite();
    void BindTarget();
    void Scissor(CKRECT rect);
    void FinishFrame();
    void DeliverReadbacks();
    void CancelReadbacks();
    bool ReadRegion(const CKRECT *requested, CKRECT &region);

    // Texture and buffer resources
    bool StoreTexture(const CKTextureDesc *desc, const CKGLTextureImportData *external, CKDWORD *out);
    void GenerateMips(CKGLTexture &texture);
    CKDWORD AllocateHandle();
    CKERROR CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle);
    CKERROR UpdateBuffer(const CKBufferUpdateDesc *update);
    CKERROR DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type);
    CKQWORD GetCompletedSubmitId();

    // Draw submission
    bool ValidatePrimitive(VXPRIMITIVETYPE type, int count);
    bool CheckDeviceForDraw();
    bool EnsureDrawPass();
    void CountDraw(VXPRIMITIVETYPE type, int count);
    CKRST_DIAGNOSTIC DrawRejectDiagnostic() const;
    void RecordDrawApproximations();
    CKBOOL SubmitVertexBuffer(VXPRIMITIVETYPE Type,
                              CKDWORD VBHandle,
                              const VertexBufferData &VB,
                              CKDWORD IBHandle,
                              CKDWORD BaseVertex,
                              CKDWORD VertexCount,
                              CKDWORD StartIndex,
                              CKDWORD IndexCount,
                              const CKWORD *Indices = NULL);
    CKBOOL SubmitPreparedDraw();
    bool Draw(const CKFFDraw &draw);
    bool WaitForPage(CKGLUploadPage &page, bool block);
    CKGLUploadPage *PageForDraw();
    bool PrepareGeometry(const CKFFDraw &draw, size_t &indexOffset);
    size_t Upload(CKGLUploadStream &stream, const void *data, size_t size, size_t align);
    void ApplyPipeline(const CKFFPipelineState &pipeline);
    void ApplyTextures(CKGLProgram &program, const CKFFTextureBindingSet &textures);
    GLuint Sampler(const CKSamplerDesc &desc);
    CKGLProgram *SelectProgram(bool positionT,
                               bool clip,
                               const CKFFTextureBindingSet &textures,
                               const CKFFShaderKey *drawKey = nullptr,
                               bool shaderScissor = false,
                               bool shaderTriangleClip = false);
    bool ConfigureProgram(CKGLProgram &program, GLuint name);
    bool Link(CKGLProgram &program,
              const std::string &vertex,
              const std::string &fragment,
              const std::string &geometry = {});
    bool BindConstants(const CKGLProgram &program, const CKFFConstantSet &constants);
    void BindProgram(GLuint program);

    // Context ownership and driver capabilities
    CKGLFunctions m_GL;
    CKGLState m_HostState;
    SDL_Window *m_SdlWindow = nullptr;
    SDL_Window *m_PreviousWindow = nullptr;
    SDL_GLContext m_GLContext = nullptr;
    SDL_GLContext m_PreviousContext = nullptr;
    SDL_ThreadID m_OwnerThread = 0;
    decltype(&SDL_GL_MakeCurrent) m_MakeCurrent = SDL_GL_MakeCurrent;
    unsigned m_AccessDepth = 0;
    bool m_BorrowedContext = false;
    bool m_DebugEnabled = false;
    bool m_SupportsProgramBinaries = false;
    bool m_DeviceLost = false;
    bool m_SupportsLabels = false;
    bool m_SupportsS3TC = false;
    bool m_SupportsRobustness = false;
    CKDWORD m_SampleMask = 0;
    int m_MaxTargetSize = 0;
    int m_SwapInterval = -1;
    int m_UniformAlignment = 1;
    int m_MaxCubeSize = 0;
    int m_MaxVolumeSize = 0;
    int m_MaxAnisotropy = 1;
    CKRasterizerDeviceCaps m_Caps;
    std::string m_Fingerprint;
    std::string m_CacheDirectory;
    bool m_AppleSoftwareRenderer = false;
    std::vector<GLint> m_BinaryFormats;

    // Programs, bindings and streaming buffers
    std::map<unsigned, CKGLProgram> m_Programs;
    CKGLProgram m_Post;
    CKGLProgram m_Dither;
    GLint m_PostParams = -1;
    CKGLSurface m_Scratch;
    GLuint m_EmptyVAO = 0;
    GLuint m_Defaults = 0;
    CKGLTexture m_Padding[3];
    GLuint m_NeutralSampler = 0;
    std::map<CKDWORD, CKGLVertexArray> m_VertexArrays;
    std::vector<std::pair<CKSamplerDesc, GLuint>> m_Samplers;
    CKGLBindings m_Bound;
    CKGLUploadPage m_UploadPages[3];
    CKQWORD m_Submitted = 0;
    CKQWORD m_Completed = 0;

    // Resource handles and frame targets
    CKDWORD m_NextHandle = 0;
    std::map<CKDWORD, CKGLTexture> m_Textures;
    std::map<CKDWORD, GLuint> m_Buffers;
    std::map<std::pair<CKDWORD, int>, CKGLSurface> m_RenderTargets;
    CKGLSurface m_BackBuffer;
    CKGLSurface m_SceneTarget;
    CKGLSurface *m_ActiveTarget = nullptr;
    CKRasterizerOptions m_FrameOptions;
    std::deque<CKGLReadback> m_Readbacks;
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

#endif // CKGLRASTERIZERCONTEXT_H
