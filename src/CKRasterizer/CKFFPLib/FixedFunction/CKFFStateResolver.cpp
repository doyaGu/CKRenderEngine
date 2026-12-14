#include "CKFFStateResolver.h"

#include "CKFFShaderABI.h"
#include "CKFFStageState.h"
#include "CKFFUniformState.h"
#include "CKVertexLayoutCache.h"

#include <string.h>

static CKBOOL CKFFShaderKeyLightingEnabled(const CKFFShaderKeyVS &vs)
{
    return (vs.Bits & (1ull << 13)) != 0 ? TRUE : FALSE;
}

static void CKFFShaderKeyMaterialSources(const CKFFShaderKeyVS &vs, float materialSource[4])
{
    materialSource[0] = (float)((vs.Bits >> 25) & 3u);
    materialSource[1] = (float)((vs.Bits >> 27) & 3u);
    materialSource[2] = (float)((vs.Bits >> 29) & 3u);
    materialSource[3] = (float)((vs.Bits >> 31) & 3u);
}

static CKBYTE CKFFResolverTexcoordComponentCount(CKDWORD count)
{
    if (count < 1 || count > 4)
        return 2;
    return (CKBYTE)count;
}

static CKDWORD CKFFResolverSamplerTypeFromTextureFlags(CKDWORD textureFlags)
{
    if ((textureFlags & CKRST_TEXTURE_CUBEMAP) != 0)
        return CKFF_SAMPLER_CUBE;
    if ((textureFlags & CKRST_TEXTURE_VOLUMEMAP) != 0)
        return CKFF_SAMPLER_VOLUME;
    if ((textureFlags & CKRST_TEXTURE_DEPTHSTENCIL) != 0)
        return CKFF_SAMPLER_DEPTH;
    return CKFF_SAMPLER_2D;
}

void CKFFStateResolver::BuildPreparedState(const CKFFStateStore &state, const CKDrawStateCache &drawState,
                                           CKFFPreparedState *out, CKDWORD dpFlags,
                                           CKDWORD activeTextureCount, CKDWORD formatFlags,
                                           const CKBYTE *texcoordComponentCounts, CKBOOL pointSprite)
{
    if (!out)
        return;
    CKFFInitPreparedState(out);
    CKFFStateDesc &stateDesc = out->StateDesc;
    out->ActiveTextureCount = activeTextureCount;
    if (out->ActiveTextureCount > CKFF_MAX_TEXTURE_STAGES)
        out->ActiveTextureCount = CKFF_MAX_TEXTURE_STAGES;
    for (CKDWORD stage = 0; stage < out->ActiveTextureCount; ++stage) {
        if (state.TextureHandles[stage] != 0)
            out->TextureBoundMask |= (1u << stage);
    }

    const bool hasFormat = formatFlags != 0;
    const bool positionT =
        hasFormat ? ((formatFlags & CKFF_VF_POSITIONT) != 0) : ((dpFlags & CKRST_DP_TRANSFORM) == 0);
    out->PositionT = positionT ? TRUE : FALSE;
    stateDesc.VS.SetPointSprite(pointSprite != FALSE);
    stateDesc.VS.SetGeometryExpansion(
        hasFormat && (formatFlags & CKFF_VF_POINTOFFSET) != 0,
        hasFormat && (formatFlags & (CKFF_VF_POINTOFFSET_WEIGHT | CKFF_VF_EDGEANTIALIAS_WEIGHT)) != 0,
        hasFormat && (formatFlags & CKFF_VF_EDGEANTIALIAS) != 0);

    // Vertex state description
    stateDesc.VS.SetHasPosition(!positionT);
    stateDesc.VS.SetHasPositionT(positionT);
    stateDesc.VS.SetHasNormal(hasFormat ? ((formatFlags & CKFF_VF_NORMAL) != 0)
                                        : ((dpFlags & CKRST_DP_LIGHT) != 0));
    stateDesc.VS.SetHasColor0(hasFormat ? ((formatFlags & CKFF_VF_COLOR0) != 0)
                                        : ((dpFlags & CKRST_DP_DIFFUSE) != 0));
    stateDesc.VS.SetHasColor1(hasFormat ? ((formatFlags & CKFF_VF_COLOR1) != 0)
                                        : ((dpFlags & CKRST_DP_SPECULAR) != 0));
    // Inactive stages retain CKFFVSStateDesc defaults. Their source
    // declarations and texgen state cannot be observed until the stage is
    // activated, which invalidates and rebuilds the prepared program.
    for (CKDWORD stage = 0; stage < out->ActiveTextureCount; ++stage) {
        stateDesc.VS.SetHasTexCoord(stage, hasFormat ? ((formatFlags & CKFF_VF_TEXCOORD(stage)) != 0)
                                                     : (out->ActiveTextureCount > (CKDWORD)stage));
        const CKDWORD packedTexcoord = state.StageStates[stage][CKRST_TSS_TEXCOORDINDEX];
        const CKDWORD transformFlags = state.StageStates[stage][CKRST_TSS_TEXTURETRANSFORMFLAGS];
        stateDesc.VS.SetTexCoordIndex(stage, pointSprite ? 0 : CKFFTexcoordIndex(packedTexcoord));
        stateDesc.VS.SetTextureTransformFlags(stage, pointSprite ? 0 : transformFlags);
        const CKDWORD componentCount = texcoordComponentCounts ? texcoordComponentCounts[stage] : 2;
        stateDesc.VS.SetTexcoordComponentCount(stage, CKFFResolverTexcoordComponentCount(componentCount));
        if (!positionT && !pointSprite) {
            const CKDWORD texgen = (packedTexcoord >> 16) & 0xFFFFu;
            const bool hasTransform = transformFlags != 0;
            stateDesc.VS.SetTexGen(stage, texgen, hasTransform);
        }
    }

    CKBOOL lighting = drawState.GetRenderState(VXRENDERSTATE_LIGHTING);
    CKBOOL specular = drawState.GetRenderState(VXRENDERSTATE_SPECULARENABLE);
    CKBOOL normalize = drawState.GetRenderState(VXRENDERSTATE_NORMALIZENORMALS);

    stateDesc.VS.SetLightingEnabled(!positionT && lighting && stateDesc.VS.GetHasNormal());
    out->LightingEnabled = stateDesc.VS.GetLightingEnabled() ? TRUE : FALSE;
    stateDesc.VS.SetSpecularEnabled(specular != 0);
    stateDesc.VS.SetNormalizeNormals(normalize != 0);
    stateDesc.VS.SetLocalViewer(stateDesc.VS.GetLightingEnabled() &&
                                drawState.GetRenderState(VXRENDERSTATE_LOCALVIEWER) != 0);
    stateDesc.VS.SetLightCount(stateDesc.VS.GetLightingEnabled() ? state.ActiveLightCount : 0);

    const CKFFVertexBlendState vertexBlend = CKFFResolveVertexBlendState(
        drawState.GetRenderState(VXRENDERSTATE_VERTEXBLEND),
        drawState.GetRenderState(VXRENDERSTATE_INDEXVBLENDENABLE) != 0, positionT ? 0 : formatFlags);
    stateDesc.VS.SetVertexBlendMode(vertexBlend.Mode);
    stateDesc.VS.SetVertexBlendIndexed(vertexBlend.Indexed != 0);
    // In tween mode the count field carries the two available input streams.
    stateDesc.VS.SetVertexBlendCount(vertexBlend.Mode == CKFF_VERTEX_BLEND_TWEEN
                                         ? (((formatFlags & CKFF_VF_TWEENPOSITION) != 0 ? 1u : 0u) |
                                            ((formatFlags & CKFF_VF_TWEENNORMAL) != 0 ? 2u : 0u))
                                         : vertexBlend.Count);

    const CKBOOL colorVertex = drawState.GetRenderState(VXRENDERSTATE_COLORVERTEX);
    const CKDWORD diffuseSource =
        CKFFResolveMaterialSource(stateDesc.VS.GetLightingEnabled(), colorVertex,
                                  drawState.GetRenderState(VXRENDERSTATE_DIFFUSEFROMVERTEX), dpFlags,
                                  CKRST_DP_DIFFUSE, CKFF_MS_COLOR0);
    const CKDWORD ambientSource =
        CKFFResolveMaterialSource(stateDesc.VS.GetLightingEnabled(), colorVertex,
                                  drawState.GetRenderState(VXRENDERSTATE_AMBIENTFROMVERTEX), dpFlags,
                                  CKRST_DP_DIFFUSE, CKFF_MS_COLOR0);
    const CKDWORD specularSource =
        CKFFResolveMaterialSource(stateDesc.VS.GetLightingEnabled(), colorVertex,
                                  drawState.GetRenderState(VXRENDERSTATE_SPECULARFROMVERTEX), dpFlags,
                                  CKRST_DP_SPECULAR, CKFF_MS_COLOR1);
    const CKDWORD emissiveSource =
        CKFFResolveMaterialSource(stateDesc.VS.GetLightingEnabled(), colorVertex,
                                  drawState.GetRenderState(VXRENDERSTATE_EMISSIVEFROMVERTEX), dpFlags,
                                  CKRST_DP_DIFFUSE, CKFF_MS_COLOR0);

    stateDesc.VS.SetDiffuseSource(diffuseSource);
    stateDesc.VS.SetAmbientSource(ambientSource);
    stateDesc.VS.SetSpecularSource(specularSource);
    stateDesc.VS.SetEmissiveSource(emissiveSource);
    out->MaterialSource[0] = (float)diffuseSource;
    out->MaterialSource[1] = (float)ambientSource;
    out->MaterialSource[2] = (float)specularSource;
    out->MaterialSource[3] = (float)emissiveSource;

    // Fog
    CKBOOL fogEnable = drawState.GetRenderState(VXRENDERSTATE_FOGENABLE);
    if (fogEnable) {
        CKDWORD vertexFogMode = drawState.GetRenderState(VXRENDERSTATE_FOGVERTEXMODE);
        CKDWORD pixelFogMode = drawState.GetRenderState(VXRENDERSTATE_FOGPIXELMODE);
        if (pixelFogMode != VXFOG_NONE)
            vertexFogMode = VXFOG_NONE;
        stateDesc.VS.SetFogMode(vertexFogMode);
        stateDesc.VS.SetRangeFog(drawState.GetRenderState(VXRENDERSTATE_RANGEFOGENABLE) != 0);
        stateDesc.VS.SetPixelFog(pixelFogMode != VXFOG_NONE);
        stateDesc.FS.SetVertexFogMode(vertexFogMode);
        stateDesc.FS.SetPixelFogMode(pixelFogMode);
        stateDesc.FS.SetRangeFog(drawState.GetRenderState(VXRENDERSTATE_RANGEFOGENABLE) != 0);
    }

    // Fragment state description mirrors the active fixed-function texture-stage state.
    for (CKDWORD stage = 0; stage < out->ActiveTextureCount; ++stage) {
        const uint64_t stateSetMask = state.StageStateSetMasks[stage];
        const bool hasTexture = state.TextureHandles[stage] != 0;
        const CKDWORD colorOp = CKFFResolveStageColorOp(state.StageStates[stage], true, hasTexture);
        const CKDWORD alphaOp = CKFFResolveStageAlphaOp(state.StageStates[stage], true, hasTexture);
        stateDesc.FS.SetStageColorOp(stage, colorOp);
        stateDesc.FS.SetStageColorArg0(stage,
                                       CKFFResolveStageColorArg0(state.StageStates[stage], stateSetMask));
        stateDesc.FS.SetStageColorArg1(
            stage, CKFFResolveStageColorArg1(state.StageStates[stage], hasTexture, stateSetMask));
        stateDesc.FS.SetStageColorArg2(stage,
                                       CKFFResolveStageColorArg2(state.StageStates[stage], stateSetMask));
        // A bump op on the alpha channel is invalid in D3D; it approximates to
        // SELECTARG1 (spec appendix D). The pipeline reports it per draw.
        stateDesc.FS.SetStageAlphaOp(
            stage, (alphaOp == CKRST_TOP_BUMPENVMAP || alphaOp == CKRST_TOP_BUMPENVMAPLUMINANCE)
                       ? (CKDWORD)CKRST_TOP_SELECTARG1
                       : alphaOp);
        stateDesc.FS.SetStageAlphaArg0(stage,
                                       CKFFResolveStageAlphaArg0(state.StageStates[stage], stateSetMask));
        stateDesc.FS.SetStageAlphaArg1(
            stage, CKFFResolveStageAlphaArg1(state.StageStates[stage], hasTexture, stateSetMask));
        stateDesc.FS.SetStageAlphaArg2(stage,
                                       CKFFResolveStageAlphaArg2(state.StageStates[stage], stateSetMask));
        stateDesc.FS.SetStageResultIsTemp(
            stage, CKFFBaseTextureArg(CKFFResolveStageResultArg(state.StageStates[stage], stateSetMask)) ==
                       CKRST_TA_TEMP);
        stateDesc.FS.SetStageProjectedSampler(
            stage, !pointSprite && (state.StageStates[stage][CKRST_TSS_TEXTURETRANSFORMFLAGS] &
                                    CKRST_TTF_PROJECTED) != 0);
        stateDesc.FS.SetStageSamplerType(
            stage, CKFFResolverSamplerTypeFromTextureFlags(state.TextureFlags[stage]));
        stateDesc.FS.SetStageSamplerCompareFunc(stage, state.StageStates[stage][CKRST_TSS_COMPAREFUNC]);
        stateDesc.FS.SetStageMirrorOnceMask(
            stage, CKFFResolveMirrorOnceAddressMask(state.StageStates[stage]) >> 9);

        if (colorOp == CKRST_TOP_DISABLE)
            break;
    }

    stateDesc.FS.SetSpecularAdd(specular != 0);
    stateDesc.FS.SetFogEnabled(fogEnable != 0);
    stateDesc.FS.SetFlatShade(drawState.GetRenderState(VXRENDERSTATE_SHADEMODE) == VXSHADE_FLAT);
    stateDesc.FS.SetDitherEnabled(drawState.GetRenderState(VXRENDERSTATE_DITHERENABLE) != 0);
    stateDesc.FS.SetColorTargetFormat((CKDWORD)state.ColorTargetFormat);

    CKBOOL alphaTest = drawState.GetRenderState(VXRENDERSTATE_ALPHATESTENABLE);
    if (alphaTest) {
        stateDesc.FS.SetAlphaTestEnabled(true);
        stateDesc.FS.SetAlphaFunc(drawState.GetRenderState(VXRENDERSTATE_ALPHAFUNC));
    }
    stateDesc.VS.SetVertexClipping(drawState.GetRenderState(VXRENDERSTATE_CLIPPING) != 0 &&
                                   drawState.GetRenderState(VXRENDERSTATE_CLIPPLANEENABLE) != 0);
}

CKDWORD CKFFStateResolver::BuildDrawParams(const CKFFStateStore &state, const CKDrawStateCache &drawState,
                                           float (*drawParams)[4], const CKFFLightData *viewLights,
                                           int packedLightCount, const CKFFUniformEmissionContext *context)
{
    if (!context || !context->ProgramContext)
        return 0;
    const CKFFShaderKey &shaderKey = context->ProgramContext->ShaderKey;
    memset(drawParams, 0, sizeof(float) * CKFF_DRAW_PARAM_VEC4_COUNT * 4);
    memcpy(drawParams[0], state.MaterialConstants.Diffuse, sizeof(drawParams[0]));
    memcpy(drawParams[1], state.MaterialConstants.Ambient, sizeof(drawParams[1]));
    memcpy(drawParams[2], state.MaterialConstants.Specular, sizeof(drawParams[2]));
    memcpy(drawParams[3], state.MaterialConstants.Emissive, sizeof(drawParams[3]));
    // Emissive alpha never contributes to fixed-function output alpha.
    drawParams[CKFF_DRAW_PARAM_MATERIAL_EMISSIVE][3] = 0.0f;
    drawParams[CKFF_DRAW_PARAM_MATERIAL_POWER][0] = state.MaterialConstants.Power;
    CKDWORD zBias = drawState.GetRenderState(VXRENDERSTATE_ZBIAS);
    if (zBias > 16u)
        zBias = 16u;
    drawParams[CKFF_DRAW_PARAM_MATERIAL_POWER][1] =
        context->PolygonDepthBias ? (float)zBias * CKFFDepthBiasUnit(state.DepthBiasFormat) : 0.0f;
    drawParams[CKFF_DRAW_PARAM_MATERIAL_POWER][2] =
        drawState.GetRenderState(VXRENDERSTATE_TEXTUREPERSPECTIVE) ? 0.0f : 1.0f;
    drawParams[CKFF_DRAW_PARAM_MATERIAL_POWER][3] =
        shaderKey.VS.GetEdgeAntialias()
            ? (shaderKey.VS.GetExpansionUsesWeight() ? 4.0f : 3.0f)
            : (shaderKey.VS.GetPointOffset() ? (shaderKey.VS.GetExpansionUsesWeight() ? 2.0f : 1.0f)
                                             : 0.0f);
    float materialSource[4];
    CKFFShaderKeyMaterialSources(shaderKey.VS, materialSource);
    memcpy(drawParams[CKFF_DRAW_PARAM_MATERIAL_SOURCES], materialSource,
           sizeof(drawParams[CKFF_DRAW_PARAM_MATERIAL_SOURCES]));
    drawParams[CKFF_DRAW_PARAM_LIGHT_FLAGS][2] =
        drawState.GetRenderState(VXRENDERSTATE_RANGEFOGENABLE) ? 1.0f : 0.0f;
    if (context->LightingEnabled) {
        CKDWORD ambientColor = drawState.GetRenderState(VXRENDERSTATE_AMBIENT);
        float ambientColorF[4];
        CKFFPackColorARGB(ambientColor, ambientColorF);
        const CKBOOL lightingEnabled = CKFFShaderKeyLightingEnabled(shaderKey.VS);
        drawParams[CKFF_DRAW_PARAM_LIGHTING][0] = lightingEnabled ? (float)packedLightCount : -1.0f;
        drawParams[CKFF_DRAW_PARAM_LIGHTING][1] = ambientColorF[0];
        drawParams[CKFF_DRAW_PARAM_LIGHTING][2] = ambientColorF[1];
        drawParams[CKFF_DRAW_PARAM_LIGHTING][3] = ambientColorF[2];
        drawParams[CKFF_DRAW_PARAM_LIGHT_FLAGS][0] =
            lightingEnabled && drawState.GetRenderState(VXRENDERSTATE_LOCALVIEWER) ? 1.0f : 0.0f;
        drawParams[CKFF_DRAW_PARAM_LIGHT_FLAGS][1] =
            drawState.GetRenderState(VXRENDERSTATE_NORMALIZENORMALS) ? 1.0f : 0.0f;
        if (packedLightCount == 1 && viewLights) {
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 0], viewLights[0].Position,
                   sizeof(drawParams[0]));
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 1], viewLights[0].Direction,
                   sizeof(drawParams[0]));
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 2], viewLights[0].Diffuse,
                   sizeof(drawParams[0]));
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 3], viewLights[0].Specular,
                   sizeof(drawParams[0]));
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 4], viewLights[0].Ambient,
                   sizeof(drawParams[0]));
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 5], viewLights[0].Attenuation,
                   sizeof(drawParams[0]));
            memcpy(drawParams[CKFF_DRAW_PARAM_INLINE_LIGHT_BASE + 6], viewLights[0].SpotParams,
                   sizeof(drawParams[0]));
            drawParams[CKFF_DRAW_PARAM_LIGHT_FLAGS][3] = 1.0f;
        }
    }
    drawParams[CKFF_DRAW_PARAM_ALPHA][0] =
        (float)CKFFAlphaRefByte(drawState.GetRenderState(VXRENDERSTATE_ALPHAREF));
    drawParams[CKFF_DRAW_PARAM_ALPHA][1] =
        drawState.GetRenderState(VXRENDERSTATE_ALPHATESTENABLE)
            ? CKFFPackAlphaFuncPrecision(drawState.GetRenderState(VXRENDERSTATE_ALPHAFUNC),
                                         state.AlphaTestPrecision)
            : 0.0f;
    drawParams[CKFF_DRAW_PARAM_ALPHA][2] =
        drawState.GetRenderState(VXRENDERSTATE_SPECULARENABLE) ? 1.0f : 0.0f;
    drawParams[CKFF_DRAW_PARAM_ALPHA][3] = (float)context->PixelFogMode;

    CKDWORD tf = drawState.GetRenderState(VXRENDERSTATE_TEXTUREFACTOR);
    CKFFPackColorARGB(tf, drawParams[CKFF_DRAW_PARAM_TEXTURE_FACTOR]);

    drawParams[CKFF_DRAW_PARAM_FOG][0] = CKFFReadFloatRenderState(drawState, VXRENDERSTATE_FOGSTART, 0.0f);
    drawParams[CKFF_DRAW_PARAM_FOG][1] = CKFFReadFloatRenderState(drawState, VXRENDERSTATE_FOGEND, 1.0f);
    drawParams[CKFF_DRAW_PARAM_FOG][2] =
        CKFFReadFloatRenderState(drawState, VXRENDERSTATE_FOGDENSITY, 1.0f);
    drawParams[CKFF_DRAW_PARAM_FOG][3] = (float)context->VertexFogMode;

    CKDWORD fogColor = drawState.GetRenderState(VXRENDERSTATE_FOGCOLOR);
    CKFFPackColorARGB(fogColor, drawParams[CKFF_DRAW_PARAM_FOG_COLOR]);
    drawParams[CKFF_DRAW_PARAM_FOG_COLOR][3] = 0.0f;
    drawParams[CKFF_DRAW_PARAM_TWEEN][0] =
        CKFFReadFloatRenderState(drawState, VXRENDERSTATE_TWEENFACTOR, 0.0f);
    // Vertex blend mode, weight count (or tween stream mask) and indexing come
    // from the shader key so the shader sees the validated input layout.
    drawParams[CKFF_DRAW_PARAM_TWEEN][1] = (float)((shaderKey.VS.Bits >> 35) & 3u);
    drawParams[CKFF_DRAW_PARAM_TWEEN][2] = (float)((shaderKey.VS.Bits >> 38) & 3u);
    drawParams[CKFF_DRAW_PARAM_TWEEN][3] = ((shaderKey.VS.Bits >> 37) & 1u) ? 1.0f : 0.0f;
    if (context->PatternedLines) {
        const CKDWORD packed = drawState.GetRenderState(VXRENDERSTATE_LINEPATTERN);
        drawParams[CKFF_DRAW_PARAM_MATERIAL_EMISSIVE][3] = (float)(packed >> 16);
        drawParams[CKFF_DRAW_PARAM_FOG_COLOR][3] = (float)(packed & 0xffffu);
    }
    // The uber shader reads every draw parameter slot.
    return CKFF_DRAW_PARAM_VEC4_COUNT;
}
