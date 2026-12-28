#include "CKFFUniformEmitter.h"

#include "CKDrawStateCache.h"
#include "CKFFShaderABI.h"
#include "CKFFStageState.h"
#include "CKFFStateResolver.h"
#include "CKFFUniformState.h"
#include "VxFPUControlWord.h"

#include <string.h>

CKBOOL CKFFUniformEmitter::RenderTargetOriginFlip() const
{
    return m_State.RenderTargetActive &&
           (m_ShaderTargetFlags & CKRST_SHADER_TARGET_ORIGIN_BOTTOM_LEFT) != 0;
}

static CKDWORD CKFFShaderKeyVertexBlendMode(const CKFFShaderKeyVS &vs)
{
    return (CKDWORD)((vs.Bits >> 35) & 3u);
}

static CKBOOL CKFFShaderKeyLightingEnabled(const CKFFShaderKeyVS &vs)
{
    return (vs.Bits & (1ull << 13)) != 0 ? TRUE : FALSE;
}

static bool CKFFNeedsNormalMatrix(const CKFFShaderKeyVS &vs, CKDWORD targetFlags)
{
    if (!(targetFlags & CKRST_SHADER_TARGET_OPTIONAL_NORMAL_MATRIX) || CKFFShaderKeyLightingEnabled(vs))
        return true;
    for (CKBYTE texgen : vs.TexGen) {
        const CKDWORD mode = texgen & 7u;
        if (mode != CKFF_TEXGEN_NONE && mode != CKFF_TEXGEN_CAMERASPACEPOSITION)
            return true;
    }
    return false;
}

static CKDWORD CKFFObjectUniformProgramKey(const CKFFShaderKeyVS &vs, CKDWORD targetFlags)
{
    if (vs.GetHasPositionT())
        return 1u;
    // Lighting and texgen can change without changing the transform revision.
    return (CKFFShaderKeyVertexBlendMode(vs) << 1) | (CKFFNeedsNormalMatrix(vs, targetFlags) ? 8u : 0u);
}

static CKDWORD CKFFCurrentTextureMatrixUploadCount(
    const CKFFUniformEmissionContext *context,
    const CKDWORD stageStates[CKFF_MAX_TEXTURE_STAGES][CKFF_MAX_TEXTURE_STAGE_STATES])
{
    if (!context || context->PositionT || !stageStates)
        return 0;
    CKDWORD activeTextureCount = context->ActiveTextureCount;
    if (activeTextureCount > CKFF_MAX_TEXTURE_STAGES)
        activeTextureCount = CKFF_MAX_TEXTURE_STAGES;
    CKDWORD count = 0;
    for (CKDWORD stage = 0; stage < activeTextureCount; ++stage) {
        const CKDWORD flags = stageStates[stage][CKRST_TSS_TEXTURETRANSFORMFLAGS];
        const CKDWORD componentCount = flags & 0xFFu;
        if (componentCount >= 1 && componentCount <= 4)
            count = stage + 1;
    }
    return count;
}

static void CKFFInitUniformSink(CKFFUniformSink *sink, CKFFConstantSet *constants, CKBOOL emitStatic,
                                CKBOOL emitObject)
{
    if (!sink)
        return;
    memset(sink, 0, sizeof(CKFFUniformSink));
    sink->Constants = constants;
    sink->EmitStatic = emitStatic;
    sink->EmitObject = emitObject;
}

static void CKFFInitUniformEmissionContext(CKFFUniformEmissionContext *context, CKFFUniformSink *sink,
                                           const CKFFProgramContext *programContext,
                                           const CKFFTextureBindingSet *textures,
                                           CKDWORD activeTextureCount, CKBOOL polygonDepthBias,
                                           CKBOOL patternedLines)
{
    if (!context)
        return;
    memset(context, 0, sizeof(CKFFUniformEmissionContext));
    context->Uniforms = sink;
    context->ProgramContext = programContext;
    context->Textures = textures;
    context->ActiveTextureCount = activeTextureCount;
    context->PositionT = context->ProgramContext->ShaderKey.VS.GetHasPositionT() ? TRUE : FALSE;
    context->LightingEnabled = context->PositionT ? FALSE : TRUE;
    context->FogEnabled = context->ProgramContext->ShaderKey.FS.FogEnable ? TRUE : FALSE;
    context->VertexFogMode = context->FogEnabled ? context->ProgramContext->ShaderKey.FS.VertexFogMode : 0;
    context->PixelFogMode = context->FogEnabled ? context->ProgramContext->ShaderKey.FS.PixelFogMode : 0;
    context->PolygonDepthBias = polygonDepthBias;
    context->PatternedLines = patternedLines;
}

CKFFUniformEmitter::CKFFUniformEmitter(CKFFStateStore &state, const CKDrawStateCache &drawState,
                                       const CKDWORD &shaderTargetFlags, CKFFDrawProbes &probes)
    : m_State(state), m_DrawState(drawState), m_ShaderTargetFlags(shaderTargetFlags), m_Probes(probes),
      m_ObjectUniformCacheValid(FALSE), m_LastObjectConstantsIdentity(0), m_LastObjectUniformRevision(0),
      m_LastObjectProgramKey(0), m_StaticUniformCacheValid(FALSE), m_LastStaticConstantsIdentity(0),
      m_LastStaticUniformRevision(0), m_LastStaticTextureBindingHash(0), m_LastStaticActiveTextureCount(0),
      m_LastStaticPolygonDepthBias(FALSE), m_LastStaticPatternedLines(FALSE)
{}

void CKFFUniformEmitter::ResetCache()
{
    m_NormalCount = m_NextNormal = 0;
    m_ObjectUniformCacheValid = FALSE;
    m_LastObjectConstantsIdentity = 0;
    m_LastObjectUniformRevision = 0;
    m_LastObjectProgramKey = 0;
    m_StaticUniformCacheValid = FALSE;
    m_LastStaticConstantsIdentity = 0;
    m_LastStaticUniformRevision = 0;
    m_LastStaticTextureBindingHash = 0;
    m_LastStaticActiveTextureCount = 0;
    m_LastStaticPolygonDepthBias = FALSE;
    m_LastStaticPatternedLines = FALSE;
    m_LastStaticShaderKey = CKFFShaderKey();
    m_LastStaticFragmentProgram = CKFFFragmentProgram();
}

CKBOOL CKFFUniformEmitter::Emit(CKFFUniformSink *sink, CKFFConstantBlock block, const void *data,
                                CKDWORD count, CKDWORD vec4Count, CKBOOL objectUniform)
{
    (void)count;
    if (!sink || !data || vec4Count == 0)
        return TRUE;
    if (sink->Failed)
        return FALSE;
    if (objectUniform && !sink->EmitObject)
        return TRUE;
    if (!objectUniform && !sink->EmitStatic)
        return TRUE;
    if (sink->Constants && !UploadUniform(sink->Constants, block, data, vec4Count)) {
        sink->Failed = TRUE;
        return FALSE;
    }
    return TRUE;
}

const VxMatrix &CKFFUniformEmitter::NormalMatrix(const VxMatrix &transform)
{
    // All vertex paths transform normals as directions and consume xyz only.
    // Translated instances share the same inverse transpose, including when
    // their common basis contains nonuniform scaling or shear.
    const XWORD control = VxGetFPUControlWord();
    for (unsigned i = 0; i < m_NormalCount; ++i) {
        const auto &entry = m_NormalCache[i];
        if (entry.ControlWord == control && !memcmp(&entry.Basis, &transform, 3 * 4 * sizeof(float)))
            return entry.InverseTranspose;
    }
    auto &entry = m_NormalCache[m_NextNormal];
    m_NextNormal = (m_NextNormal + 1) % NormalCacheSize;
    if (m_NormalCount < NormalCacheSize)
        ++m_NormalCount;
    entry.ControlWord = control;
    entry.Basis = transform;
    entry.Basis[3][0] = entry.Basis[3][1] = entry.Basis[3][2] = 0.f;
    // The inverse leaves its destination untouched for a singular basis.
    VxMatrix inverse;
    Vx3DInverseMatrix(inverse, entry.Basis);
    Vx3DTransposeMatrix(entry.InverseTranspose, inverse);
    return entry.InverseTranspose;
}

void CKFFUniformEmitter::EmitObjectMatrixUniforms(const CKFFUniformEmissionContext *context)
{
    if (!context || !context->Uniforms || context->PositionT)
        return;

    CKFFUniformSink *sink = context->Uniforms;
    const bool vertexBlend =
        CKFFShaderKeyVertexBlendMode(context->ProgramContext->ShaderKey.VS) == CKFF_VERTEX_BLEND_NORMAL;
    // D3D8 pixel-center correction, viewport remap and render-target origin
    // depend only on view/projection and target state, not on the object.
    m_State.EnsureObjectViewProjection(RenderTargetOriginFlip());
    VxMatrix matrices[4];
    matrices[1] = m_State.World;
    if (vertexBlend) {
        matrices[0] = m_State.ObjectViewProjection();
        matrices[2] = m_State.View;
    } else {
        matrices[0] = CKFFStateStore::ComposeTransform(m_State.World, m_State.ObjectViewProjection());
        matrices[2] = CKFFStateStore::ComposeTransform(m_State.World, m_State.View);
    }
    if (CKFFNeedsNormalMatrix(context->ProgramContext->ShaderKey.VS, m_ShaderTargetFlags))
        matrices[3] = NormalMatrix(matrices[2]);
    else
        matrices[3].SetIdentity();
    if (vertexBlend) {
        VxMatrix identity;
        identity.SetIdentity();
        VxMatrix palette[CKFF_VERTEX_BLEND_MATRIX_COUNT];
        for (int i = 0; i < CKFF_VERTEX_BLEND_MATRIX_COUNT; ++i) {
            if (m_State.VertexBlendMatrixSet[i])
                palette[i] = m_State.VertexBlendMatrices[i];
            else
                palette[i] = (i == 0) ? m_State.World : identity;
        }
        Emit(sink, CKRST_BLOCK_VERTEX_BLEND_MATRICES, palette, CKFF_VERTEX_BLEND_MATRIX_COUNT,
             CKFF_VERTEX_BLEND_MATRIX_COUNT * 4, TRUE);
    }
    Emit(sink, CKRST_BLOCK_MATRICES, matrices, 4, 16, TRUE);
}

void CKFFUniformEmitter::EmitTextureMatrixUniforms(const CKFFUniformEmissionContext *context)
{
    if (!context || !context->Uniforms)
        return;
    CKFFUniformSink *sink = context->Uniforms;
    const CKDWORD texMatrixCount = CKFFCurrentTextureMatrixUploadCount(context, m_State.StageStates);
    if (texMatrixCount > 0)
        Emit(sink, CKRST_BLOCK_TEX_MATRICES, m_State.TexMatrix, texMatrixCount, texMatrixCount * 4, FALSE);
}

void CKFFUniformEmitter::EmitStageAndFragmentProgramUniforms(const CKFFUniformEmissionContext *context)
{
    if (!context || !context->Uniforms || !context->Textures)
        return;

    CKFFUniformSink *sink = context->Uniforms;
    // Every texture lookup reads this block for its LOD bias. Upload zeros
    // when a bias is reset so cached uniforms cannot retain the previous draw.
    float bumpEnv[CKFF_MAX_TEXTURE_STAGES * 2][4] = {};
    float borderColors[CKFF_MAX_TEXTURE_STAGES][4] = {};
    CKDWORD activeTextureCount = context->ActiveTextureCount;
    if (activeTextureCount > CKFF_MAX_TEXTURE_STAGES)
        activeTextureCount = CKFF_MAX_TEXTURE_STAGES;
    for (CKDWORD stage = 0; stage < activeTextureCount; ++stage) {
        CKFFPackBumpEnvUniform(m_State.StageStates[stage], &bumpEnv[stage * 2]);
        const CKFFTextureBinding &binding = context->Textures->Bindings[stage];
        const CKSamplerDesc &sampler = binding.Sampler;
        if (binding.Texture != 0)
            bumpEnv[stage * 2 + 1][3] = float(binding.ShaderState.Bits);
        CKFFPackColorARGB(sampler.BorderColor, borderColors[stage]);
    }
    Emit(sink, CKRST_BLOCK_BUMP_ENV, bumpEnv, CKFF_MAX_TEXTURE_STAGES * 2, CKFF_MAX_TEXTURE_STAGES * 2,
         FALSE);
    Emit(sink, CKRST_BLOCK_BORDER_COLORS, borderColors, CKFF_MAX_TEXTURE_STAGES, CKFF_MAX_TEXTURE_STAGES,
         FALSE);

    // POSITIONT maps absolute pixels through this vector. The 3D shader also
    // consumes its scale for the internal point-fill corner offset, so keep it
    // initialized for every vertex variant.
    float viewport[4];
    memcpy(viewport, m_State.Viewport, sizeof(viewport));
    if (!m_State.ViewportRemapIdentity) {
        // Same remap as the projection: scale, then offset (times w in the shader).
        viewport[0] *= m_State.ViewportRemap[0];
        viewport[2] = viewport[2] * m_State.ViewportRemap[0] + m_State.ViewportRemap[2];
        viewport[1] *= m_State.ViewportRemap[1];
        viewport[3] = viewport[3] * m_State.ViewportRemap[1] + m_State.ViewportRemap[3];
    }
    if (RenderTargetOriginFlip()) {
        // Mirror both pre-transformed positions and point-fill pixel offsets.
        viewport[1] = -viewport[1];
        viewport[3] = -viewport[3];
    }
    Emit(sink, CKRST_BLOCK_VIEWPORT, viewport, 1, 1, FALSE);

    CKFFStageParamsUniform stageParams;
    CKFFPackStageParams(m_State.StageStates, m_State.TextureHandles, m_State.TextureFlags,
                        context->ActiveTextureCount, stageParams, m_State.StageStateSetMasks);
    if (context->ProgramContext->ShaderKey.VS.GetPointSprite()) {
        // Expanded point sprites carry their own texcoords: bypass texgen,
        // texture matrices and projection, keep only the sampling flags.
        for (CKDWORD stage = 0; stage < context->ActiveTextureCount && stage < CKFF_MAX_TEXTURE_STAGES;
             ++stage) {
            float *coord = stageParams.Values[CKFFStageParamIndex(stage, CKFF_STAGE_PARAM_COORD)];
            coord[0] = 0.0f;
            const CKDWORD samplingFlags =
                (CKDWORD)coord[1] & (CKFF_TTF_MIRRORONCE_MASK | CKFF_TTF_BUMP_UNORM);
            coord[1] = (float)samplingFlags;
        }
    }
    Emit(sink, CKRST_BLOCK_STAGE_PARAMS, stageParams.Values, CKFF_STAGE_PARAM_VEC4_COUNT,
         CKFF_STAGE_PARAM_VEC4_COUNT, FALSE);

    CKFFFragmentProgramUniform ffProgram;
    CKFFPackFragmentProgram(context->ProgramContext->FragmentProgram, ffProgram);
    Emit(sink, CKRST_BLOCK_FRAGMENT_PROGRAM, ffProgram.Values, CKFF_FRAGMENT_PROGRAM_UNIFORM_VEC4_COUNT,
         CKFF_FRAGMENT_PROGRAM_UNIFORM_VEC4_COUNT, FALSE);
}

void CKFFUniformEmitter::EmitClipPlaneUniforms(const CKFFUniformEmissionContext *context)
{
    if (!context || !context->Uniforms)
        return;

    CKFFUniformSink *sink = context->Uniforms;
    CKFFClipPlaneUniform clip;
    const CKDWORD clipMask = m_DrawState.GetRenderState(VXRENDERSTATE_CLIPPING)
                                 ? m_DrawState.GetRenderState(VXRENDERSTATE_CLIPPLANEENABLE)
                                 : 0;
    if (clipMask != 0) {
        CKFFPackClipPlaneUniforms(m_State.UserClipPlanes, clipMask, clip);
        Emit(sink, CKRST_BLOCK_CLIP_PLANES, clip.Planes, 6, 6, FALSE);
    } else {
        memset(&clip, 0, sizeof(clip));
    }
    clip.Params[1] = m_DrawState.GetRenderState(VXRENDERSTATE_CLIPPING) ? 1.0f : 0.0f;
    Emit(sink, CKRST_BLOCK_CLIP_PARAMS, clip.Params, 1, 1, FALSE);
}

void CKFFUniformEmitter::EmitPayloads(CKFFUniformSink *sink, const CKFFProgramContext *programContext,
                                      const CKFFTextureBindingSet *textures, CKDWORD activeTextureCount,
                                      CKBOOL polygonDepthBias, CKBOOL patternedLines)
{
    if (!sink || !programContext)
        return;
    CKFFUniformEmissionContext context;
    CKFFInitUniformEmissionContext(&context, sink, programContext, textures, activeTextureCount,
                                   polygonDepthBias, patternedLines);
    const bool emitStatic = sink->EmitStatic;
    const bool emitObject = sink->EmitObject;

    if (emitObject)
        EmitObjectMatrixUniforms(&context);
    if (!emitStatic)
        return;

    EmitTextureMatrixUniforms(&context);

    // Every draw uploads all of its static constants before it is submitted.
    int packed = 0;
    CKFFLightData viewLights[CKFF_MAX_LIGHTS];
    if (context.LightingEnabled) {
        packed = CKFFPackViewLights(m_State.LightConstants, m_State.LightEnabled, m_State.ActiveLightCount,
                                    CKFFShaderKeyLightingEnabled(context.ProgramContext->ShaderKey.VS),
                                    m_State.View, viewLights);

        if (packed > 1)
            Emit(sink, CKRST_BLOCK_LIGHTS, viewLights, packed * 7, packed * 7, FALSE);
    }

    float drawParams[CKFF_DRAW_PARAM_VEC4_COUNT][4];
    CKDWORD drawParamCount =
        CKFFStateResolver::BuildDrawParams(m_State, m_DrawState, drawParams, viewLights, packed, &context);
    if (drawParamCount > 0)
        Emit(sink, CKRST_BLOCK_DRAW_PARAMS, drawParams, drawParamCount, drawParamCount, FALSE);

    EmitStageAndFragmentProgramUniforms(&context);
    EmitClipPlaneUniforms(&context);
}

CKBOOL CKFFUniformEmitter::UploadUniforms(CKFFConstantSet *constants,
                                          const CKFFProgramContext *programContext,
                                          const CKFFTextureBindingSet &textures,
                                          uint64_t objectUniformRevision, uint64_t staticUniformRevision,
                                          CKBOOL polygonDepthBias, CKBOOL patternedLines)
{
    if (!constants || !programContext)
        return FALSE;
    const CKDWORD objectProgramKey =
        CKFFObjectUniformProgramKey(programContext->ShaderKey.VS, m_ShaderTargetFlags);
    if (!m_ObjectUniformCacheValid || m_LastObjectConstantsIdentity != constants->Identity() ||
        m_LastObjectUniformRevision != objectUniformRevision ||
        m_LastObjectProgramKey != objectProgramKey) {
        if (!UploadObjectUniforms(constants, programContext, textures.ActiveStageCount))
            return FALSE;
        m_ObjectUniformCacheValid = TRUE;
        m_LastObjectConstantsIdentity = constants->Identity();
        m_LastObjectUniformRevision = objectUniformRevision;
        m_LastObjectProgramKey = objectProgramKey;
    }
    if (m_StaticUniformCacheValid && m_LastStaticConstantsIdentity == constants->Identity() &&
        m_LastStaticUniformRevision == staticUniformRevision &&
        m_LastStaticTextureBindingHash == textures.Hash &&
        m_LastStaticActiveTextureCount == textures.ActiveStageCount &&
        m_LastStaticPolygonDepthBias == polygonDepthBias && m_LastStaticPatternedLines == patternedLines &&
        m_LastStaticShaderKey == programContext->ShaderKey &&
        m_LastStaticFragmentProgram == programContext->FragmentProgram) {
        return TRUE;
    }
    if (!UploadStaticUniforms(constants, programContext, textures, polygonDepthBias, patternedLines))
        return FALSE;
    m_StaticUniformCacheValid = TRUE;
    m_LastStaticConstantsIdentity = constants->Identity();
    m_LastStaticUniformRevision = staticUniformRevision;
    m_LastStaticTextureBindingHash = textures.Hash;
    m_LastStaticActiveTextureCount = textures.ActiveStageCount;
    m_LastStaticPolygonDepthBias = polygonDepthBias;
    m_LastStaticPatternedLines = patternedLines;
    m_LastStaticShaderKey = programContext->ShaderKey;
    m_LastStaticFragmentProgram = programContext->FragmentProgram;
    return TRUE;
}

CKBOOL CKFFUniformEmitter::UploadObjectUniforms(CKFFConstantSet *constants,
                                                const CKFFProgramContext *programContext,
                                                CKDWORD activeTextureCount)
{
    if (!constants || !programContext)
        return FALSE;
    CKFFUniformSink sink;
    CKFFInitUniformSink(&sink, constants, FALSE, TRUE);
    EmitPayloads(&sink, programContext, NULL, activeTextureCount, FALSE, FALSE);
    return sink.Failed ? FALSE : TRUE;
}

CKBOOL CKFFUniformEmitter::UploadStaticUniforms(CKFFConstantSet *constants,
                                                const CKFFProgramContext *programContext,
                                                const CKFFTextureBindingSet &textures,
                                                CKBOOL polygonDepthBias, CKBOOL patternedLines)
{
    if (!constants || !programContext)
        return FALSE;
    CKFFUniformSink sink;
    CKFFInitUniformSink(&sink, constants, TRUE, FALSE);
    EmitPayloads(&sink, programContext, &textures, textures.ActiveStageCount, polygonDepthBias,
                 patternedLines);
    return sink.Failed ? FALSE : TRUE;
}

CKBOOL CKFFUniformEmitter::UploadUniform(CKFFConstantSet *constants, CKFFConstantBlock block,
                                         const void *data, CKDWORD vec4Count)
{
    if (!constants)
        return FALSE;
    if (CKFFSetConstants(constants, block, data, vec4Count) != CK_OK)
        return FALSE;
#if CKRE_ENABLE_FFP_DIAGNOSTICS
    m_Probes.OnUniform(block, vec4Count);
#endif
    return TRUE;
}
