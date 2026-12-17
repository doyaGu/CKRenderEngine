#include "CKRenderDiagnosticsContext.h"
#include "CKRenderProfile.h"
#include "CKFixedFunctionPipeline.h"
#include "CKFFUniformState.h"
#include "CKFFShaderABI.h"
#include "CKDebugLogger.h"
#include "CKRenderSettings.h"
#include "CKRenderPerfClock.h"
#include "CKRenderFrameCostStats.h"
#include "CKFFStateResolver.h"
#include "CKVertexLayoutCache.h"
#include "CKRasterizer.h"

#include <math.h>
#include <string.h>

CKFixedFunctionPipeline::CKFixedFunctionPipeline()
    : m_Features(0), m_MaxTextureBindings(0), m_FrameNumber(0), m_ShaderTargetFlags(0),
      m_TextureBinder(m_State, m_ShaderTargetFlags, m_Probes),
      m_UniformEmitter(m_State, m_State.DrawState, m_ShaderTargetFlags, m_Probes),
      m_ObjectUniformRevision(1), m_StaticUniformRevision(1), m_DrawValidationCacheValid(FALSE),
      m_DrawValidationCacheTopology(VX_TRIANGLELIST), m_DrawValidationCacheFormatFlags(0),
      m_DrawValidationCacheActiveTextureCount(0), m_DrawValidationCacheApproximationMask(0),
      m_VertexBufferProgramCacheValid(FALSE), m_VertexBufferProgramCacheDPFlags(0),
      m_VertexBufferProgramCacheFormatFlags(0), m_VertexBufferProgramCacheActiveTextureCount(0),
      m_SoftwareProgramCacheValid(FALSE), m_SoftwareProgramCacheDPFlags(0),
      m_SoftwareProgramCacheFormatFlags(0), m_SoftwareProgramCacheActiveTextureCount(0),
      m_SoftwareProgramCachePointSprite(FALSE), m_LastDrawRejectReason(CKFF_DRAW_REJECT_NONE),
      m_LastDrawApproximationMask(0), m_FrameDrawRejected(FALSE)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    memset(m_DrawRejectCounts, 0, sizeof(m_DrawRejectCounts));
    memset(m_DrawApproximationCounts, 0, sizeof(m_DrawApproximationCounts));
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    const CKRenderFFPStatsConfig &settings = CKRenderDiagnosticsSettings().FFPStats;
    m_Probes.Config.StatsEnabled = settings.Enabled;
    m_Probes.Config.UniformHistEnabled = settings.UniformHistogram;
    m_Probes.Config.StatsInterval = settings.Interval;
#endif
    m_State.Reset();
    memset(&m_Probes.Stats, 0, sizeof(m_Probes.Stats));
    CKFFInitPreparedState(&m_VertexBufferProgramCache.PreparedState);
    CKFFInitProgramContext(&m_VertexBufferProgramCache.ProgramContext, CKFFShaderKey(),
                           CKFFFragmentProgram(), CKFFSamplerLayoutPlan());
    memset(m_SoftwareProgramCacheTexcoordComponentCounts, 0,
           sizeof(m_SoftwareProgramCacheTexcoordComponentCounts));
    CKFFInitPreparedState(&m_SoftwareProgramCache.PreparedState);
    CKFFInitProgramContext(&m_SoftwareProgramCache.ProgramContext, CKFFShaderKey(), CKFFFragmentProgram(),
                           CKFFSamplerLayoutPlan());
}

CKFixedFunctionPipeline::~CKFixedFunctionPipeline()
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    Shutdown();
}

bool CKFixedFunctionPipeline::Init(uint64_t features, CKDWORD maxTextureBindings, CKDWORD shaderTargetFlags)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (Shutdown() != CK_OK)
        return false;
    m_Features = features;
    m_MaxTextureBindings = maxTextureBindings;
    m_ShaderTargetFlags = shaderTargetFlags;
    m_TextureBinder.InvalidateAll();
    m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
    m_LastDrawApproximationMask = 0;
    memset(m_DrawApproximationCounts, 0, sizeof(m_DrawApproximationCounts));
    m_FrameDrawRejected = FALSE;
    memset(m_DrawRejectCounts, 0, sizeof(m_DrawRejectCounts));
    m_ObjectUniformRevision = 1;
    m_StaticUniformRevision = 1;
    m_UniformEmitter.ResetCache();
    m_DrawValidationCacheValid = FALSE;
    if ((features & (CKRST_DEVCAPS_VERTEX_SHADER | CKRST_DEVCAPS_PIXEL_SHADER)) &&
        maxTextureBindings < CKFF_SAMPLER_SLOT_COUNT) {
        Shutdown();
        return false;
    }
    m_State.DrawState.Reset();
    m_TransientGeometry.Clear();
    m_FrameNumber = 0;
    m_State.MarkViewProjectionDirty();
    MarkPreparedProgramDirty();
    return true;
}

CKERROR CKFixedFunctionPipeline::Shutdown()
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    m_TransientGeometry.Clear();
    m_ShaderTargetFlags = 0;
    m_TextureBinder.InvalidateAll();
    m_Features = 0;
    m_MaxTextureBindings = 0;
    return CK_OK;
}

const char *CKFFDrawRejectReasonName(CKFFDrawRejectReason reason)
{
    switch (reason) {
    case CKFF_DRAW_REJECT_INVALID_INPUT:
        return "invalid-input";
    case CKFF_DRAW_REJECT_PREPARE_FAILED:
        return "prepare-failed";
    case CKFF_DRAW_REJECT_PROGRAM_MISSING:
        return "program-missing";
    case CKFF_DRAW_REJECT_TEXTURE_OP:
        return "texture-operation";
    case CKFF_DRAW_REJECT_STATE_VALUE:
        return "state-value";
    case CKFF_DRAW_REJECT_BACKEND_ERROR:
        return "backend-error";
    default:
        return "none";
    }
}

static CKFFDrawRejectReason CKFFProgramPrepareRejectReason(CKFFProgramPrepareStatus status)
{
    switch (status) {
    case CKFF_PROGRAM_PREPARE_PROGRAM_MISSING:
        return CKFF_DRAW_REJECT_PROGRAM_MISSING;
    case CKFF_PROGRAM_PREPARE_INVALID_INPUT:
        return CKFF_DRAW_REJECT_INVALID_INPUT;
    default:
        return CKFF_DRAW_REJECT_NONE;
    }
}

static CKBOOL CKFFValueInRange(CKDWORD value, CKDWORD first, CKDWORD last)
{
    return value >= first && value <= last ? TRUE : FALSE;
}

static CKBOOL CKFFValidTextureArgument(CKDWORD value)
{
    if ((value & ~(CKRST_TA_COMPLEMENT | CKRST_TA_ALPHAREPLICATE | 0x0fu)) != 0)
        return FALSE;
    return (value & 0x0fu) <= CKRST_TA_CONSTANT ? TRUE : FALSE;
}

static CKBOOL CKFFValidDrawStateValues(const CKDrawStateCache &drawState)
{
    if (!CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_FILLMODE), VXFILL_POINT, VXFILL_SOLID) ||
        !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_SHADEMODE), VXSHADE_FLAT,
                          VXSHADE_GOURAUD) ||
        !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_CULLMODE), VXCULL_NONE, VXCULL_CCW)) {
        return FALSE;
    }
    if (drawState.GetRenderState(VXRENDERSTATE_ZENABLE) &&
        !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_ZFUNC), VXCMP_NEVER, VXCMP_ALWAYS)) {
        return FALSE;
    }
    if (drawState.GetRenderState(VXRENDERSTATE_ALPHATESTENABLE) &&
        !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_ALPHAFUNC), VXCMP_NEVER, VXCMP_ALWAYS)) {
        return FALSE;
    }
    if (drawState.GetRenderState(VXRENDERSTATE_ALPHABLENDENABLE) &&
        (!CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_SRCBLEND), VXBLEND_ZERO,
                           VXBLEND_BOTHINVSRCALPHA) ||
         !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_DESTBLEND), VXBLEND_ZERO,
                           VXBLEND_SRCALPHASAT) ||
         !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_BLENDOP), VXBLENDOP_ADD,
                           VXBLENDOP_MAX))) {
        return FALSE;
    }
    if (drawState.GetRenderState(VXRENDERSTATE_FOGENABLE) &&
        (drawState.GetRenderState(VXRENDERSTATE_FOGPIXELMODE) > VXFOG_LINEAR ||
         drawState.GetRenderState(VXRENDERSTATE_FOGVERTEXMODE) > VXFOG_LINEAR)) {
        return FALSE;
    }
    if (drawState.GetRenderState(VXRENDERSTATE_STENCILENABLE)) {
        if (!CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_STENCILFUNC), VXCMP_NEVER,
                              VXCMP_ALWAYS) ||
            !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_STENCILFAIL), VXSTENCILOP_KEEP,
                              VXSTENCILOP_DECR) ||
            !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_STENCILZFAIL), VXSTENCILOP_KEEP,
                              VXSTENCILOP_DECR) ||
            !CKFFValueInRange(drawState.GetRenderState(VXRENDERSTATE_STENCILPASS), VXSTENCILOP_KEEP,
                              VXSTENCILOP_DECR)) {
            return FALSE;
        }
    }
    for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
        if ((drawState.GetRenderState((VXRENDERSTATETYPE)(VXRENDERSTATE_WRAP0 + stage)) & ~VXWRAP_MASK) !=
            0) {
            return FALSE;
        }
    }
    return TRUE;
}

static CKBOOL CKFFValidTextureStageValues(const CKDWORD *stageState)
{
    if (!stageState)
        return FALSE;
    const CKDWORD transformFlags = stageState[CKRST_TSS_TEXTURETRANSFORMFLAGS];
    if ((transformFlags & ~(0xffu | CKRST_TTF_PROJECTED)) != 0 ||
        (transformFlags & 0xffu) > CKRST_TTF_COUNT4) {
        return FALSE;
    }
    const CKDWORD texcoordIndex = CKFFTexcoordIndex(stageState[CKRST_TSS_TEXCOORDINDEX]);
    const CKDWORD texgen = CKFFTexcoordGeneration(stageState[CKRST_TSS_TEXCOORDINDEX]);
    if (texcoordIndex >= CKFF_MAX_TEXTURE_STAGES || texgen > CKFF_TEXGEN_SPHEREMAP)
        return FALSE;

    const CKDWORD addressStates[4] = {stageState[CKRST_TSS_ADDRESS], stageState[CKRST_TSS_ADDRESSU],
                                      stageState[CKRST_TSS_ADDRESSV], stageState[CKRST_TSS_ADDRESW]};
    for (int i = 0; i < 4; ++i) {
        if (addressStates[i] != 0 &&
            !CKFFValueInRange(addressStates[i], VXTEXTURE_ADDRESSWRAP, VXTEXTURE_ADDRESSMIRRORONCE)) {
            return FALSE;
        }
    }
    const CKDWORD filters[2] = {stageState[CKRST_TSS_MINFILTER], stageState[CKRST_TSS_MAGFILTER]};
    for (int i = 0; i < 2; ++i) {
        if (filters[i] != 0 &&
            !CKFFValueInRange(filters[i], VXTEXTUREFILTER_NEAREST, VXTEXTUREFILTER_ANISOTROPIC)) {
            return FALSE;
        }
    }
    const CKDWORD compareFunc = stageState[CKRST_TSS_COMPAREFUNC];
    return compareFunc == CKRST_COMPARE_NONE || CKFFValueInRange(compareFunc, VXCMP_NEVER, VXCMP_ALWAYS);
}

static float CKFFResolveConstantPointSize(const CKDrawStateCache &drawState)
{
    return CKTransientGeometry::ComputePointSpriteSizeForDistance(
        CKFFReadFloatRenderState(drawState, VXRENDERSTATE_POINTSIZE, 1.0f),
        CKFFReadFloatRenderState(drawState, VXRENDERSTATE_POINTSIZE_MIN, 1.0f),
        CKFFReadFloatRenderState(drawState, VXRENDERSTATE_POINTSIZE_MAX, 64.0f), FALSE, 1.0f, 0.0f, 0.0f,
        0.0f);
}

static bool CKFFUsesLineRasterization(VXPRIMITIVETYPE topology, const CKDrawStateCache &drawState)
{
    if (topology == VX_LINELIST || topology == VX_LINESTRIP)
        return true;
    return (topology == VX_TRIANGLELIST || topology == VX_TRIANGLESTRIP || topology == VX_TRIANGLEFAN) &&
           drawState.GetRenderState(VXRENDERSTATE_FILLMODE) == VXFILL_WIREFRAME;
}

static bool CKFFUsesEdgeAntialiasedLines(VXPRIMITIVETYPE topology, const CKDrawStateCache &drawState)
{
    // D3D8 defines EDGEANTIALIAS only for explicit line primitives. Drawing
    // triangles or points with the state enabled is explicitly undefined.
    return (topology == VX_LINELIST || topology == VX_LINESTRIP) &&
           drawState.GetRenderState(VXRENDERSTATE_EDGEANTIALIAS) != 0;
}

static bool CKFFUsesPolygonDepthBias(VXPRIMITIVETYPE topology)
{
    return topology == VX_TRIANGLELIST || topology == VX_TRIANGLESTRIP || topology == VX_TRIANGLEFAN;
}

static bool CKFFLinePatternSuppressesDraw(VXPRIMITIVETYPE topology, const CKDrawStateCache &drawState)
{
    const CKDWORD packed = drawState.GetRenderState(VXRENDERSTATE_LINEPATTERN);
    // D3DLINEPATTERN packs wRepeatFactor in the low word and wLinePattern
    // in the high word. A zero DWORD is the disabled/default state.
    return packed != 0 && (packed >> 16) == 0 && CKFFUsesLineRasterization(topology, drawState);
}

static bool CKFFUsesPatternedLines(VXPRIMITIVETYPE topology, const CKDrawStateCache &drawState)
{
    if (!CKFFUsesLineRasterization(topology, drawState))
        return false;
    const CKDWORD packed = drawState.GetRenderState(VXRENDERSTATE_LINEPATTERN);
    const CKDWORD pattern = packed >> 16;
    return packed != 0 && pattern != 0 && pattern != 0xffffu;
}

const char *CKFFDrawApproximationName(CKRST_DIAGNOSTIC code)
{
    switch (code) {
    case CKRST_DIAG_APPROX_FILLMODE_POINT:
        return "fillmode-point";
    case CKRST_DIAG_APPROX_STENCIL_WRITE_MASK:
        return "stencil-write-mask";
    case CKRST_DIAG_IGNORE_WRAP:
        return "texture-wrap";
    case CKRST_DIAG_IGNORE_CLIPPING_OFF:
        return "clipping-off";
    case CKRST_DIAG_APPROX_VERTEX_BLEND_PALETTE:
        return "vertex-blend-palette";
    case CKRST_DIAG_APPROX_VERTEX_BLEND_WEIGHTS:
        return "vertex-blend-weights";
    case CKRST_DIAG_APPROX_VERTEX_BLEND_TWEEN:
        return "vertex-tween-streams";
    case CKRST_DIAG_APPROX_POINT_SIZE:
        return "point-size";
    case CKRST_DIAG_APPROX_ZBIAS:
        return "z-bias";
    case CKRST_DIAG_IGNORE_ANTIALIAS:
        return "edge-antialias";
    case CKRST_DIAG_IGNORE_DITHER:
        return "dither";
    case CKRST_DIAG_IGNORE_LINEPATTERN:
        return "line-pattern";
    case CKRST_DIAG_IGNORE_TEXTUREPERSPECTIVE_OFF:
        return "texture-perspective-off";
    case CKRST_DIAG_IGNORE_SOFTWAREVPROCESSING:
        return "software-vertex-processing";
    case CKRST_DIAG_APPROX_TEXTURE_OP:
        return "texture-operation";
    case CKRST_DIAG_APPROX_ALPHA_BUMP_OP:
        return "alpha-bump-op";
    case CKRST_DIAG_APPROX_BUMP_TEXTURE_FLAGS:
        return "bump-texture-format";
    case CKRST_DIAG_APPROX_MIRROR_ONCE:
        return "mirror-once";
    case CKRST_DIAG_APPROX_BORDER_COLOR:
        return "border-color-palette";
    case CKRST_DIAG_IGNORE_SAMPLER_LOD:
        return "sampler-lod-control";
    case CKRST_DIAG_APPROX_ANISOTROPY:
        return "anisotropy-level";
    case CKRST_DIAG_IGNORE_COMPAREFUNC:
        return "depth-compare";
    case CKRST_DIAG_APPROX_STAGEBLEND:
        return "stage-blend";
    case CKRST_DIAG_APPROX_COMPAREFUNC_FILTER:
        return "filtered-depth-compare";
    case CKRST_DIAG_APPROX_SAMPLER_SLOTS:
        return "sampler-slots";
    default:
        return "none";
    }
}

void CKFixedFunctionPipeline::RecordDrawApproximation(CKRST_DIAGNOSTIC code)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if ((CKDWORD)code >= CKRST_DIAG_COUNT)
        return;
    const uint64_t bit = 1ull << (CKDWORD)code;
    if ((m_LastDrawApproximationMask & bit) != 0)
        return; // counted once per draw
    m_LastDrawApproximationMask |= bit;
    CKDWORD &count = m_DrawApproximationCounts[code];
    ++count;
    if (count == 1) {
        CK_LOG_FMT("FFPApprox", "draw approximated: %s code=%u", CKFFDrawApproximationName(code),
                   (unsigned)code);
    }
}

void CKFixedFunctionPipeline::ResolveStencilWrite(CKDWORD *effectiveWriteMask) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    *effectiveWriteMask = m_State.DrawState.GetRenderState(VXRENDERSTATE_STENCILWRITEMASK) & 0xffu;
}

static CKDWORD CKFFFormatTexcoordCount(CKDWORD formatFlags)
{
    CKDWORD mask = (formatFlags >> 4) & 0xffu;
    CKDWORD count = 0;
    while (mask != 0) {
        ++count;
        mask >>= 1;
    }
    return count;
}

CKBOOL CKFixedFunctionPipeline::RecordDrawReject(CKFFDrawRejectReason reason)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    m_LastDrawRejectReason = reason;
    m_FrameDrawRejected = TRUE;
    if (reason > CKFF_DRAW_REJECT_NONE && reason < CKFF_DRAW_REJECT_COUNT) {
        CKDWORD &count = m_DrawRejectCounts[reason];
        ++count;
        if (count == 1) {
            CK_LOG_FMT("FFPReject", "draw rejected: reason=%s code=%u", CKFFDrawRejectReasonName(reason),
                       (unsigned)reason);
        }
    }
    return FALSE;
}

CKBOOL CKFixedFunctionPipeline::ValidateDrawState(VXPRIMITIVETYPE topology, CKDWORD formatFlags,
                                                  CKDWORD activeTextureCount)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (m_DrawValidationCacheValid && m_DrawValidationCacheTopology == topology &&
        m_DrawValidationCacheFormatFlags == formatFlags &&
        m_DrawValidationCacheActiveTextureCount == activeTextureCount) {
        uint64_t approximationMask = m_DrawValidationCacheApproximationMask;
        for (unsigned i = 0; approximationMask != 0 && i < CKRST_DIAG_COUNT; ++i, approximationMask >>= 1) {
            if ((approximationMask & 1ull) != 0)
                RecordDrawApproximation((CKRST_DIAGNOSTIC)i);
        }
        return TRUE;
    }

    if (!CKFFValidDrawStateValues(m_State.DrawState) ||
        (m_State.DrawState.GetColorWriteMask() & ~CKRST_STATE_WRITE_RGBA) != 0) {
        return RecordDrawReject(CKFF_DRAW_REJECT_STATE_VALUE);
    }

    const CKFFVertexBlendState vertexBlend = CKFFResolveVertexBlendState(
        m_State.DrawState.GetRenderState(VXRENDERSTATE_VERTEXBLEND),
        m_State.DrawState.GetRenderState(VXRENDERSTATE_INDEXVBLENDENABLE) != 0, formatFlags);
    if (!vertexBlend.Supported) {
        switch (vertexBlend.UnsupportedReason) {
        case CKFF_VERTEX_BLEND_UNSUPPORTED_INVALID_MODE:
            return RecordDrawReject(CKFF_DRAW_REJECT_STATE_VALUE);
        case CKFF_VERTEX_BLEND_UNSUPPORTED_POSITIONT:
            break; // D3D ignores vertex blending for pre-transformed vertices
        case CKFF_VERTEX_BLEND_UNSUPPORTED_MISSING_TWEEN_POSITION:
            return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
        default:
            return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
        }
    }
    if (activeTextureCount > CKFF_MAX_TEXTURE_STAGES)
        activeTextureCount = CKFF_MAX_TEXTURE_STAGES;
    CKDWORD previousColorOp = 0;
    CKDWORD previousAlphaOp = 0;
    for (CKDWORD stage = 0; stage < activeTextureCount; ++stage) {
        const uint64_t stateSetMask = m_State.StageStateSetMasks[stage];
        const CKBOOL textureBound = m_State.TextureHandles[stage] != 0;
        const CKDWORD colorOp = CKFFResolveStageColorOp(m_State.StageStates[stage], TRUE, textureBound);
        if (colorOp == CKRST_TOP_DISABLE)
            break;
        const CKDWORD alphaOp = CKFFResolveStageAlphaOp(m_State.StageStates[stage], TRUE, textureBound);
        if ((stateSetMask & (1ull << CKRST_TSS_STAGEBLEND)) != 0) {
            CKDWORD ignoredOp = 0;
            CKDWORD ignoredArg1 = 0;
            CKDWORD ignoredArg2 = 0;
            CKDWORD ignoredAlphaOp = 0;
            CKDWORD ignoredAlphaArg1 = 0;
            CKDWORD ignoredAlphaArg2 = 0;
            if (!CKFFStageBlendToTextureOps(m_State.StageStates[stage][CKRST_TSS_STAGEBLEND], ignoredOp,
                                            ignoredArg1, ignoredArg2, ignoredAlphaOp, ignoredAlphaArg1,
                                            ignoredAlphaArg2))
                return RecordDrawReject(CKFF_DRAW_REJECT_STATE_VALUE);
        }
        // Unknown operation values are invalid parameters, not approximations.
        if (CKFFClassifyTextureOpCoverage(colorOp) != CKFF_COVERAGE_EXACT)
            return RecordDrawReject(CKFF_DRAW_REJECT_TEXTURE_OP);
        const CKBOOL alphaBumpOp =
            alphaOp == CKRST_TOP_BUMPENVMAP || alphaOp == CKRST_TOP_BUMPENVMAPLUMINANCE;
        if (alphaBumpOp || CKFFClassifyTextureOpCoverage(alphaOp) != CKFF_COVERAGE_EXACT) {
            // Bump operations are defined only for the color channel.
            return RecordDrawReject(CKFF_DRAW_REJECT_TEXTURE_OP);
        }
        if (((colorOp == CKRST_TOP_BUMPENVMAP || colorOp == CKRST_TOP_BUMPENVMAPLUMINANCE) &&
             (m_State.TextureFlags[stage] & CKRST_TEXTURE_BUMPDUDV) == 0) ||
            (colorOp == CKRST_TOP_BUMPENVMAPLUMINANCE &&
             (m_State.TextureFlags[stage] & CKRST_TEXTURE_BUMPLUMINANCE) == 0)) {
            // A color texture has no signed DuDv data, and a DuDv-only texture
            // has no luminance channel. Neither can implement the selected op.
            return RecordDrawReject(CKFF_DRAW_REJECT_TEXTURE_OP);
        }
        CKFFShaderKeyFSStage shaderStage = {};
        shaderStage.ColorOp = colorOp;
        shaderStage.ColorArg0 = CKFFResolveStageColorArg0(m_State.StageStates[stage], stateSetMask);
        shaderStage.ColorArg1 =
            CKFFResolveStageColorArg1(m_State.StageStates[stage], textureBound, stateSetMask);
        shaderStage.ColorArg2 = CKFFResolveStageColorArg2(m_State.StageStates[stage], stateSetMask);
        shaderStage.AlphaOp = alphaOp;
        shaderStage.AlphaArg0 = CKFFResolveStageAlphaArg0(m_State.StageStates[stage], stateSetMask);
        shaderStage.AlphaArg1 =
            CKFFResolveStageAlphaArg1(m_State.StageStates[stage], textureBound, stateSetMask);
        shaderStage.AlphaArg2 = CKFFResolveStageAlphaArg2(m_State.StageStates[stage], stateSetMask);
        const CKDWORD resultArg = CKFFResolveStageResultArg(m_State.StageStates[stage], stateSetMask);
        if (!CKFFValidTextureArgument(shaderStage.ColorArg0) ||
            !CKFFValidTextureArgument(shaderStage.ColorArg1) ||
            !CKFFValidTextureArgument(shaderStage.ColorArg2) ||
            !CKFFValidTextureArgument(shaderStage.AlphaArg0) ||
            !CKFFValidTextureArgument(shaderStage.AlphaArg1) ||
            !CKFFValidTextureArgument(shaderStage.AlphaArg2) ||
            (resultArg != CKRST_TA_CURRENT && resultArg != CKRST_TA_TEMP)) {
            return RecordDrawReject(CKFF_DRAW_REJECT_STATE_VALUE);
        }
        const CKBOOL samplesTexture =
            textureBound && CKFFShaderKeyStageUsesTexture(shaderStage, previousColorOp, previousAlphaOp);
        if (samplesTexture && !CKFFValidTextureStageValues(m_State.StageStates[stage]))
            return RecordDrawReject(CKFF_DRAW_REJECT_STATE_VALUE);
        previousColorOp = colorOp;
        previousAlphaOp = shaderStage.AlphaOp;
    }
    m_DrawValidationCacheTopology = topology;
    m_DrawValidationCacheFormatFlags = formatFlags;
    m_DrawValidationCacheActiveTextureCount = activeTextureCount;
    m_DrawValidationCacheApproximationMask = m_LastDrawApproximationMask;
    m_DrawValidationCacheValid = TRUE;
    return TRUE;
}

CKBOOL CKFixedFunctionPipeline::NeedsVertexBufferWrap(CKDWORD texcoordCount) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    for (CKDWORD stage = 0; stage < texcoordCount && stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
        if ((m_State.DrawState.GetRenderState((VXRENDERSTATETYPE)(VXRENDERSTATE_WRAP0 + stage)) &
             VXWRAP_MASK) != 0)
            return TRUE;
    }
    return FALSE;
}

// Native points are one pixel; other sizes are expanded into quads.
CKBOOL CKFixedFunctionPipeline::NeedsVertexBufferPointExpansion(CKDWORD dpFlags) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    return m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSPRITEENABLE) ||
           m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSCALEENABLE) ||
           (dpFlags & CKRST_DP_PSIZE) != 0 || CKFFResolveConstantPointSize(m_State.DrawState) != 1.0f;
}

CKBOOL CKFixedFunctionPipeline::NeedsVertexBufferPointFillExpansion(VXPRIMITIVETYPE type,
                                                                    CKDWORD dpFlags) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (m_State.DrawState.GetRenderState(VXRENDERSTATE_FILLMODE) != VXFILL_POINT)
        return FALSE;
    if (type != VX_TRIANGLELIST && type != VX_TRIANGLESTRIP && type != VX_TRIANGLEFAN)
        return FALSE;
    return type != VX_TRIANGLELIST ||
           m_State.DrawState.GetRenderState(VXRENDERSTATE_CULLMODE) != VXCULL_NONE ||
           CKFFResolveConstantPointSize(m_State.DrawState) != 1.0f ||
           m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSCALEENABLE) ||
           m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSPRITEENABLE) ||
           (dpFlags & CKRST_DP_PSIZE) != 0;
}

CKBOOL CKFixedFunctionPipeline::NeedsVertexBufferLinePattern(VXPRIMITIVETYPE type) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    return CKFFUsesPatternedLines(type, m_State.DrawState) ? TRUE : FALSE;
}

CKBOOL CKFixedFunctionPipeline::NeedsVertexBufferEdgeAntialias(VXPRIMITIVETYPE type) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    return CKFFUsesEdgeAntialiasedLines(type, m_State.DrawState) ? TRUE : FALSE;
}

CKBOOL CKFixedFunctionPipeline::ValidateVertexBlendWeights(CKDWORD dpFlags, CKDWORD formatFlags)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    const CKFFVertexBlendState vertexBlend = CKFFResolveVertexBlendState(
        m_State.DrawState.GetRenderState(VXRENDERSTATE_VERTEXBLEND),
        m_State.DrawState.GetRenderState(VXRENDERSTATE_INDEXVBLENDENABLE) != 0, formatFlags);
    if (vertexBlend.Mode == CKFF_VERTEX_BLEND_NORMAL &&
        CKFFVertexLayout::DPFlagsToBlendWeightCount(dpFlags) < vertexBlend.Count)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
    return TRUE;
}

CKBOOL CKFixedFunctionPipeline::NeedsVertexBufferBlendValidation(CKDWORD formatFlags) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    const CKFFVertexBlendState vertexBlend = CKFFResolveVertexBlendState(
        m_State.DrawState.GetRenderState(VXRENDERSTATE_VERTEXBLEND),
        m_State.DrawState.GetRenderState(VXRENDERSTATE_INDEXVBLENDENABLE) != 0, formatFlags);
    return vertexBlend.Mode == CKFF_VERTEX_BLEND_NORMAL && vertexBlend.Indexed;
}

CKBOOL CKFixedFunctionPipeline::ValidateVertexBlendIndices(const VxDrawPrimitiveData *data,
                                                           CKDWORD formatFlags, const CKWORD *drawIndices,
                                                           int drawIndexCount)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    const CKFFVertexBlendState vertexBlend = CKFFResolveVertexBlendState(
        m_State.DrawState.GetRenderState(VXRENDERSTATE_VERTEXBLEND),
        m_State.DrawState.GetRenderState(VXRENDERSTATE_INDEXVBLENDENABLE) != 0, formatFlags);
    if (!vertexBlend.Supported || !vertexBlend.Indexed || vertexBlend.Mode != CKFF_VERTEX_BLEND_NORMAL) {
        return TRUE;
    }
    if (!data || !data->PositionPtr || data->VertexCount <= 0)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
    if (drawIndices && drawIndexCount <= 0)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);

    const CKDWORD indexOffset = CKFFVertexLayout::DPFlagsToBlendIndexOffset(data->Flags);
    if (data->PositionStride < indexOffset + sizeof(CKDWORD))
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);

    // The public device advertises four matrices. Validate only vertices used
    // by this draw so unused buffer contents cannot invalidate it.
    const CKDWORD usedIndexCount = vertexBlend.Count + 1;
    const int vertexCount = drawIndices ? drawIndexCount : data->VertexCount;
    for (int i = 0; i < vertexCount; ++i) {
        const CKDWORD vertex = drawIndices ? drawIndices[i] : (CKDWORD)i;
        if (vertex >= (CKDWORD)data->VertexCount)
            return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
        CKDWORD packedIndices = 0;
        const CKBYTE *src = (const CKBYTE *)data->PositionPtr + vertex * data->PositionStride + indexOffset;
        memcpy(&packedIndices, src, sizeof(packedIndices));
        for (CKDWORD slot = 0; slot < usedIndexCount; ++slot) {
            if (((packedIndices >> (slot * 8)) & 0xffu) >= CKFF_VERTEX_BLEND_MATRIX_COUNT) {
                return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
            }
        }
    }
    return TRUE;
}

// ============================================================================
// State tracking
// ============================================================================

void CKFixedFunctionPipeline::MarkPreparedProgramDirty()
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    m_VertexBufferProgramCacheValid = FALSE;
    m_SoftwareProgramCacheValid = FALSE;
}

void CKFixedFunctionPipeline::OnFixedFunctionStateChanged(CKDWORD changeMask)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (changeMask & CKFF_CHANGE_DRAW_VALIDATION)
        m_DrawValidationCacheValid = FALSE;
    if (changeMask & CKFF_CHANGE_OBJECT_UNIFORM) {
        ++m_ObjectUniformRevision;
        if (m_ObjectUniformRevision == 0) {
            m_ObjectUniformRevision = 1;
            m_UniformEmitter.ResetCache();
        }
    }
    if (changeMask & CKFF_CHANGE_STATIC_UNIFORM) {
        ++m_StaticUniformRevision;
        if (m_StaticUniformRevision == 0) {
            m_StaticUniformRevision = 1;
            m_UniformEmitter.ResetCache();
        }
    }
    if (changeMask & CKFF_CHANGE_PROGRAM)
        MarkPreparedProgramDirty();
}

void CKFixedFunctionPipeline::RestoreState(const CKFFStateStore &state)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    m_State = state;
    m_TextureBinder.InvalidateAll();
    OnFixedFunctionStateChanged(CKFF_CHANGE_PROGRAM | CKFF_CHANGE_OBJECT_UNIFORM |
                                CKFF_CHANGE_STATIC_UNIFORM);
}

uint64_t CKFixedFunctionPipeline::GetConstantRevision(CKDWORD block) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    return block < CKFF_CONSTANT_SLOT_COUNT ? m_Constants[block].Change : 0;
}

CKBOOL CKFixedFunctionPipeline::BuildCurrentTextureBindingSet(const CKFFTextureBindingSet **bindingSet,
                                                              CKDWORD activeTextureCount,
                                                              const CKFFSamplerLayoutPlan &layoutPlan)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (!bindingSet)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
    *bindingSet = &m_TextureBinder.ResolveBindingSet(activeTextureCount, layoutPlan);
    return TRUE;
}

void CKFixedFunctionPipeline::BeginDebugFrame()
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    m_FrameDrawRejected = FALSE;
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    m_DebugState.BeginFrame();
    LogAndResetFrameStats();
#endif
}

// ============================================================================
// Drawing
// ============================================================================

CKFFProgramPrepareStatus CKFixedFunctionPipeline::PrepareProgram(
    CKFFProgramPreparation *preparation, CKDWORD dpFlags, CKDWORD activeTextureCount, CKDWORD formatFlags,
    const CKBYTE *texcoordComponentCounts, CKBOOL pointSprite)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    CKRE_PROFILE_SCOPE("CKRE.FFP.PrepareProgram");
    if (!preparation)
        return CKFF_PROGRAM_PREPARE_INVALID_INPUT;

    {
        CKFF_SCOPE_TIME(m_Probes, StateUs);
        CKFFStateResolver::BuildPreparedState(m_State, m_State.DrawState, &preparation->PreparedState,
                                              dpFlags, activeTextureCount, formatFlags,
                                              texcoordComponentCounts, pointSprite);
    }

    const auto &state = preparation->PreparedState;
    auto &context = preparation->ProgramContext;
    context.ShaderKey.VS = CKFFShaderKeyVS(state.StateDesc.VS);
    unsigned index = 0;
    for (; index < m_FragmentCount; ++index) {
        const auto &entry = m_Fragments[index];
        if (entry.TextureBoundMask == state.TextureBoundMask && entry.State == state.StateDesc.FS)
            break;
    }
    if (index == m_FragmentCount) {
        index = m_NextFragment;
        m_NextFragment = (m_NextFragment + 1) % FragmentEntryCount;
        if (m_FragmentCount < FragmentEntryCount)
            ++m_FragmentCount;
        auto &entry = m_Fragments[index];
        entry.State = state.StateDesc.FS;
        entry.TextureBoundMask = state.TextureBoundMask;
        entry.Key = CKFFBuildShaderKeyFS(entry.State, entry.TextureBoundMask);
        entry.Layout = CKFFBuildSamplerLayoutPlan(entry.Key);
        entry.Program = CKFFBuildFragmentProgram(entry.Key, entry.Layout);
    }
    const auto &entry = m_Fragments[index];
    context.ShaderKey.FS = entry.Key;
    context.SamplerLayoutPlan = entry.Layout;
    context.FragmentProgram = entry.Program;
    return CKFF_PROGRAM_PREPARE_OK;
}

CKFFProgramPrepareStatus CKFixedFunctionPipeline::PrepareVertexBufferProgram(
    const CKFFProgramPreparation **preparation, CKDWORD dpFlags, CKDWORD formatFlags,
    CKDWORD activeTextureCount)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (!preparation)
        return CKFF_PROGRAM_PREPARE_INVALID_INPUT;
    *preparation = NULL;

    if (m_VertexBufferProgramCacheValid && m_VertexBufferProgramCacheDPFlags == dpFlags &&
        m_VertexBufferProgramCacheFormatFlags == formatFlags &&
        m_VertexBufferProgramCacheActiveTextureCount == activeTextureCount) {
        *preparation = &m_VertexBufferProgramCache;
        return CKFF_PROGRAM_PREPARE_OK;
    }

    m_VertexBufferProgramCacheValid = FALSE;
    const CKFFProgramPrepareStatus status =
        PrepareProgram(&m_VertexBufferProgramCache, dpFlags, activeTextureCount, formatFlags);
    if (status == CKFF_PROGRAM_PREPARE_OK) {
        m_VertexBufferProgramCacheDPFlags = dpFlags;
        m_VertexBufferProgramCacheFormatFlags = formatFlags;
        m_VertexBufferProgramCacheActiveTextureCount = activeTextureCount;
        m_VertexBufferProgramCacheValid = TRUE;
        *preparation = &m_VertexBufferProgramCache;
    }
    return status;
}

CKFFProgramPrepareStatus CKFixedFunctionPipeline::PrepareSoftwareProgram(
    const CKFFProgramPreparation **preparation, CKDWORD dpFlags, CKDWORD activeTextureCount,
    CKDWORD formatFlags, const CKBYTE *texcoordComponentCounts, CKBOOL pointSprite)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (!preparation || !texcoordComponentCounts)
        return CKFF_PROGRAM_PREPARE_INVALID_INPUT;
    *preparation = NULL;

    if (m_SoftwareProgramCacheValid && m_SoftwareProgramCacheDPFlags == dpFlags &&
        m_SoftwareProgramCacheFormatFlags == formatFlags &&
        m_SoftwareProgramCacheActiveTextureCount == activeTextureCount &&
        m_SoftwareProgramCachePointSprite == pointSprite &&
        memcmp(m_SoftwareProgramCacheTexcoordComponentCounts, texcoordComponentCounts,
               sizeof(m_SoftwareProgramCacheTexcoordComponentCounts)) == 0) {
        *preparation = &m_SoftwareProgramCache;
        return CKFF_PROGRAM_PREPARE_OK;
    }

    m_SoftwareProgramCacheValid = FALSE;
    const CKFFProgramPrepareStatus status =
        PrepareProgram(&m_SoftwareProgramCache, dpFlags, activeTextureCount, formatFlags,
                       texcoordComponentCounts, pointSprite);
    if (status == CKFF_PROGRAM_PREPARE_OK) {
        m_SoftwareProgramCacheDPFlags = dpFlags;
        m_SoftwareProgramCacheFormatFlags = formatFlags;
        m_SoftwareProgramCacheActiveTextureCount = activeTextureCount;
        m_SoftwareProgramCachePointSprite = pointSprite;
        memcpy(m_SoftwareProgramCacheTexcoordComponentCounts, texcoordComponentCounts,
               sizeof(m_SoftwareProgramCacheTexcoordComponentCounts));
        m_SoftwareProgramCacheValid = TRUE;
        *preparation = &m_SoftwareProgramCache;
    }
    return status;
}

CKBOOL CKFixedFunctionPipeline::PreparePrimitive(VXPRIMITIVETYPE type, CKWORD *indices, int indexCount,
                                                 VxDrawPrimitiveData *data)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    CKRE_PROFILE_SCOPE("CKRE.FFP.DrawPrimitive");
    BeginDrawDiagnostics();
    if (!data || data->VertexCount <= 0)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
    CKFF_PROBE(m_Probes, OnSoftwareDraw());

    const CKDWORD formatFlags = CKFFVertexLayout::DrawPrimitiveDataToFormatFlags(data);
    const CKBOOL pointFill =
        (type == VX_TRIANGLELIST || type == VX_TRIANGLESTRIP || type == VX_TRIANGLEFAN) &&
        m_State.DrawState.GetRenderState(VXRENDERSTATE_FILLMODE) == VXFILL_POINT;
    const CKBOOL pointFillExpansion =
        pointFill && (CKFFResolveConstantPointSize(m_State.DrawState) != 1.0f ||
                      m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSCALEENABLE) ||
                      m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSPRITEENABLE) ||
                      (data->Flags & CKRST_DP_PSIZE) != 0);
    const CKBOOL pointSprites = (type == VX_POINTLIST || pointFillExpansion) &&
                                m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSPRITEENABLE) != 0;
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    const bool debugLogging = m_DebugState.AnyLoggingEnabled();
    const int debugDrawSerial = debugLogging ? m_DebugState.NextDrawSerial() : -1;
    if (debugLogging) {
        CKFFDrawDebugInfo debugInfo = {};
        debugInfo.Type = type;
        debugInfo.Indices = indices;
        debugInfo.IndexCount = indexCount;
        debugInfo.Data = data;
        debugInfo.FormatFlags = formatFlags;
        debugInfo.DrawSerial = debugDrawSerial;
        debugInfo.World = &m_State.World;
        debugInfo.ViewMatrix = &m_State.View;
        debugInfo.Projection = &m_State.Projection;
        debugInfo.Viewport = m_State.Viewport;
        m_DebugState.LogDrawPrimitiveHeader(debugInfo);
    }
#endif

    const CKDWORD activeTextureCount =
        (CKDWORD)CKFFResolveActiveTextureStageCount(m_State.TextureHandles, m_State.StageStates);
    if (!ValidateDrawState(type, formatFlags, activeTextureCount))
        return FALSE;
    if (!ValidateVertexBlendWeights(data->Flags, formatFlags))
        return FALSE;
    if (!ValidateVertexBlendIndices(data, formatFlags, indices, indexCount))
        return FALSE;

    // Prepare transient geometry
    CKDWORD wrapModes[CKFF_MAX_TEXTURE_STAGES];
    CKBOOL wrapsTexcoords = FALSE;
    for (int stage = 0; stage < CKFF_MAX_TEXTURE_STAGES; ++stage) {
        wrapModes[stage] =
            m_State.DrawState.GetRenderState((VXRENDERSTATETYPE)(VXRENDERSTATE_WRAP0 + stage));
        if ((formatFlags & CKFF_VF_TEXCOORD(stage)) == 0)
            continue;
        const void *texcoord = stage == 0 ? data->TexCoordPtr : data->TexCoordPtrs[stage - 1];
        if ((wrapModes[stage] & VXWRAP_MASK) != 0 && texcoord)
            wrapsTexcoords = TRUE;
    }
    CKFFPointSpriteParams pointParams;
    const CKBOOL patternedLines = CKFFUsesPatternedLines(type, m_State.DrawState) ? TRUE : FALSE;
    const CKBOOL antialiasedLines = CKFFUsesEdgeAntialiasedLines(type, m_State.DrawState) ? TRUE : FALSE;
    if (type == VX_POINTLIST || pointFill || patternedLines || antialiasedLines) {
        pointParams.Size = CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_POINTSIZE, 1.0f);
        pointParams.MinSize =
            CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_POINTSIZE_MIN, 1.0f);
        pointParams.MaxSize =
            CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_POINTSIZE_MAX, 64.0f);
        pointParams.ScaleEnable = m_State.DrawState.GetRenderState(VXRENDERSTATE_POINTSCALEENABLE);
        pointParams.ScaleA = CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_POINTSCALE_A, 1.0f);
        pointParams.ScaleB = CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_POINTSCALE_B, 0.0f);
        pointParams.ScaleC = CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_POINTSCALE_C, 0.0f);
        pointParams.World = m_State.World;
        pointParams.View = m_State.View;
        pointParams.Projection = m_State.Projection;
        pointParams.BlendMode = CKFF_VERTEX_BLEND_DISABLED;
        pointParams.BlendCount = 0;
        pointParams.IndexedBlend = FALSE;
        if ((formatFlags & CKFF_VF_POSITIONT) == 0) {
            const CKFFVertexBlendState blend = CKFFResolveVertexBlendState(
                m_State.DrawState.GetRenderState(VXRENDERSTATE_VERTEXBLEND),
                m_State.DrawState.GetRenderState(VXRENDERSTATE_INDEXVBLENDENABLE) != 0, formatFlags);
            pointParams.BlendMode = blend.Mode;
            pointParams.BlendCount = blend.Count;
            pointParams.IndexedBlend = blend.Indexed;
        }
        pointParams.TweenFactor =
            CKFFReadFloatRenderState(m_State.DrawState, VXRENDERSTATE_TWEENFACTOR, 0.0f);
        for (int i = 0; i < 4; ++i) {
            pointParams.BlendMatrices[i] = m_State.VertexBlendMatrixSet[i]
                                               ? m_State.VertexBlendMatrices[i]
                                               : (i == 0 ? m_State.World : VxMatrix::Identity());
        }
        pointParams.ViewportWidth = m_State.Viewport[0] != 0.0f ? fabsf(2.0f / m_State.Viewport[0]) : 1.0f;
        pointParams.ViewportHeight = m_State.Viewport[1] != 0.0f ? fabsf(2.0f / m_State.Viewport[1]) : 1.0f;
    }
    CKFFLinePatternParams lineParams = {};
    if (patternedLines || antialiasedLines) {
        lineParams.World = m_State.World;
        m_State.EnsureViewProjection();
        lineParams.ViewProjection = m_State.ViewProjection();
        lineParams.BlendMode = pointParams.BlendMode;
        lineParams.BlendCount = pointParams.BlendCount;
        lineParams.IndexedBlend = pointParams.IndexedBlend;
        lineParams.TweenFactor = pointParams.TweenFactor;
        const CKDWORD packedLinePattern = m_State.DrawState.GetRenderState(VXRENDERSTATE_LINEPATTERN);
        lineParams.Pattern = packedLinePattern >> 16;
        lineParams.RepeatFactor = packedLinePattern & 0xffffu;
        if (lineParams.RepeatFactor == 0)
            lineParams.RepeatFactor = 1;
        for (int i = 0; i < 4; ++i)
            lineParams.BlendMatrices[i] = pointParams.BlendMatrices[i];

        memcpy(lineParams.PositionTViewport, m_State.Viewport, sizeof(lineParams.PositionTViewport));
        lineParams.PositionTViewport[0] *= m_State.ViewportRemap[0];
        lineParams.PositionTViewport[2] =
            lineParams.PositionTViewport[2] * m_State.ViewportRemap[0] + m_State.ViewportRemap[2];
        lineParams.PositionTViewport[1] *= m_State.ViewportRemap[1];
        lineParams.PositionTViewport[3] =
            lineParams.PositionTViewport[3] * m_State.ViewportRemap[1] + m_State.ViewportRemap[3];

        lineParams.ClipScaleX = m_State.ViewportRemap[0];
        lineParams.ClipScaleY = m_State.ViewportRemap[1];
        lineParams.ClipOffsetX =
            m_State.ViewportRemap[2] + 0.5f * m_State.Viewport[0] * m_State.ViewportRemap[0];
        lineParams.ClipOffsetY =
            m_State.ViewportRemap[3] + 0.5f * m_State.Viewport[1] * m_State.ViewportRemap[1];
        if (RenderTargetOriginFlip()) {
            lineParams.PositionTViewport[1] = -lineParams.PositionTViewport[1];
            lineParams.PositionTViewport[3] = -lineParams.PositionTViewport[3];
            lineParams.ClipScaleY = -lineParams.ClipScaleY;
            lineParams.ClipOffsetY = -lineParams.ClipOffsetY;
        }
        CKDWORD targetWidth = m_State.TargetPhysicalWidth;
        CKDWORD targetHeight = m_State.TargetPhysicalHeight;
        if (!targetWidth)
            targetWidth = m_State.TargetLogicalWidth;
        if (!targetHeight)
            targetHeight = m_State.TargetLogicalHeight;
        if (!targetWidth)
            targetWidth = m_State.ViewportData.ViewX + m_State.ViewportData.ViewWidth;
        if (!targetHeight)
            targetHeight = m_State.ViewportData.ViewY + m_State.ViewportData.ViewHeight;
        lineParams.TargetWidth = targetWidth ? (float)targetWidth : 1.0f;
        lineParams.TargetHeight = targetHeight ? (float)targetHeight : 1.0f;
        lineParams.DepthClipEnabled = m_State.DrawState.GetRenderState(VXRENDERSTATE_CLIPPING) != 0;
    }
    const CKFFProgramPreparation *programPreparation = NULL;
    const CKDWORD pointOffsetFlags =
        pointFillExpansion
            ? CKFF_VF_POINTOFFSET |
                  (pointParams.BlendMode == CKFF_VERTEX_BLEND_TWEEN ? CKFF_VF_POINTOFFSET_WEIGHT : 0)
            : 0;
    const CKDWORD linePatternFlags =
        patternedLines
            ? CKFF_VF_LINEPATTERN |
                  (pointParams.BlendMode == CKFF_VERTEX_BLEND_TWEEN ? CKFF_VF_LINEPATTERN_WEIGHT : 0)
            : 0;
    const CKDWORD edgeAntialiasFlags =
        antialiasedLines
            ? CKFF_VF_EDGEANTIALIAS |
                  (pointParams.BlendMode == CKFF_VERTEX_BLEND_TWEEN ? CKFF_VF_EDGEANTIALIAS_WEIGHT : 0)
            : 0;
    const CKDWORD programFormatFlags =
        formatFlags | pointOffsetFlags | linePatternFlags | edgeAntialiasFlags;
    const CKFFProgramPrepareStatus prepareStatus =
        PrepareSoftwareProgram(&programPreparation, data->Flags, activeTextureCount, programFormatFlags,
                               m_State.TexcoordComponentCounts, pointSprites);
    if (prepareStatus != CKFF_PROGRAM_PREPARE_OK) {
#if CKRE_ENABLE_FFP_DIAGNOSTICS
        if (debugLogging && prepareStatus == CKFF_PROGRAM_PREPARE_PROGRAM_MISSING) {
            m_DebugState.LogDrawPrimitiveProgramMissing();
        }
#endif
        if (prepareStatus == CKFF_PROGRAM_PREPARE_PROGRAM_MISSING)
            CKFF_PROBE(m_Probes, OnProgramMiss());
        return RecordDrawReject(CKFFProgramPrepareRejectReason(prepareStatus));
    }
    const CKFFPreparedState &preparedState = programPreparation->PreparedState;
    const CKFFProgramContext &programContext = programPreparation->ProgramContext;
    const CKDWORD program = 0;
    CKFF_PROBE(m_Probes, OnProgram(program));
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    if (debugLogging) {
        CKFFDrawDebugInfo debugInfo = {};
        debugInfo.Type = type;
        debugInfo.Indices = indices;
        debugInfo.IndexCount = indexCount;
        debugInfo.Data = data;
        debugInfo.FormatFlags = formatFlags;
        debugInfo.DrawSerial = debugDrawSerial;
        debugInfo.World = &m_State.World;
        debugInfo.ViewMatrix = &m_State.View;
        debugInfo.Projection = &m_State.Projection;
        debugInfo.Viewport = m_State.Viewport;
        debugInfo.Program = program;
        debugInfo.ActiveTextureCount = (int)preparedState.ActiveTextureCount;
        debugInfo.ActiveLightCount = m_State.ActiveLightCount;
        debugInfo.StateDesc = &preparedState.StateDesc;
        debugInfo.DrawState = &m_State.DrawState;
        debugInfo.Stage0.ColorOp = preparedState.StateDesc.FS.GetStageColorOp(0);
        debugInfo.Stage0.ColorArg1 = CKFFResolveStageColorArg1(
            m_State.StageStates[0], preparedState.ActiveTextureCount > 0 && m_State.TextureHandles[0] != 0,
            m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.ColorArg2 =
            CKFFResolveStageColorArg2(m_State.StageStates[0], m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.AlphaOp = CKFFResolveStageAlphaOp(
            m_State.StageStates[0], preparedState.ActiveTextureCount > 0, m_State.TextureHandles[0] != 0);
        debugInfo.Stage0.AlphaArg1 = CKFFResolveStageAlphaArg1(
            m_State.StageStates[0], preparedState.ActiveTextureCount > 0 && m_State.TextureHandles[0] != 0,
            m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.AlphaArg2 =
            CKFFResolveStageAlphaArg2(m_State.StageStates[0], m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.Texture = m_State.TextureHandles[0];
        m_DebugState.LogDrawPrimitiveDetails(debugInfo);
    }
#endif

    const CKFFTextureBindingSet *textureBindingSet = NULL;
    if (!BuildCurrentTextureBindingSet(&textureBindingSet, preparedState.ActiveTextureCount,
                                       programContext.SamplerLayoutPlan))
        return FALSE;

    CKBOOL prepared = FALSE;
    {
        CKFF_SCOPE_TIME(m_Probes, PrepareUs);
        prepared =
            m_TransientGeometry.Prepare(type, indices, indexCount, data, wrapModes[0], pointSprites,
                                        type == VX_POINTLIST ? &pointParams : NULL,
                                        m_State.TexcoordComponentCounts, wrapModes, pointFillExpansion);
    }
    if (!prepared) {
#if CKRE_ENABLE_FFP_DIAGNOSTICS
        if (debugLogging)
            m_DebugState.LogDrawPrimitivePrepareFailed();
#endif
        CKFF_PROBE(m_Probes, OnPrepareFailure());
        return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    }
    if (CKFFLinePatternSuppressesDraw(type, m_State.DrawState)) {
        m_Draw = CKFFDraw();
        m_Draw.SkipSubmit = TRUE;
        m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
        return TRUE;
    }
    if (pointFill && m_State.DrawState.GetRenderState(VXRENDERSTATE_CULLMODE) != VXCULL_NONE) {
        CKFFPointFillCullParams cull = {};
        cull.World = m_State.World;
        m_State.EnsureViewProjection();
        cull.ViewProjection = m_State.ViewProjection();
        cull.BlendMode = pointParams.BlendMode;
        cull.BlendCount = pointParams.BlendCount;
        cull.IndexedBlend = pointParams.IndexedBlend;
        cull.TweenFactor = pointParams.TweenFactor;
        cull.CullMode = m_State.DrawState.GetRenderState(VXRENDERSTATE_CULLMODE);
        cull.InverseWinding = m_State.DrawState.GetRenderState(VXRENDERSTATE_INVERSEWINDING) != 0;
        for (int i = 0; i < 4; ++i)
            cull.BlendMatrices[i] = pointParams.BlendMatrices[i];
        if (!m_TransientGeometry.CullPointFilledTriangles(cull))
            return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
        if (m_TransientGeometry.GetVertexCount() == 0) {
            m_Draw = CKFFDraw();
            m_Draw.SkipSubmit = TRUE;
            m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
            return TRUE;
        }
    }
    const CKBOOL patternedWireframe =
        patternedLines && (type == VX_TRIANGLELIST || type == VX_TRIANGLESTRIP || type == VX_TRIANGLEFAN);
    if (patternedWireframe && m_State.DrawState.GetRenderState(VXRENDERSTATE_CULLMODE) != VXCULL_NONE) {
        CKFFPointFillCullParams cull = {};
        cull.World = lineParams.World;
        cull.ViewProjection = lineParams.ViewProjection;
        cull.BlendMode = lineParams.BlendMode;
        cull.BlendCount = lineParams.BlendCount;
        cull.IndexedBlend = lineParams.IndexedBlend;
        cull.TweenFactor = lineParams.TweenFactor;
        cull.CullMode = m_State.DrawState.GetRenderState(VXRENDERSTATE_CULLMODE);
        cull.InverseWinding = m_State.DrawState.GetRenderState(VXRENDERSTATE_INVERSEWINDING) != 0;
        for (int i = 0; i < 4; ++i)
            cull.BlendMatrices[i] = lineParams.BlendMatrices[i];
        if (!m_TransientGeometry.CullPointFilledTriangles(cull))
            return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
        if (m_TransientGeometry.GetVertexCount() == 0) {
            m_Draw = CKFFDraw();
            m_Draw.SkipSubmit = TRUE;
            m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
            return TRUE;
        }
    }
    if (antialiasedLines) {
        const VXPRIMITIVETYPE lineSourceType = type == VX_LINESTRIP && wrapsTexcoords ? VX_LINELIST : type;
        if (!m_TransientGeometry.ExpandAntialiasedLines(lineSourceType, lineParams, patternedLines))
            return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
        if (m_TransientGeometry.GetVertexCount() == 0) {
            m_Draw = CKFFDraw();
            m_Draw.SkipSubmit = TRUE;
            m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
            return TRUE;
        }
    } else if (patternedLines) {
        const VXPRIMITIVETYPE lineSourceType = type == VX_LINESTRIP && wrapsTexcoords ? VX_LINELIST : type;
        if (!m_TransientGeometry.ExpandPatternedLines(lineSourceType, patternedWireframe, lineParams))
            return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    }
    CKBOOL expandedPointFill = FALSE;
    if (pointFillExpansion) {
        expandedPointFill = m_TransientGeometry.ExpandPointFilledTriangles(pointParams, pointSprites, data);
        if (!expandedPointFill)
            return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
        if (expandedPointFill && m_TransientGeometry.GetVertexCount() == 0) {
            m_Draw = CKFFDraw();
            m_Draw.SkipSubmit = TRUE;
            m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
            return TRUE;
        }
    }
    CKFF_PROBE(m_Probes, OnTransientGeometry(m_TransientGeometry.GetLastVertexBytes(),
                                             m_TransientGeometry.GetLastIndexBytes()));

    VXPRIMITIVETYPE drawStateType = type;
    if (antialiasedLines) {
        drawStateType = VX_TRIANGLELIST;
    } else if (patternedLines) {
        drawStateType = VX_LINELIST;
    } else if (type == VX_TRIANGLEFAN || type == VX_TRIANGLESTRIP || type == VX_POINTLIST) {
        drawStateType = VX_TRIANGLELIST;
    } else if (type == VX_LINESTRIP && wrapsTexcoords) {
        drawStateType = VX_LINELIST;
    }
    CKFFDrawSubmission submission = {};
    submission.DrawStateType = drawStateType;
    submission.ForceSolidFill =
        expandedPointFill || type == VX_POINTLIST || patternedWireframe || antialiasedLines;
    submission.PolygonDepthBias = CKFFUsesPolygonDepthBias(type) ? TRUE : FALSE;
    submission.PatternedLines = patternedLines;
    submission.EdgeAntialias = antialiasedLines;
    submission.ProgramContext = &programContext;
    submission.Textures = textureBindingSet;
    submission.VertexFormat = m_TransientGeometry.GetFormatFlags();
    submission.Source = CKFF_DRAW_PRIMITIVE;
    return PrepareDraw(submission);
}

CKBOOL CKFixedFunctionPipeline::PrepareVertexBuffer(VXPRIMITIVETYPE type, CKDWORD vb, CKDWORD ib,
                                                    CKDWORD baseVertex, CKDWORD vertexCount,
                                                    CKDWORD startIndex, CKDWORD indexCount, CKDWORD dpFlags,
                                                    CKDWORD formatFlags, CKDWORD vertexLayout,
                                                    const CKWORD *indices)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    CKRE_PROFILE_SCOPE("CKRE.FFP.DrawVertexBuffer");
    BeginDrawDiagnostics();
    if (!vb || vertexCount == 0 || (ib && indices) || (indices && indexCount == 0))
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
    const CKDWORD activeTextureCount =
        (CKDWORD)CKFFResolveActiveTextureStageCount(m_State.TextureHandles, m_State.StageStates);
    if (!ValidateDrawState(type, formatFlags, activeTextureCount))
        return FALSE;
    if (CKFFLinePatternSuppressesDraw(type, m_State.DrawState)) {
        m_Draw = CKFFDraw();
        m_Draw.SkipSubmit = TRUE;
        m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
        return TRUE;
    }
    if (!ValidateVertexBlendWeights(dpFlags, formatFlags))
        return FALSE;
    // Contexts with indexed vertex blending route through their CPU shadow so
    // the primitive path can validate every packed matrix index before drawing.
    if (NeedsVertexBufferBlendValidation(formatFlags))
        return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    // Point-filled strips and fans need one point for each vertex of every
    // triangle. The direct VB path would submit the original strip/fan stream
    // as a point list and omit repeated vertices.
    if (NeedsVertexBufferPointFillExpansion(type, dpFlags))
        return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    if (NeedsVertexBufferLinePattern(type) || NeedsVertexBufferEdgeAntialias(type))
        return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    // Callers with WRAPn route through the transient primitive path, which
    // can adjust coordinates independently for each primitive.
    if (NeedsVertexBufferWrap(CKFFFormatTexcoordCount(formatFlags)))
        return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    if (type == VX_POINTLIST) {
        // Backend contexts expand these points through PreparePrimitive.
        if (NeedsVertexBufferPointExpansion(dpFlags))
            return RecordDrawReject(CKFF_DRAW_REJECT_PREPARE_FAILED);
    }
    const CKFFProgramPreparation *preparation = NULL;
    const CKFFProgramPrepareStatus prepareStatus =
        PrepareVertexBufferProgram(&preparation, dpFlags, formatFlags, activeTextureCount);
    if (prepareStatus != CKFF_PROGRAM_PREPARE_OK) {
        if (prepareStatus == CKFF_PROGRAM_PREPARE_PROGRAM_MISSING)
            CKFF_PROBE(m_Probes, OnProgramMiss());
        return RecordDrawReject(CKFFProgramPrepareRejectReason(prepareStatus));
    }
    return PrepareVertexBufferImmediate(*preparation, type, vb, ib, baseVertex, vertexCount, startIndex,
                                        indexCount, dpFlags, formatFlags, vertexLayout, indices);
}

// ============================================================================
// Internal methods
// ============================================================================

CKBOOL CKFixedFunctionPipeline::PrepareDraw(const CKFFDrawSubmission &submission)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    CKRE_PROFILE_SCOPE("CKRE.FFP.PrepareDraw");
    const CKFFProgramContext *programContext = submission.ProgramContext;
    const CKFFTextureBindingSet *textures = submission.Textures;
    if (!programContext || !textures)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);

    // Constant blocks. A refused upload aborts the draw (the backend drops
    // its pending state).
    {
        CKFF_SCOPE_TIME(m_Probes, UniformUs);
        if (!m_UniformEmitter.UploadUniforms(&m_Constants, programContext, *textures,
                                             m_ObjectUniformRevision, m_StaticUniformRevision,
                                             submission.PolygonDepthBias, submission.PatternedLines))
            return RecordDrawReject(CKFF_DRAW_REJECT_BACKEND_ERROR);
    }
    CKFF_PROBE(m_Probes, OnWorldMatrix(m_State.World));

    // Pipeline state.
    CKFFPipelineState pipeline;
    {
        CKFF_SCOPE_TIME(m_Probes, DrawStateBuildUs);
        pipeline.State = m_State.DrawState.BuildDrawState(submission.DrawStateType);
        if (submission.ForceSolidFill) {
            // The source triangle's face cull has already run in transient
            // geometry. Expanded point quads must be solid and unculled.
            pipeline.State.Lo &= ~(CKRST_STATE_FILLMODE(3) | CKRST_STATE_CULL(3));
        }
        if (submission.EdgeAntialias) {
            if (m_State.DrawState.GetMultisampledTarget()) {
                // Preserve the caller's blend equation on a multisample
                // target; sample coverage performs the neighbor average.
                pipeline.State.Lo |= CKRST_STATE_ALPHA_COVERAGE;
            } else {
                // A single-sample target needs the classic alpha-smoothed
                // line blend used by D3D8-era hardware.
                pipeline.State.Lo &= ~(0xffffu << 16);
                pipeline.State.Lo |= CKRST_STATE_BLEND_SEPARATE(VXBLEND_SRCALPHA, VXBLEND_INVSRCALPHA,
                                                                VXBLEND_ONE, VXBLEND_INVSRCALPHA);
                pipeline.State.Mid &= ~0x3fu;
                pipeline.State.Mid |= CKRST_STATE_BLEND_EQ_SEPARATE(VXBLENDOP_ADD, VXBLENDOP_ADD);
            }
        }
    }
    CKFF_PROBE(m_Probes, OnDrawState(pipeline.State));
    // Stencil reference and masks are DWORD render states of which the 8-bit
    // stencil buffer uses the low byte (D3D7 semantics).
    pipeline.StencilRef = m_State.DrawState.GetRenderState(VXRENDERSTATE_STENCILREF) & 0xffu;
    pipeline.StencilReadMask = m_State.DrawState.GetRenderState(VXRENDERSTATE_STENCILMASK) & 0xffu;
    CKDWORD stencilWriteMask = 0xffu;
    ResolveStencilWrite(&stencilWriteMask);
    pipeline.StencilWriteMask = stencilWriteMask;
    pipeline.ScissorEnabled = m_State.ScissorEnabled;
    pipeline.DepthClipEnabled = m_State.DrawState.GetRenderState(VXRENDERSTATE_CLIPPING) != 0;
    pipeline.Scissor = m_State.Scissor;
    m_Draw.ResetSubmissionFields();
    m_Draw.Pipeline = pipeline;
    m_Draw.ProgramContext = programContext;
    m_Draw.Textures = textures;
    m_Draw.Constants = &m_Constants;
    m_Draw.Marker = m_DrawMarker;
    m_Draw.Source = submission.Source;
    if (submission.VertexLayout)
        CKFF_PROBE(m_Probes, OnVertexLayoutSet());
    if (submission.VertexBuffer) {
        CKFF_PROBE(m_Probes, OnVertexBuffers(submission.VertexBuffer, submission.IndexBuffer,
                                             submission.VertexLayout));
        m_Draw.VertexFormat = submission.VertexFormat;
        m_Draw.VertexBuffer = submission.VertexBuffer;
        m_Draw.StartVertex = submission.BaseVertex;
        m_Draw.VertexCount = submission.VertexCount;
        m_Draw.IndexBuffer = submission.IndexBuffer;
        m_Draw.Indices = submission.Indices;
        m_Draw.Index32 = submission.Index32;
        m_Draw.StartIndex = submission.StartIndex;
        m_Draw.IndexCount = (submission.IndexBuffer || submission.Indices) ? submission.IndexCount : 0;
        CKFF_PROBE(m_Probes, OnVertexBufferSet());
        if (submission.IndexBuffer || submission.Indices)
            CKFF_PROBE(m_Probes, OnIndexBufferSet());
    } else {
        const CKDWORD formatFlags = m_TransientGeometry.GetFormatFlags();
        m_Draw.VertexFormat = formatFlags;
        m_Draw.Vertices = m_TransientGeometry.GetVertices();
        m_Draw.VertexStride = m_TransientGeometry.GetVertexStride();
        m_Draw.VertexCount = m_TransientGeometry.GetVertexCount();
        m_Draw.Indices = m_TransientGeometry.GetIndices();
        m_Draw.Index32 = m_TransientGeometry.IsIndex32();
        m_Draw.IndexCount = m_TransientGeometry.GetIndexCount();
        if (submission.PatternedLines) {
            m_Draw.LinePatternSpans = m_TransientGeometry.GetLinePatternSpans();
            m_Draw.LinePatternSpanCount = m_TransientGeometry.GetLinePatternSpanCount();
        }
    }

    // Textures.
    {
        CKFF_SCOPE_TIME(m_Probes, TextureUs);
        CKDWORD desiredTextures[CKFF_MAX_TEXTURE_STAGES] = {};
        for (CKDWORD i = 0; i < textures->ActiveTextureCount; ++i) {
            desiredTextures[i] = textures->Bindings[i].Texture;
            if (textures->Bindings[i].Texture)
                CKFF_PROBE(m_Probes, OnTextureBind());
        }
        CKFF_PROBE(m_Probes, OnTextureSet(textures->ActiveTextureCount, desiredTextures));
    }

    m_Draw.SortKey = CKFFEncodeDepthKey(ComputeDepthKey());
    m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
    return TRUE;
}

CKBOOL CKFixedFunctionPipeline::FinishDraw(CKERROR error, uint64_t approximationMask)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    if (error != CK_OK)
        return RecordDrawReject(CKFF_DRAW_REJECT_BACKEND_ERROR);
    for (unsigned i = 0; approximationMask != 0 && i < CKRST_DIAG_COUNT; ++i, approximationMask >>= 1) {
        if ((approximationMask & 1ull) != 0)
            RecordDrawApproximation((CKRST_DIAGNOSTIC)i);
    }
    if (m_Draw.Source == CKFF_DRAW_PRIMITIVE)
        CK_FRAME_COST_ADD_PRIMITIVE_SUBMIT();
    else
        CK_FRAME_COST_ADD_MESH_SUBMIT();
    CK_FRAME_COST_ADD_SUBMITTED_DRAW();
    CKFF_PROBE(m_Probes, OnSubmittedDraw());
    m_LastDrawRejectReason = CKFF_DRAW_REJECT_NONE;
    return TRUE;
}

CKBOOL CKFixedFunctionPipeline::PrepareVertexBufferImmediate(const CKFFProgramPreparation &preparation,
                                                             VXPRIMITIVETYPE type, CKDWORD vb, CKDWORD ib,
                                                             CKDWORD baseVertex, CKDWORD vertexCount,
                                                             CKDWORD startIndex, CKDWORD indexCount,
                                                             CKDWORD dpFlags, CKDWORD formatFlags,
                                                             CKDWORD vertexLayout, const CKWORD *indices)
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    CKRE_PROFILE_SCOPE("CKRE.FFP.SubmitVertexBuffer");
    if (!vb)
        return RecordDrawReject(CKFF_DRAW_REJECT_INVALID_INPUT);
    CKFF_PROBE(m_Probes, OnHardwareDraw());
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    const bool debugLogging = m_DebugState.AnyLoggingEnabled();
    const int debugDrawSerial = debugLogging ? m_DebugState.NextDrawSerial() : -1;
    if (debugLogging) {
        CKFFDrawDebugInfo debugInfo = {};
        debugInfo.Type = type;
        debugInfo.World = &m_State.World;
        debugInfo.ViewMatrix = &m_State.View;
        debugInfo.Projection = &m_State.Projection;
        debugInfo.VertexBuffer = vb;
        debugInfo.IndexBuffer = ib;
        debugInfo.BaseVertex = baseVertex;
        debugInfo.VertexCount = vertexCount;
        debugInfo.StartIndex = startIndex;
        debugInfo.PersistentIndexCount = indexCount;
        debugInfo.DPFlags = dpFlags;
        debugInfo.FormatFlags = formatFlags;
        debugInfo.VertexLayout = vertexLayout;
        debugInfo.DrawSerial = debugDrawSerial;
        m_DebugState.LogDrawVertexBufferHeader(debugInfo);
    }
#endif

    const CKFFPreparedState &preparedState = preparation.PreparedState;
    const CKFFProgramContext &programContext = preparation.ProgramContext;
    const CKDWORD program = 0;
    CKFF_PROBE(m_Probes, OnProgram(program));
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    if (debugLogging) {
        CKFFDrawDebugInfo debugInfo = {};
        debugInfo.Type = type;
        debugInfo.World = &m_State.World;
        debugInfo.ViewMatrix = &m_State.View;
        debugInfo.Projection = &m_State.Projection;
        debugInfo.VertexBuffer = vb;
        debugInfo.IndexBuffer = ib;
        debugInfo.BaseVertex = baseVertex;
        debugInfo.VertexCount = vertexCount;
        debugInfo.StartIndex = startIndex;
        debugInfo.PersistentIndexCount = indexCount;
        debugInfo.DPFlags = dpFlags;
        debugInfo.FormatFlags = formatFlags;
        debugInfo.VertexLayout = vertexLayout;
        debugInfo.DrawSerial = debugDrawSerial;
        debugInfo.Program = program;
        debugInfo.ActiveTextureCount = (int)preparedState.ActiveTextureCount;
        debugInfo.ActiveLightCount = m_State.ActiveLightCount;
        debugInfo.StateDesc = &preparedState.StateDesc;
        debugInfo.DrawState = &m_State.DrawState;
        debugInfo.Stage0.ColorOp = preparedState.StateDesc.FS.GetStageColorOp(0);
        debugInfo.Stage0.ColorArg1 = CKFFResolveStageColorArg1(
            m_State.StageStates[0], preparedState.ActiveTextureCount > 0 && m_State.TextureHandles[0] != 0,
            m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.ColorArg2 =
            CKFFResolveStageColorArg2(m_State.StageStates[0], m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.AlphaOp = CKFFResolveStageAlphaOp(
            m_State.StageStates[0], preparedState.ActiveTextureCount > 0, m_State.TextureHandles[0] != 0);
        debugInfo.Stage0.AlphaArg1 = CKFFResolveStageAlphaArg1(
            m_State.StageStates[0], preparedState.ActiveTextureCount > 0 && m_State.TextureHandles[0] != 0,
            m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.AlphaArg2 =
            CKFFResolveStageAlphaArg2(m_State.StageStates[0], m_State.StageStateSetMasks[0]);
        debugInfo.Stage0.Texture = m_State.TextureHandles[0];
        m_DebugState.LogDrawVertexBufferDetails(debugInfo);
    }
#endif

    const CKFFTextureBindingSet *textureBindingSet = NULL;
    if (!BuildCurrentTextureBindingSet(&textureBindingSet, preparedState.ActiveTextureCount,
                                       programContext.SamplerLayoutPlan))
        return FALSE;

    if (indices) {
        m_ImmediateIndices.Resize(indexCount);
        memcpy(m_ImmediateIndices.Begin(), indices, (size_t)indexCount * sizeof(CKWORD));
        CKFF_PROBE(m_Probes, OnTransientGeometry(0, indexCount * (CKDWORD)sizeof(CKWORD)));
    } else {
        m_ImmediateIndices.Resize(0);
    }

    CKFFDrawSubmission submission = {};
    submission.DrawStateType = type;
    submission.PolygonDepthBias = CKFFUsesPolygonDepthBias(type) ? TRUE : FALSE;
    submission.ProgramContext = &programContext;
    submission.Textures = textureBindingSet;
    submission.VertexBuffer = vb;
    submission.IndexBuffer = ib;
    submission.Indices = indices ? (const CKBYTE *)m_ImmediateIndices.Begin() : NULL;
    submission.Index32 = FALSE;
    submission.BaseVertex = baseVertex;
    submission.VertexCount = vertexCount;
    submission.StartIndex = startIndex;
    submission.IndexCount = indexCount;
    submission.VertexLayout = vertexLayout;
    submission.VertexFormat = formatFlags;
    submission.Source = CKFF_DRAW_VERTEX_BUFFER;
    return PrepareDraw(submission);
}

void CKFixedFunctionPipeline::LogAndResetFrameStats()
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    CKFF_PROBE(m_Probes, LogAndReset(m_State.DrawState));
}

CKSamplerDesc CKFixedFunctionPipeline::BuildSamplerDesc(int stage) const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    return m_TextureBinder.BuildSamplerDesc(stage);
}

float CKFixedFunctionPipeline::ComputeDepthKey() const
{
    CK_DIAGNOSTIC_SCOPE(m_DiagnosticContext);
    return CKFFComputeDepthKey(m_State, m_State.DrawState);
}

void CKFixedFunctionPipeline::SetDiagnosticContext(const CKRenderDiagnosticHandle *context)
{
    m_DiagnosticContext = context;
    CKRenderDiagnosticScope scope(context);
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    const auto &settings = CKRenderDiagnosticsSettings().FFPStats;
    m_Probes.Config.StatsEnabled = settings.Enabled;
    m_Probes.Config.UniformHistEnabled = settings.UniformHistogram;
    m_Probes.Config.StatsInterval = settings.Interval;
#endif
}
