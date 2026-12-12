#include "CKFFShaderKey.h"

#include "CKFFShaderABI.h"
#include "CKFFStageState.h"
#include "CKRasterizerContextEnums.h"

#include <string.h>

static size_t HashCombine(size_t seed, size_t value) {
    return seed ^ (value + 0x9e3779b9u + (seed << 6) + (seed >> 2));
}

static uint32_t DefaultTexcoordDeclMask() {
    uint32_t mask = 0;
    for (CKDWORD stage = 0; stage < CKFF_STATE_DESC_TEXTURE_STAGES; ++stage)
        mask |= (2u << (stage * 3));
    return mask;
}

CKFFShaderKeyVS::CKFFShaderKeyVS()
    : Bits(0), VertexTexcoordDeclMask(DefaultTexcoordDeclMask()), TexGen{}, TexCoordIndex{}, TexTransformFlags{} {
    for (CKDWORD stage = 0; stage < CKFF_STATE_DESC_TEXTURE_STAGES; ++stage)
        TexCoordIndex[stage] = (uint8_t)stage;
}

CKFFShaderKeyVS::CKFFShaderKeyVS(const CKFFVSStateDesc &desc)
    : Bits(desc.bits), VertexTexcoordDeclMask(desc.VertexTexcoordDeclMask), TexGen{}, TexCoordIndex{}, TexTransformFlags{} {
    memcpy(TexGen, desc.TexGen, sizeof(TexGen));
    memcpy(TexCoordIndex, desc.TexCoordIndex, sizeof(TexCoordIndex));
    memcpy(TexTransformFlags, desc.TexTransformFlags, sizeof(TexTransformFlags));
}

bool CKFFShaderKeyVS::operator==(const CKFFShaderKeyVS &other) const {
    return Bits == other.Bits &&
           VertexTexcoordDeclMask == other.VertexTexcoordDeclMask &&
           memcmp(TexGen, other.TexGen, sizeof(TexGen)) == 0 &&
           memcmp(TexCoordIndex, other.TexCoordIndex, sizeof(TexCoordIndex)) == 0 &&
           memcmp(TexTransformFlags, other.TexTransformFlags, sizeof(TexTransformFlags)) == 0;
}

CKFFShaderKeyFS::CKFFShaderKeyFS()
    : Stages{}, LastActiveTextureStage(0), AlphaFunc(0), VertexFogMode(0), PixelFogMode(0),
      GlobalSpecularEnable(false), AlphaTestEnable(false), FogEnable(false), RangeFog(false),
      FlatShade(false), DitherEnable(false), ColorTargetFormat(CKFF_COLOR_TARGET_RGBA8) {}

bool CKFFShaderKeyFS::operator==(const CKFFShaderKeyFS &other) const {
    if (LastActiveTextureStage != other.LastActiveTextureStage ||
        AlphaFunc != other.AlphaFunc ||
        VertexFogMode != other.VertexFogMode ||
        PixelFogMode != other.PixelFogMode ||
        GlobalSpecularEnable != other.GlobalSpecularEnable ||
        AlphaTestEnable != other.AlphaTestEnable ||
        FogEnable != other.FogEnable ||
        RangeFog != other.RangeFog ||
        FlatShade != other.FlatShade ||
        DitherEnable != other.DitherEnable ||
        ColorTargetFormat != other.ColorTargetFormat)
        return false;
    for (CKDWORD stage = 0; stage < CKFF_STATE_DESC_TEXTURE_STAGES; ++stage) {
        const CKFFShaderKeyFSStage &a = Stages[stage];
        const CKFFShaderKeyFSStage &b = other.Stages[stage];
        if (a.ColorOp != b.ColorOp ||
            a.ColorArg0 != b.ColorArg0 ||
            a.ColorArg1 != b.ColorArg1 ||
            a.ColorArg2 != b.ColorArg2 ||
            a.AlphaOp != b.AlphaOp ||
            a.AlphaArg0 != b.AlphaArg0 ||
            a.AlphaArg1 != b.AlphaArg1 ||
            a.AlphaArg2 != b.AlphaArg2 ||
            a.ResultIsTemp != b.ResultIsTemp ||
            a.HasTexture != b.HasTexture ||
            a.ProjectedSampler != b.ProjectedSampler ||
            a.SamplerType != b.SamplerType ||
            a.SamplerCompareFunc != b.SamplerCompareFunc ||
            a.MirrorOnceMask != b.MirrorOnceMask)
            return false;
    }
    return true;
}

size_t CKFFShaderKeyHash::operator()(const CKFFShaderKey &key) const {
    size_t seed = (size_t)key.VS.Bits;
    seed = HashCombine(seed, key.VS.VertexTexcoordDeclMask);
    for (uint8_t texGen : key.VS.TexGen)
        seed = HashCombine(seed, texGen);
    for (uint8_t texCoordIndex : key.VS.TexCoordIndex)
        seed = HashCombine(seed, texCoordIndex);
    for (uint16_t texTransformFlags : key.VS.TexTransformFlags)
        seed = HashCombine(seed, texTransformFlags);
    seed = HashCombine(seed, key.FS.LastActiveTextureStage);
    seed = HashCombine(seed, key.FS.AlphaFunc);
    seed = HashCombine(seed, key.FS.VertexFogMode);
    seed = HashCombine(seed, key.FS.PixelFogMode);
    seed = HashCombine(seed, key.FS.GlobalSpecularEnable ? 1u : 0u);
    seed = HashCombine(seed, key.FS.AlphaTestEnable ? 1u : 0u);
    seed = HashCombine(seed, key.FS.FogEnable ? 1u : 0u);
    seed = HashCombine(seed, key.FS.RangeFog ? 1u : 0u);
    seed = HashCombine(seed, key.FS.FlatShade ? 1u : 0u);
    seed = HashCombine(seed, key.FS.DitherEnable ? 1u : 0u);
    seed = HashCombine(seed, key.FS.ColorTargetFormat);
    for (const CKFFShaderKeyFSStage &stage : key.FS.Stages) {
        seed = HashCombine(seed, stage.ColorOp);
        seed = HashCombine(seed, stage.ColorArg0);
        seed = HashCombine(seed, stage.ColorArg1);
        seed = HashCombine(seed, stage.ColorArg2);
        seed = HashCombine(seed, stage.AlphaOp);
        seed = HashCombine(seed, stage.AlphaArg0);
        seed = HashCombine(seed, stage.AlphaArg1);
        seed = HashCombine(seed, stage.AlphaArg2);
        seed = HashCombine(seed, stage.ResultIsTemp ? 1u : 0u);
        seed = HashCombine(seed, stage.HasTexture ? 1u : 0u);
        seed = HashCombine(seed, stage.ProjectedSampler ? 1u : 0u);
        seed = HashCombine(seed, stage.SamplerType);
        seed = HashCombine(seed, stage.SamplerCompareFunc);
        seed = HashCombine(seed, stage.MirrorOnceMask);
    }
    return seed;
}

CKDWORD CKFFShaderKeyArgsMask(CKDWORD op) {
    switch (op) {
    case CKRST_TOP_DISABLE:
        return 0b000u;
    case CKRST_TOP_SELECTARG1:
    case CKRST_TOP_PREMODULATE:
        return 0b010u;
    case CKRST_TOP_SELECTARG2:
        return 0b100u;
    case CKRST_TOP_MULTIPLYADD:
    case CKRST_TOP_LERP:
        return 0b111u;
    default:
        return 0b110u;
    }
}

bool CKFFShaderKeyArgUsesTexture(CKDWORD arg) {
    return CKFFBaseTextureArg(arg) == CKRST_TA_TEXTURE;
}

static bool CKFFShaderKeyOpUsesArg(CKDWORD op, CKDWORD arg0, CKDWORD arg1,
                                   CKDWORD arg2, CKDWORD targetArg) {
    const CKDWORD mask = CKFFShaderKeyArgsMask(op);
    return ((mask & 0b001u) != 0 && CKFFBaseTextureArg(arg0) == targetArg) ||
           ((mask & 0b010u) != 0 && CKFFBaseTextureArg(arg1) == targetArg) ||
           ((mask & 0b100u) != 0 && CKFFBaseTextureArg(arg2) == targetArg);
}

// On Apple GPUs, both an untaken discard and the set of live interpolants
// affect which triangles share a derivative quad. Only drop inputs which
// the draw cannot read, including specular used by either combiner.
CKFFCubeProgram CKFFSelectCubeProgram(const CKFFShaderKey &key, bool perspective) {
    const auto &fs = key.FS;
    const auto &stage = fs.Stages[0];
    if (fs.AlphaTestEnable || key.VS.GetEdgeAntialias() || fs.LastActiveTextureStage != 0 ||
        !stage.HasTexture || stage.SamplerType != CKFF_SAMPLER_CUBE)
        return CKFFCubeProgram::General;
    if (!perspective || fs.FlatShade || fs.FogEnable || fs.GlobalSpecularEnable ||
        CKFFShaderKeyOpUsesArg(stage.ColorOp, stage.ColorArg0, stage.ColorArg1, stage.ColorArg2, CKRST_TA_SPECULAR) ||
        CKFFShaderKeyOpUsesArg(stage.AlphaOp, stage.AlphaArg0, stage.AlphaArg1, stage.AlphaArg2, CKRST_TA_SPECULAR))
        return CKFFCubeProgram::NoDiscard;
    return CKFFCubeProgram::Compact;
}

bool CKFFShaderKeyStageUsesTexture(const CKFFShaderKeyFSStage &stage,
                                   CKDWORD previousColorOp,
                                   CKDWORD previousAlphaOp) {
    if (stage.ColorOp == CKRST_TOP_BUMPENVMAP ||
        stage.ColorOp == CKRST_TOP_BUMPENVMAPLUMINANCE) {
        return true;
    }
    if (CKFFShaderKeyOpUsesArg(stage.ColorOp, stage.ColorArg0,
                               stage.ColorArg1, stage.ColorArg2,
                               CKRST_TA_TEXTURE) ||
        CKFFShaderKeyOpUsesArg(stage.AlphaOp, stage.AlphaArg0,
                               stage.AlphaArg1, stage.AlphaArg2,
                               CKRST_TA_TEXTURE)) {
        return true;
    }
    if (previousColorOp == CKRST_TOP_PREMODULATE &&
        CKFFShaderKeyOpUsesArg(stage.ColorOp, stage.ColorArg0,
                               stage.ColorArg1, stage.ColorArg2,
                               CKRST_TA_CURRENT)) {
        return true;
    }
    return previousAlphaOp == CKRST_TOP_PREMODULATE &&
           CKFFShaderKeyOpUsesArg(stage.AlphaOp, stage.AlphaArg0,
                                  stage.AlphaArg1, stage.AlphaArg2,
                                  CKRST_TA_CURRENT);
}

CKFFShaderKeyFS CKFFBuildShaderKeyFS(const CKFFFSStateDesc &desc, CKDWORD textureBoundMask) {
    CKFFShaderKeyFS key;
    key.GlobalSpecularEnable = desc.GetSpecularAdd();
    key.AlphaTestEnable = desc.GetAlphaTestEnabled();
    key.AlphaFunc = key.AlphaTestEnable ? desc.GetAlphaFunc() : 0;
    key.FogEnable = desc.GetFogEnabled();
    key.VertexFogMode = key.FogEnable ? desc.GetVertexFogMode() : 0;
    key.PixelFogMode = key.FogEnable ? desc.GetPixelFogMode() : 0;
    key.RangeFog = key.FogEnable && desc.GetRangeFog();
    key.FlatShade = desc.GetFlatShade();
    key.DitherEnable = desc.GetDitherEnabled();
    key.ColorTargetFormat = desc.GetColorTargetFormat();

    CKDWORD activeCount = 0;
    CKDWORD previousColorOp = 0;
    CKDWORD previousAlphaOp = 0;
    for (CKDWORD stage = 0; stage < CKFF_STATE_DESC_TEXTURE_STAGES; ++stage) {
        CKFFShaderKeyFSStage &dst = key.Stages[stage];
        dst.ColorOp = desc.GetStageColorOp(stage);
        dst.ColorArg0 = desc.GetStageColorArg0(stage);
        dst.ColorArg1 = desc.GetStageColorArg1(stage);
        dst.ColorArg2 = desc.GetStageColorArg2(stage);
        dst.AlphaOp = desc.GetStageAlphaOp(stage);
        dst.AlphaArg0 = desc.GetStageAlphaArg0(stage);
        dst.AlphaArg1 = desc.GetStageAlphaArg1(stage);
        dst.AlphaArg2 = desc.GetStageAlphaArg2(stage);
        dst.ResultIsTemp = desc.GetStageResultIsTemp(stage);
        dst.ProjectedSampler = desc.GetStageProjectedSampler(stage);
        dst.SamplerType = desc.GetStageSamplerType(stage);
        dst.SamplerCompareFunc = desc.GetStageSamplerCompareFunc(stage);
        dst.MirrorOnceMask = desc.GetStageMirrorOnceMask(stage);

        if (dst.ColorOp == 0 || dst.ColorOp == CKRST_TOP_DISABLE)
            break;

        dst.HasTexture = CKFFShaderKeyStageUsesTexture(
                             dst, previousColorOp, previousAlphaOp) &&
                         ((textureBoundMask & (1u << stage)) != 0);
        if (!dst.HasTexture) {
            dst.ProjectedSampler = false;
            dst.SamplerType = CKFF_SAMPLER_2D;
            dst.SamplerCompareFunc = CKRST_COMPARE_NONE;
            dst.MirrorOnceMask = 0;
        }

        activeCount = stage + 1;
        previousColorOp = dst.ColorOp;
        previousAlphaOp = dst.AlphaOp;
    }

    if (activeCount > 0)
        key.LastActiveTextureStage = activeCount - 1;

    return key;
}

CKFFSamplerLayoutPlan CKFFBuildSamplerLayoutPlan(const CKFFShaderKeyFS &key) {
    CKFFSamplerLayoutPlan plan;
    CKDWORD cubeCount = 0;
    CKDWORD volumeCount = 0;
    CKDWORD comparison2DCount = 0;
    for (CKDWORD stage = 0; stage < CKFF_STATE_DESC_TEXTURE_STAGES; ++stage) {
        if (!key.Stages[stage].HasTexture)
            continue;
        plan.SampledStageMask |= (CKBYTE)(1u << stage);
        if (key.Stages[stage].SamplerType == CKFF_SAMPLER_CUBE)
            ++cubeCount;
        else if (key.Stages[stage].SamplerType == CKFF_SAMPLER_VOLUME)
            ++volumeCount;
        else if (key.Stages[stage].SamplerType == CKFF_SAMPLER_DEPTH &&
                 key.Stages[stage].SamplerCompareFunc != CKRST_COMPARE_NONE)
            ++comparison2DCount;
    }
    if (cubeCount > CKFF_NARROW_SAMPLER_COUNT)
        plan.Layout = CKFF_SAMPLER_LAYOUT_WIDE_CUBE;
    else if (volumeCount > CKFF_NARROW_SAMPLER_COUNT)
        plan.Layout = CKFF_SAMPLER_LAYOUT_WIDE_VOLUME;
    plan.CompareSamplerCount = (CKBYTE)comparison2DCount;

    CKDWORD comparison2DOrdinal = 0;
    CKDWORD ordinary2DOrdinal = comparison2DCount;
    CKDWORD cubeOrdinal = 0;
    CKDWORD volumeOrdinal = 0;
    for (CKDWORD stage = 0; stage < CKFF_STATE_DESC_TEXTURE_STAGES; ++stage) {
        const CKFFShaderKeyFSStage &stageKey = key.Stages[stage];
        if (!stageKey.HasTexture)
            continue;

        CKDWORD ordinal = 0;
        if (stageKey.SamplerType == CKFF_SAMPLER_CUBE) {
            ordinal = cubeOrdinal++;
        } else if (stageKey.SamplerType == CKFF_SAMPLER_VOLUME) {
            ordinal = volumeOrdinal++;
        } else if (stageKey.SamplerType == CKFF_SAMPLER_DEPTH &&
                   stageKey.SamplerCompareFunc != CKRST_COMPARE_NONE) {
            ordinal = comparison2DOrdinal++;
        } else if (comparison2DCount == 0 &&
                   plan.Layout == CKFF_SAMPLER_LAYOUT_WIDE_2D) {
            // D3D12 requires the common wide-2D shader to select resources by
            // logical texture stage. Preserve that sparse static placement.
            ordinal = stage;
        } else {
            ordinal = ordinary2DOrdinal++;
        }
        plan.Stages[stage].Ordinal = (CKBYTE)ordinal;
        plan.Stages[stage].NativeSlot = (CKBYTE)CKFFSamplerSlot(
            stageKey.SamplerType, ordinal, plan.Layout);
    }
    return plan;
}

CKFFShaderKey CKFFBuildShaderKey(const CKFFStateDesc &desc, CKDWORD textureBoundMask) {
    CKFFShaderKey key;
    key.VS = CKFFShaderKeyVS(desc.VS);
    key.FS = CKFFBuildShaderKeyFS(desc.FS, textureBoundMask);
    return key;
}

CKFFFragmentProgram CKFFBuildFragmentProgram(
    const CKFFShaderKeyFS &key,
    const CKFFSamplerLayoutPlan &samplerLayoutPlan) {
    CKFFFragmentProgram program;
    program.Set(CKFF_FRAGMENT_PROGRAM_LAST_ACTIVE_TEXTURE_STAGE, key.LastActiveTextureStage);
    program.Set(CKFF_FRAGMENT_PROGRAM_GLOBAL_SPECULAR_ENABLED, key.GlobalSpecularEnable ? 1u : 0u);
    program.Set(CKFF_FRAGMENT_PROGRAM_ALPHA_TEST_ENABLED, key.AlphaTestEnable ? 1u : 0u);
    program.Set(CKFF_FRAGMENT_PROGRAM_ALPHA_FUNC, key.AlphaFunc);
    program.Set(CKFF_FRAGMENT_PROGRAM_FOG_ENABLED, key.FogEnable ? 1u : 0u);
    program.Set(CKFF_FRAGMENT_PROGRAM_VERTEX_FOG_MODE, key.VertexFogMode);
    program.Set(CKFF_FRAGMENT_PROGRAM_PIXEL_FOG_MODE, key.PixelFogMode);
    program.Set(CKFF_FRAGMENT_PROGRAM_RANGE_FOG, key.RangeFog ? 1u : 0u);
    program.Set(CKFF_FRAGMENT_PROGRAM_FLAT_SHADE, key.FlatShade ? 1u : 0u);
    const CKDWORD stageCount =
        key.LastActiveTextureStage < CKFF_STATE_DESC_TEXTURE_STAGES
            ? key.LastActiveTextureStage + 1
            : CKFF_STATE_DESC_TEXTURE_STAGES;
    for (CKDWORD stage = 0; stage < stageCount; ++stage) {
        const CKFFShaderKeyFSStage &src = key.Stages[stage];
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_COLOR_OP, src.ColorOp);
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_COLOR_ARG0, CKFFFragmentProgram::RepackArg(src.ColorArg0));
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_COLOR_ARG1, CKFFFragmentProgram::RepackArg(src.ColorArg1));
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_COLOR_ARG2, CKFFFragmentProgram::RepackArg(src.ColorArg2));
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_ALPHA_OP, src.AlphaOp);
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_ALPHA_ARG0, CKFFFragmentProgram::RepackArg(src.AlphaArg0));
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_ALPHA_ARG1, CKFFFragmentProgram::RepackArg(src.AlphaArg1));
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_ALPHA_ARG2, CKFFFragmentProgram::RepackArg(src.AlphaArg2));
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_RESULT_IS_TEMP, src.ResultIsTemp ? 1u : 0u);
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_SAMPLER_TYPE, src.SamplerType & 3u);
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_PROJECTED, src.ProjectedSampler ? 1u : 0u);
        program.SetStage(stage, CKFF_FRAGMENT_PROGRAM_STAGE_SAMPLER_COMPARE_FUNC, src.SamplerCompareFunc & 0xFu);
        program.SetSamplerOrdinal(stage, samplerLayoutPlan.Stages[stage].Ordinal);
    }

    return program;
}
