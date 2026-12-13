#pragma once

#include "CKGLRasterizer.h"
#include "CKGLState.h"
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
    void SetSyncForTests(PFNGLFENCESYNCPROC fence, PFNGLCLIENTWAITSYNCPROC wait) {
        if (fence) gl.FenceSync = fence;
        if (wait) gl.ClientWaitSync = wait;
    }
    void SetMakeCurrentForTests(decltype(&SDL_GL_MakeCurrent) fn) { makeCurrent = fn; }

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


private:
    using VertexBufferData = CKFFVertexBufferData;
    using IndexBufferData = CKFFIndexBufferData;
    struct Texture {
        GLuint name = 0;
        GLenum target = GL_TEXTURE_2D, format = GL_RGBA8;
        int width = 0, height = 0, depth = 1, levels = 1;
        bool borrowed = false, generate = false;
        std::vector<XArray<CKBYTE>> cubeBases;
    };
    struct Surface {
        GLuint fbo = 0, color = 0, depth = 0, multisample = 0, resolve = 0;
        int width = 0, height = 0, samples = 1;
        bool owned = false, dirty = false;
        GLuint ReadFBO() const { return resolve ? resolve : fbo; }
    };
    struct Program {
        GLuint name = 0;
        GLint quantize = -1, lineClip = -1, taps[16] = {};
        int appliedTaps[16] = {};
        GLint cubeFilter[16] = {}, cubeLod[16] = {};
        GLint shadowBorder[16] = {};
        std::array<GLfloat, 4> appliedShadowBorder[16] = {};
        struct CubeState {
            CK_FILTER_MODE min, mag, mip;
            int levels;
            float bias;
            CKDWORD first;
            bool nativeFootprint;
            bool operator!=(const CubeState &other) const {
                return min != other.min || mag != other.mag || mip != other.mip ||
                       levels != other.levels || bias != other.bias || first != other.first ||
                       nativeFootprint != other.nativeFootprint;
            }
        } cubes[16] = {};
        unsigned blocks = 0, samplerMask = 0;
    };
    struct VertexArray {
        GLuint name = 0, vertexBuffer = 0, indexBuffer = 0;
        size_t offset = 0;
        CKVertexElementDesc elements[20] = {};
        CKVertexLayoutDesc layout = {};
    };
    struct Stream {
        GLuint name = 0;
        size_t capacity = 0, used = 0;
    };
    struct Page {
        Stream vertices, indices, constants;
        GLsync fence = nullptr;
        CKQWORD submission = 0;
    };
    struct Readback {
        GLuint buffer = 0;
        GLsync fence = nullptr;
        CKRECT rect = {};
        bool cropped = false;
        CKReadbackCallback callback;
        void *user;
    };
    struct Bindings {
        GLuint program = 0, vao = 0;
        GLuint framebuffer = 0;
        GLuint textures[16] = {}, samplers[16] = {};
        CKQWORD revisions[CKRST_BLOCK_COUNT] = {};
        unsigned validBlocks = 0;
        CKFFPipelineState pipeline;
        bool validPipeline = false;
        int clips = -1;
    };
    struct Access {
        CKGLRasterizerContext &owner;
        bool valid;
        explicit Access(CKGLRasterizerContext &context) : owner(context), valid(owner.Enter()) {}
        ~Access() { if (valid && owner.accessDepth) owner.Leave(); }
        explicit operator bool() const { return valid; }
        Access(const Access &) = delete;
    };

    bool Enter();
    bool BindContext();
    void Leave();
    bool Ready() const;
    bool InitDevice();
    void DestroyDevice();
    bool Check(const char *operation);
    void Diag(CKRST_DIAGNOSTIC kind) { ++m_Stats.Diagnostics[kind]; }
    bool CreateSurface(Surface &surface, int width, int height, int samples,
                       const Texture *texture = nullptr, int layer = 0, bool backBuffer = false);
    bool ConfigureWindowTargets(int width, int height, CKDWORD backBuffer);
    bool ProbeSamples(int maximum);
    bool SupportsSamples(CKDWORD count) const {
        return count <= 1 || (CKFFSupportedMSAASamples(count, 16) && (sampleMask & count));
    }
    void DeleteSurface(Surface &surface);
    void Attach(GLenum attachment, const Texture &texture, int layer);
    void Resolve(Surface &surface);
    bool PrepareFrameTarget();
    void UpdateTargetExtents();
    Surface &Current();
    CKRECT LogicalTargetRect() const;
    bool Composite();
    void BindTarget();
    void Scissor(CKRECT rect);
    void FinishFrame();
    void DeliverReadbacks();
    void CancelReadbacks();
    bool ReadRegion(const CKRECT *requested, CKRECT &region);
    bool StoreTexture(const CKTextureDesc *desc, const CKGLTextureImportData *external, CKDWORD *out);
    void GenerateMips(Texture &texture);
    CKDWORD Allocate();
    CKERROR CreateBuffer(const CKBufferDesc *desc, CKDWORD *handle);
    CKERROR UpdateBuffer(const CKBufferUpdateDesc *update);
    CKERROR DestroyObject(CKDWORD handle, CKRST_OBJECTTYPE type);
    CKQWORD GetCompletedSubmitId();
    bool ValidatePrimitive(VXPRIMITIVETYPE type, int count);
    bool CheckDeviceForDraw();
    bool EnsureDrawPass();
    void CountDraw(VXPRIMITIVETYPE type, int count);
    CKRST_DIAGNOSTIC DrawRejectDiagnostic() const;
    void RecordDrawApproximations();
    CKBOOL SubmitVertexBuffer(VXPRIMITIVETYPE Type, CKDWORD VBHandle, const VertexBufferData &VB,
                              CKDWORD IBHandle, CKDWORD BaseVertex,
                              CKDWORD VertexCount, CKDWORD StartIndex, CKDWORD IndexCount,
                              const CKWORD *Indices = NULL);
    CKBOOL SubmitPreparedDraw();
    bool Draw(const CKFFDraw &draw);
    bool PrepareGeometry(const CKFFDraw &draw, size_t &indexOffset);
    size_t Upload(Stream &stream, const void *data, size_t size, size_t align);
    void ApplyPipeline(const CKFFPipelineState &pipeline);
    void ApplyTextures(Program &program, const CKFFTextureBindingSet &textures);
    GLuint Sampler(const CKSamplerDesc &desc);
    Program *SelectProgram(bool positionT, bool clip, const CKFFTextureBindingSet &textures,
                           const CKFFShaderKey *drawKey = nullptr, bool shaderLineClip = false,
                           bool shaderTriangleClip = false);
    bool ConfigureProgram(Program &program, GLuint name);
    bool Link(Program &program, const std::string &vertex, const std::string &fragment,
              const std::string &geometry = {});
    bool BindConstants(const Program &program, const CKFFConstantSet &constants);
    void BindProgram(GLuint program);

    CKGLFunctions gl;
    CKGLState host;
    SDL_Window *window = nullptr, *previousWindow = nullptr;
    SDL_GLContext context = nullptr, previousContext = nullptr;
    SDL_ThreadID thread = 0;
    decltype(&SDL_GL_MakeCurrent) makeCurrent = SDL_GL_MakeCurrent;
    unsigned accessDepth = 0;
    bool borrowed = false, debug = false, binaries = false, lost = false;
    bool labels = false, s3tc = false, robust = false;
    CKDWORD sampleMask = 0;
    int maxTarget = 0;
    int interval = -1, alignment = 1, maxCube = 0, maxVolume = 0, anisotropy = 1;
    CKRasterizerDeviceCaps caps;
    std::string fingerprint, cacheDirectory;
    bool appleSoftwareRenderer = false;
    std::vector<GLint> binaryFormats;
    std::map<unsigned, Program> programs;
    Program post, dither;
    GLint postParams = -1;
    Surface scratch;
    bool Quantize(CKFFColorTargetFormat format, bool enabled, unsigned writes);
    void ScreenPass(GLuint program, GLuint texture);
    GLuint emptyVAO = 0, defaults = 0;
    Texture padding[3];
    GLuint neutralSampler = 0;
    std::map<CKDWORD, VertexArray> vaos;
    std::vector<std::pair<CKSamplerDesc, GLuint>> samplers;
    Bindings bound;
    Page pages[3];
    CKQWORD submitted = 0, completed = 0;
    bool WaitForPage(Page &page, bool block);
    Page *PageForDraw();
    CKDWORD nextHandle = 0;
    std::map<CKDWORD, Texture> textures;
    std::map<CKDWORD, GLuint> buffers;
    std::map<std::pair<CKDWORD, int>, Surface> targets;
    Surface native, scene;
    Surface *target = nullptr;
    CKRasterizerOptions frameOptions;
    std::deque<Readback> readbacks;
    bool deliveringReadbacks = false;
    CKFixedFunctionPipeline m_FFP;
    CKFFResourceStore m_PublicResources;
    CKFFBufferUseTracker m_BufferUses;
    CKFFFrameState m_FrameState;
    CKFFRenderTargetState m_TargetState;
    CKDWORD m_BackBufferTexture = 0;
    CKDWORD m_FrameDrawCalls = 0, m_FramePrimitives = 0, m_FramePasses = 0;
    CKDWORD m_FrameClears = 0, m_FrameTextureUploads = 0, m_FrameBufferUploads = 0;
};
