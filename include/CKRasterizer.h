#ifndef CKRASTERIZER_H
#define CKRASTERIZER_H

// Virtools-style rasterizer base classes. The engine talks to a rasterizer
// plugin exclusively through the three implementation-bearing classes
// declared here. Common ownership and caller-visible bookkeeping live in the
// bases; graphics API work remains in each concrete Context.

#include <math.h>

#include "VxDefines.h"
#include "VxMath.h"
#include "CKError.h"
#include "CKRasterizerEnums.h"
#include "CKRasterizerTypes.h"

class CKRasterizerDriver;
struct CKRenderDiagnosticHandle;

class CKRasterizerContext;
class CKRasterizer;

// ===========================================================================
// Plugin entry point (unchanged since v1)
// ===========================================================================
// A rasterizer DLL exports one function, "CKRasterizerGetInfo", that fills
// this structure. The render engine rejects plugins whose InterfaceRevision
// differs from CKRST_INTERFACE_REVISION.

struct CKRasterizerInfo {
    XString DllName;
    XString Desc;
    INSTANCE_HANDLE DllInstance;
    CKRST_STARTFUNCTION StartFct;
    CKRST_CLOSEFUNCTION CloseFct;
    CKDWORD InterfaceRevision;

    CKRasterizerInfo()
        : DllInstance(NULL), StartFct(NULL), CloseFct(NULL), InterfaceRevision(0) {}
};

typedef void (*CKRST_GETINFO)(CKRasterizerInfo *);

// ===========================================================================
// CKRasterizer: one instance per plugin, owns the drivers
// ===========================================================================

class CKRasterizer {
public:
    CKRasterizer();
    virtual ~CKRasterizer();

    // Enumerates drivers. Returns FALSE when no usable driver exists.
    virtual CKBOOL Start(WIN_HANDLE AppWnd);
    virtual void Close();

    virtual int GetDriverCount() const;
    virtual CKRasterizerDriver *GetDriver(CKDWORD Index) const;

protected:
    void AddDriver(CKRasterizerDriver *Driver);

    WIN_HANDLE m_MainWindow;
    XArray<CKRasterizerDriver *> m_Drivers;
};

// ===========================================================================
// CKRasterizerDriver: one per adapter / implementation
// ===========================================================================
// The driver exposes display modes, accepted storage formats and native limits.

class CKRasterizerDriver {
public:
    CKRasterizerDriver(CKRasterizer *Owner = NULL, CKDWORD DriverIndex = 0,
                       CKSTRING Description = NULL, CKBOOL Hardware = FALSE,
                       CKRasterizerBackend Backend = CKRasterizerBackend::Unknown);
    virtual ~CKRasterizerDriver();

    virtual CKBOOL GetDesc(CKRasterizerDriverDesc *Desc) const;
    virtual int GetDisplayModeCount() const;
    virtual CKBOOL GetDisplayMode(CKDWORD Index, VxDisplayMode *Mode) const;
    virtual int GetTextureFormatCount() const;
    virtual CKBOOL GetTextureFormat(CKDWORD Index, CKTextureDesc *Desc) const;
    virtual CKBOOL GetNativeCaps(CKRasterizerNativeCapsDesc *Caps) const;

    // A driver MAY support a single context; the second call returns NULL.
    virtual CKRasterizerContext *CreateContext();
    virtual CKBOOL DestroyContext(CKRasterizerContext *Context);

protected:
    void AddContext(CKRasterizerContext *Context);
    void DestroyContexts();

    CKRasterizerBackend m_Backend;
    CKBOOL m_Hardware;
    CKBOOL m_CapsFinal;
    CKRasterizer *m_Owner;
    CKDWORD m_DriverIndex;
    XArray<VxDisplayMode> m_DisplayModes;
    XClassArray<CKTextureDesc> m_TextureFormats;
    CKRasterizerNativeCapsDesc m_NativeCaps;
    XString m_Description;
    XArray<CKRasterizerContext *> m_Contexts;
};

// Optional read-only access for state guards. The arrays expose the exact
// getter values, indexed by state, and stay live for the context lifetime.
// Keep this separate so existing plugins retain their context vtable.
class CKRasterizerStateView {
public:
    virtual const CKDWORD *RenderStateValues() const = 0;
    virtual const CKDWORD *TextureStageValues(int stage) const = 0;

protected:
    ~CKRasterizerStateView() = default;
};

// ===========================================================================
// CKRasterizerContext: the D3D7-shaped device
// ===========================================================================
// Every state setter returns CKBOOL. Any value of a
// valid state type is stored verbatim and returned by the matching getter;
// unsupported values are approximated at draw time and counted in
// CKRenderStats::Diagnostics. Out-of-range state types, stage indices,
// light indices, clip plane indices and matrix types fail, without changing
// state. Draws fail only for invalid handles, invalid parameters or a lost
// device. The engine calls all methods from its render thread.

class CKRasterizerContext {
public:
    explicit CKRasterizerContext(CKRasterizerDriver *Driver = NULL);
    virtual ~CKRasterizerContext();

    // --- Lifecycle ---
    // Window is the SDL_Window* the engine received as WIN_HANDLE; native
    // handle extraction belongs to the concrete rasterizer.
    virtual CKBOOL Create(WIN_HANDLE Window, int PosX, int PosY, int Width, int Height,
                          int Bpp, CKBOOL Fullscreen, int RefreshRate, int Zbpp, int StencilBpp) = 0;
    virtual CKBOOL Resize(int PosX, int PosY, int Width, int Height, CKDWORD Flags) = 0;
    virtual CKBOOL SetOptions(const CKRasterizerOptions *Options) = 0;
    virtual CKBOOL GetDesc(CKRasterizerContextDesc *Desc) const;
    // Concrete implementation capabilities are for tests and diagnostics
    // only; the engine does not branch on them.
    virtual CKBOOL GetCaps(CKRasterizerCapsDesc *Caps) const = 0;
    virtual CKERROR GetDeviceStatus() const = 0;
    virtual CKBOOL BeginShutdown() = 0;
    virtual CKBOOL IsIdle() const = 0;

    // --- Frame ---
    // Order: Clear* -> BeginScene -> draws -> EndScene -> BackToFront.
    // Clear MAY also be called inside the scene (immediate clear of the current
    // target; RectCount == 0 clears the current viewport). BeginOverlayPhase
    // marks the start of native-resolution drawing over the presented scene
    // image; it returns FALSE while a texture is the target.
    virtual CKBOOL Clear(CKDWORD Flags, CKDWORD Color, float Z, CKDWORD Stencil,
                         int RectCount, CKRECT *Rects) = 0;
    virtual CKBOOL BeginScene() = 0;
    virtual CKBOOL EndScene() = 0;
    virtual CKBOOL BeginOverlayPhase() = 0;
    virtual CKBOOL BackToFront(CKBOOL VSync) = 0;

    // --- Fixed-function state ---
    // Every setter has a getter (D3D7 shape) so the engine can save and
    // restore state around its special draws without rasterizer internals.
    virtual CKBOOL SetRenderState(VXRENDERSTATETYPE State, CKDWORD Value) = 0;
    virtual CKBOOL GetRenderState(VXRENDERSTATETYPE State, CKDWORD *Value) = 0;
    // CKRST_TSS_ADDRESS sets ADDRESSU, ADDRESSV and ADDRESW together. For the
    // nine combine states (OP, ARG1, ARG2, AOP, AARG1, AARG2, COLORARG0,
    // ALPHAARG0, RESULTARG0) and STAGEBLEND the value 0 means "not set": the
    // stage is then derived at draw time from TEXTUREMAPBLEND and the bound
    // texture, and a stage without texture is disabled. Setting
    // TEXTUREMAPBLEND resets the nine combine states to 0; setting a non-zero
    // STAGEBLEND stores the derived combine states.
    virtual CKBOOL SetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD Value) = 0;
    virtual CKBOOL GetTextureStageState(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss, CKDWORD *Value) = 0;
    // Clear a contiguous range immediately: no bound texture, identity texture
    // matrix, zero stage states except TEXCOORDINDEX = stage. Combine states
    // become unset. Stages outside the range are unchanged. Invalid ranges
    // fail atomically; [MAX_TEXTURE_STAGES, 0] is a valid empty range.
    virtual CKBOOL ResetTextureStages(int FirstStage, int StageCount) = 0;
    virtual CKBOOL SetTexture(CKDWORD Texture, int Stage) = 0;
    virtual CKBOOL GetTexture(int Stage, CKDWORD *Texture) = 0;
    virtual CKBOOL SetTransformMatrix(VXMATRIX_TYPE Type, const VxMatrix &Mat) = 0;
    virtual CKBOOL GetTransformMatrix(VXMATRIX_TYPE Type, VxMatrix &Mat) = 0;
    virtual CKBOOL SetLight(CKDWORD Index, const CKLightData *Data) = 0;
    virtual CKBOOL EnableLight(CKDWORD Index, CKBOOL Enable) = 0;
    virtual CKBOOL SetMaterial(const CKMaterialData *Data) = 0;
    virtual CKBOOL ApplyMaterial(const CKMaterialRenderState &State) = 0;
    virtual CKBOOL SetViewport(const CKViewportData *Data) = 0;
    virtual CKBOOL SetUserClipPlane(CKDWORD Index, const VxPlane &Plane) = 0;
    virtual CKBOOL GetUserClipPlane(CKDWORD Index, VxPlane &Plane) = 0;
    // Resets every render state and texture stage state to the v1 defaults
    // (CKRSTDefaultRenderStateValue / CKRSTDefaultTextureStageStateValue).
    virtual void InitDefaultRenderStatesValue() = 0;

    // --- Draw ---
    // Indices are 16-bit. All six VXPRIMITIVETYPE topologies are accepted.
    virtual CKBOOL DrawPrimitive(VXPRIMITIVETYPE Type, CKWORD *Indices, int IndexCount,
                                 VxDrawPrimitiveData *Data) = 0;
    virtual CKBOOL DrawPrimitiveVB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD StartVertex,
                                   CKDWORD VertexCount, CKWORD *Indices, int IndexCount) = 0;
    virtual CKBOOL DrawPrimitiveVBIB(VXPRIMITIVETYPE Type, CKDWORD VB, CKDWORD IB,
                                     CKDWORD MinVertexIndex, CKDWORD VertexCount,
                                     CKDWORD StartIndex, int IndexCount) = 0;

    // --- Resources ---
    // Handles are allocated by the rasterizer; 0 is never a valid handle and a
    // deleted handle MAY be reused.
    virtual CKBOOL CreateTexture(const CKTextureDesc *Desc, CKDWORD *OutHandle) = 0;
    // Imports a caller-owned native resource as an ordinary generational
    // texture handle. Desc specifies the native texture dimensions, format and usage; the
    // backend validates every property it can observe. The Context never
    // destroys the external resource, and the caller must keep it alive until
    // the handle has been unbound and deleted. Unsupported backends return
    // FALSE. Failure clears OutTexture and changes no Context state.
    virtual CKBOOL ImportTexture(const CKTextureDesc *Desc,
                                 const CKTextureImportDesc *Import,
                                 CKDWORD *OutTexture);
    // Face selects a cube face, or the Z slice at MipLevel for a volume
    // texture (cast the slice index to CKRST_CUBEFACE); it is zero for 2D.
    virtual CKBOOL LoadTexture(CKDWORD Texture, const VxImageDescEx &Image, int MipLevel,
                               CKRST_CUBEFACE Face, const CKRECT *Region) = 0;
    virtual CKBOOL GetTextureDesc(CKDWORD Texture, CKTextureDesc *Desc) const = 0;
    virtual CKBOOL CreateVertexBuffer(const CKVertexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) = 0;
    virtual CKBOOL GetVertexBufferDesc(CKDWORD VB, CKVertexBufferDesc *Desc) const = 0;
    virtual CKBOOL CreateIndexBuffer(const CKIndexBufferDesc *Desc, const void *Data, CKDWORD *OutHandle) = 0;
    virtual CKBOOL GetIndexBufferDesc(CKDWORD IB, CKIndexBufferDesc *Desc) const = 0;
    virtual void *LockVertexBuffer(CKDWORD VB, CKDWORD StartVertex, CKDWORD VertexCount, CKRST_LOCKFLAGS Flags) = 0;
    virtual CKBOOL UnlockVertexBuffer(CKDWORD VB) = 0;
    virtual void *LockIndexBuffer(CKDWORD IB, CKDWORD StartIndex, CKDWORD IndexCount, CKRST_LOCKFLAGS Flags) = 0;
    virtual CKBOOL UnlockIndexBuffer(CKDWORD IB) = 0;
    virtual CKBOOL DeleteObject(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type) = 0;
    virtual CKBOOL FlushObjects(CKRST_OBJECTMASK TypeMask) = 0;
    virtual CKBOOL SetResourceName(CKRST_HANDLE Handle, CKRST_OBJECTTYPE Type, CKSTRING Name) = 0;

    // --- Targets, readback, copies ---
    // Texture == 0 selects the virtual backbuffer. Only outside a scene.
    virtual CKBOOL SetTargetTexture(CKDWORD Texture, int Width, int Height, CKRST_CUBEFACE Face) = 0;
    // Between frames on the render thread, binds a complete, single-mip,
    // single-sampled 2D render-target and sampler texture whose dimensions
    // equal the Context as the virtual backbuffer. 0 restores the
    // implementation-owned backbuffer. The binding survives temporary
    // SetTargetTexture calls and is automatically removed on resize. A bound
    // texture cannot be deleted. With a custom backbuffer, BackToFront submits
    // the completed image without presenting the window; VSync has no effect.
    // Unsupported backends return FALSE; failure preserves the old binding.
    virtual CKBOOL SetBackBufferTexture(CKDWORD Texture);
    // Captures the contents at this call. Different rectangle sizes use point
    // sampling at destination pixel centers; pixels outside Dst are preserved.
    virtual CKBOOL CopyToTexture(CKDWORD Texture, const VxRect *Src, const VxRect *Dst, CKRST_CUBEFACE Face) = 0;
    // Synchronous, outside a scene; returns the number of bytes written and
    // 0 on failure. The image is at native (window) resolution.
    // Two-call protocol: when Image.Image is NULL the descriptor is filled
    // (size, 32-bit ARGB format) and the required byte count is returned
    // without copying anything.
    virtual int CopyToMemoryBuffer(const CKRECT *Rect, VXBUFFER_TYPE Buffer, VxImageDescEx &Image) = 0;
    virtual int CopyFromMemoryBuffer(const CKRECT *Rect, VXBUFFER_TYPE Buffer, const VxImageDescEx &Image) = 0;
    // Captures the contents at this call, including during a scene. The callback
    // is delivered at a frame boundary after completion, or fails on shutdown.
    virtual CKBOOL RequestReadback(const CKRECT *Rect, VXBUFFER_TYPE Buffer,
                                   CKReadbackCallback Callback, void *User) = 0;

    // Borrowed from the engine context until this rasterizer context is destroyed.
    virtual void SetDiagnosticContext(const CKRenderDiagnosticHandle *context) { m_DiagnosticContext = context; }
    const CKRenderDiagnosticHandle *GetDiagnosticContext() const { return m_DiagnosticContext; }

    // --- Diagnostics ---
    virtual void SetDebugMarker(CKSTRING Name);
    virtual void GetStats(CKRenderStats &Stats) const;

protected:
    void SetContextDesc(WIN_HANDLE Window, int PosX, int PosY, int Width, int Height,
                        int Bpp, CKBOOL Fullscreen, int RefreshRate, int ZBpp, int StencilBpp);
    CKBOOL ResolveResize(int &PosX, int &PosY, int &Width, int &Height, CKDWORD Flags) const;
    void SetContextOptions(const CKRasterizerOptions &Options);

    const CKRenderDiagnosticHandle *m_DiagnosticContext = nullptr;
    CKRasterizerDriver *m_Driver;
    int m_PosX;
    int m_PosY;
    int m_Width;
    int m_Height;
    int m_Bpp;
    int m_ZBpp;
    int m_StencilBpp;
    CKBOOL m_Fullscreen;
    int m_RefreshRate;
    WIN_HANDLE m_Window;
    CKRasterizerOptions m_Options;
    CKBOOL m_Created;
    CKBOOL m_ShuttingDown;
    CKDWORD m_FrameNumber;
    XString m_Marker;
    CKRenderStats m_Stats;
};

// ===========================================================================
// Inline helpers shared by the engine and the rasterizer
// ===========================================================================

// ---------------------------------------------------------------------------
// State type validation
// ---------------------------------------------------------------------------

inline CKBOOL CKRSTIsValidRenderStateType(CKDWORD State)
{
    return State < (CKDWORD)VXRENDERSTATE_MAXSTATE ? TRUE : FALSE;
}

inline CKBOOL CKRSTIsValidTextureStageStateType(CKDWORD Tss)
{
    return Tss >= (CKDWORD)CKRST_TSS_OP && Tss < (CKDWORD)CKRST_TSS_MAXSTATE ? TRUE : FALSE;
}

// Maps a VXMATRIX_TYPE to a dense storage slot in 0..CKRST_MATRIX_SLOT_COUNT-1
// (world matrices first so WORLD and WORLDMATRIX(0) share slot 0), or -1.
inline int CKRSTMatrixSlot(VXMATRIX_TYPE Type)
{
    const CKDWORD t = (CKDWORD)Type;
    if (t == (CKDWORD)VXMATRIX_WORLD)
        return 0;
    if (t >= (CKDWORD)VXMATRIX_WMAT && t < (CKDWORD)VXMATRIX_WMAT + CKRST_MAX_WORLD_MATRICES)
        return (int)(t - (CKDWORD)VXMATRIX_WMAT);
    if (t == (CKDWORD)VXMATRIX_VIEW)
        return CKRST_MAX_WORLD_MATRICES;
    if (t == (CKDWORD)VXMATRIX_PROJECTION)
        return CKRST_MAX_WORLD_MATRICES + 1;
    if (t >= (CKDWORD)VXMATRIX_TEXTURE0 && t < (CKDWORD)VXMATRIX_TEXTURE0 + CKRST_MAX_TEXTURE_STAGES)
        return CKRST_MAX_WORLD_MATRICES + 2 + (int)(t - (CKDWORD)VXMATRIX_TEXTURE0);
    return -1;
}

// ---------------------------------------------------------------------------
// Default state values: original CKRasterizerContext::
// InitDefaultRenderStatesValue. States it does not list default to 0.
// ---------------------------------------------------------------------------

inline CKDWORD CKRSTDefaultRenderStateValue(VXRENDERSTATETYPE State)
{
    switch ((CKDWORD)State) {
    case VXRENDERSTATE_SHADEMODE:        return VXSHADE_GOURAUD;    // 2
    case VXRENDERSTATE_SRCBLEND:         return VXBLEND_ONE;        // 2
    case VXRENDERSTATE_ALPHAFUNC:        return VXCMP_ALWAYS;       // 8
    case VXRENDERSTATE_STENCILFUNC:      return VXCMP_ALWAYS;       // 8
    case VXRENDERSTATE_STENCILMASK:      return 0xFFFFFFFFu;
    case VXRENDERSTATE_STENCILWRITEMASK: return 0xFFFFFFFFu;
    case VXRENDERSTATE_ZENABLE:          return 1;
    case VXRENDERSTATE_FILLMODE:         return VXFILL_SOLID;       // 3
    case VXRENDERSTATE_ZWRITEENABLE:     return 1;
    case VXRENDERSTATE_DESTBLEND:        return VXBLEND_ZERO;       // 1
    case VXRENDERSTATE_BLENDOP:          return VXBLENDOP_ADD;      // 1
    case VXRENDERSTATE_CULLMODE:         return VXCULL_CCW;         // 3
    case VXRENDERSTATE_ZFUNC:            return VXCMP_LESSEQUAL;    // 4
    case VXRENDERSTATE_STENCILFAIL:      return VXSTENCILOP_KEEP;   // 1
    case VXRENDERSTATE_STENCILZFAIL:     return VXSTENCILOP_KEEP;   // 1
    case VXRENDERSTATE_STENCILPASS:      return VXSTENCILOP_KEEP;   // 1
    case VXRENDERSTATE_TEXTUREFACTOR:    return A_MASK;
    case VXRENDERSTATE_CLIPPING:         return 1;
    case VXRENDERSTATE_LIGHTING:         return 1;
    case VXRENDERSTATE_LOCALVIEWER:      return 1;
    case VXRENDERSTATE_NORMALIZENORMALS: return 1;
    case VXRENDERSTATE_COLORWRITEENABLE: return CKRST_COLORWRITE_ALL;
    default:                             return 0;
    }
}

// D3D8 device defaults expressed with Virtools enumerations. Stage 0
// modulates texture and diffuse; every other stage is disabled.
inline CKDWORD CKRSTDefaultTextureStageStateValue(int Stage, CKRST_TEXTURESTAGESTATETYPE Tss)
{
    switch ((CKDWORD)Tss) {
    case CKRST_TSS_OP:            return Stage == 0 ? CKRST_TOP_MODULATE : CKRST_TOP_DISABLE;
    case CKRST_TSS_ARG1:          return CKRST_TA_TEXTURE;
    case CKRST_TSS_ARG2:          return CKRST_TA_CURRENT;
    case CKRST_TSS_AOP:           return Stage == 0 ? CKRST_TOP_SELECTARG1 : CKRST_TOP_DISABLE;
    case CKRST_TSS_AARG1:         return CKRST_TA_TEXTURE;
    case CKRST_TSS_AARG2:         return CKRST_TA_CURRENT;
    case CKRST_TSS_TEXCOORDINDEX: return (CKDWORD)Stage;
    case CKRST_TSS_ADDRESS:       return VXTEXTURE_ADDRESSWRAP;
    case CKRST_TSS_ADDRESSU:      return VXTEXTURE_ADDRESSWRAP;
    case CKRST_TSS_ADDRESSV:      return VXTEXTURE_ADDRESSWRAP;
    case CKRST_TSS_ADDRESW:       return VXTEXTURE_ADDRESSWRAP;
    case CKRST_TSS_MAGFILTER:     return VXTEXTUREFILTER_NEAREST;
    case CKRST_TSS_MINFILTER:     return VXTEXTUREFILTER_NEAREST;
    case CKRST_TSS_MAXANISOTROPY: return 1;
    case CKRST_TSS_COLORARG0:     return CKRST_TA_CURRENT;
    case CKRST_TSS_ALPHAARG0:     return CKRST_TA_CURRENT;
    case CKRST_TSS_RESULTARG0:    return CKRST_TA_CURRENT;
    default:                      return 0;
    }
}

// ---------------------------------------------------------------------------
// Canonical interleaved vertex layout
// ---------------------------------------------------------------------------
// Component order follows the D3D FVF memory layout, with the tween set
// inserted after the normal:
//   position (xyz | xyzw)  weights  blend indices  normal  tween position
//   tween normal  point size  diffuse  specular  texcoord0..n
// Rules:
//   - CKRST_DP_TRANSFORM missing => pre-transformed xyzw position; weights,
//     blend indices, normal and tween data are not part of the layout.
//   - Weight count = index of the highest CKRST_DP_WEIGHTS* bit + 1 (0..5).
//   - CKRST_DP_MATRIXPAL adds one dword of four uint8 indices after weights.
//   - CKRST_DP_LIGHT => normal present. CKRST_DP_TWEEN => tween position,
//     plus tween normal when a normal is present.
//   - Texcoord set count = index of the highest CKRST_DP_STAGES* bit + 1.
//     Dimensions come from TexcoordDims (NULL or 0 entries => 2).
// Returns the stride in bytes. Layout may be NULL.

inline CKDWORD CKRSTGetVertexLayout(CKDWORD VertexFormat, const CKBYTE *TexcoordDims,
                                    CKRSTVertexLayout *Layout)
{
    CKRSTVertexLayout local;
    CKRSTVertexLayout &l = Layout ? *Layout : local;
    l.PositionOffset = l.WeightOffset = l.BlendIndexOffset = l.NormalOffset = -1;
    l.TweenPositionOffset = l.TweenNormalOffset = l.PointSizeOffset = -1;
    l.DiffuseOffset = l.SpecularOffset = -1;
    l.WeightCount = 0;
    l.TexcoordCount = 0;
    for (int i = 0; i < CKRST_MAX_TEXTURE_STAGES; ++i) {
        l.TexcoordOffset[i] = -1;
        l.TexcoordDims[i] = 0;
    }

    const CKBOOL transformed = (VertexFormat & CKRST_DP_TRANSFORM) != 0;
    CKDWORD offset = 0;

    l.PositionOffset = 0;
    l.PositionComponents = transformed ? 3 : 4;
    offset += (CKDWORD)l.PositionComponents * 4;

    if (transformed) {
        CKDWORD weights = 0;
        for (CKDWORD bit = VertexFormat & CKRST_DP_WEIGHTMASK; bit != 0; bit >>= 1)
            ++weights;
        // WEIGHTS1 is bit 20: shift the count back to 1..5.
        if (weights > 20)
            weights -= 20;
        else
            weights = 0;
        if (weights > 5)
            weights = 5;
        if (weights > 0) {
            l.WeightOffset = (int)offset;
            l.WeightCount = (int)weights;
            offset += weights * 4;
            if (VertexFormat & CKRST_DP_MATRIXPAL) {
                l.BlendIndexOffset = (int)offset;
                offset += 4;
            }
        }
        if (VertexFormat & CKRST_DP_LIGHT) {
            l.NormalOffset = (int)offset;
            offset += 12;
        }
        if (VertexFormat & CKRST_DP_TWEEN) {
            l.TweenPositionOffset = (int)offset;
            offset += 12;
            if (VertexFormat & CKRST_DP_LIGHT) {
                l.TweenNormalOffset = (int)offset;
                offset += 12;
            }
        }
    }

    if (VertexFormat & CKRST_DP_PSIZE) {
        l.PointSizeOffset = (int)offset;
        offset += 4;
    }
    if (VertexFormat & CKRST_DP_DIFFUSE) {
        l.DiffuseOffset = (int)offset;
        offset += 4;
    }
    if (VertexFormat & CKRST_DP_SPECULAR) {
        l.SpecularOffset = (int)offset;
        offset += 4;
    }

    int texcoordCount = 0;
    for (CKDWORD bit = CKRST_DP_STAGEFLAGS(VertexFormat); bit != 0; bit >>= 1)
        ++texcoordCount;
    if (texcoordCount > CKRST_MAX_TEXTURE_STAGES)
        texcoordCount = CKRST_MAX_TEXTURE_STAGES;
    l.TexcoordCount = texcoordCount;
    for (int i = 0; i < texcoordCount; ++i) {
        int dims = TexcoordDims ? (int)TexcoordDims[i] : 0;
        if (dims < 1 || dims > CKRST_MAX_TEXCOORD_DIMS)
            dims = 2;
        l.TexcoordOffset[i] = (int)offset;
        l.TexcoordDims[i] = dims;
        offset += (CKDWORD)dims * 4;
    }

    l.Stride = offset;
    return offset;
}

inline CKDWORD CKRSTGetVertexSize(CKDWORD VertexFormat, const CKBYTE *TexcoordDims)
{
    return CKRSTGetVertexLayout(VertexFormat, TexcoordDims, NULL);
}

// ---------------------------------------------------------------------------
// Vertex staging helpers shared by the engine and CKFFPLib
// ---------------------------------------------------------------------------

// Bytes of the position record of a blended vertex as the engine stages it
// for DrawPrimitive: xyz, up to three weights (the pipeline blends three
// matrices at most), and one dword of palette indices with CKRST_DP_MATRIXPAL.
inline CKDWORD CKRSTGetBlendVertexSize(CKDWORD VertexFormat)
{
    CKDWORD weights = 0;
    const CKDWORD weightFlags = VertexFormat & CKRST_DP_WEIGHTMASK;
    if (weightFlags & CKRST_DP_WEIGHTS1) weights = 1;
    if (weightFlags & CKRST_DP_WEIGHTS2) weights = 2;
    if (weightFlags & CKRST_DP_WEIGHTS3) weights = 3;
    if (weightFlags & CKRST_DP_WEIGHTS4) weights = 4;
    if (weightFlags & CKRST_DP_WEIGHTS5) weights = 5;
    if (weights > 3)
        weights = 3;
    CKDWORD size = 12 + weights * 4;
    if (VertexFormat & CKRST_DP_MATRIXPAL)
        size += 4;
    return size;
}

// Texture wrapping (VXRENDERSTATE_WRAPn flags VXWRAP_U / VXWRAP_V) on a
// triangle: moves the u / v of vertices 1 and 2 by whole periods so they lie
// within half a period of vertex 0, which is what the D3D wrap modes did to
// the interpolation.
inline void CKRSTAdjustTriangleWrapTexcoords(float Uv[3][2], CKDWORD WrapMode)
{
    const CKDWORD wrapFlags[2] = {VXWRAP_U, VXWRAP_V};
    for (int component = 0; component < 2; ++component) {
        if ((WrapMode & wrapFlags[component]) == 0)
            continue;
        const float reference = Uv[0][component];
        for (int vertex = 1; vertex < 3; ++vertex) {
            const float offset = floorf(reference - Uv[vertex][component] + 0.5f);
            Uv[vertex][component] += offset;
        }
    }
}

#endif // CKRASTERIZER_H
