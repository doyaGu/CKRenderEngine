#ifndef CKFFPROGRAM_H
#define CKFFPROGRAM_H

#include "CKFFShaderKey.h"
#include "CKFFFragmentProgram.h"

enum CKFFProgramVariant {
    CKFF_PROGRAM_3D = 0,
    CKFF_PROGRAM_3D_CLIP = 1,
    CKFF_PROGRAM_POSITIONT = 2,
    CKFF_PROGRAM_POSITIONT_CLIP = 3,
    CKFF_PROGRAM_VARIANT_COUNT = 4
};

// Shader selection produced by fixed-function state resolution. Native
// shader and program objects are deliberately absent.
struct CKFFProgramContext {
    CKFFShaderKey ShaderKey;
    CKFFFragmentProgram FragmentProgram;
    CKFFSamplerLayoutPlan SamplerLayoutPlan;

    CKFFProgramContext()
        : ShaderKey(), FragmentProgram(), SamplerLayoutPlan() {}
};

// On Apple GPUs even an untaken discard changes the implicit cube LOD
// along triangle edges. Only specialize draws that cannot reject a fragment.
inline bool CKFFCubeWithoutDiscard(const CKFFShaderKey &key)
{
    return !key.FS.AlphaTestEnable && !key.VS.GetEdgeAntialias() &&
           key.FS.LastActiveTextureStage == 0 && key.FS.Stages[0].HasTexture &&
           key.FS.Stages[0].SamplerType == CKFF_SAMPLER_CUBE;
}

inline void CKFFInitProgramContext(CKFFProgramContext *context,
                                   const CKFFShaderKey &key,
                                   const CKFFFragmentProgram &fragmentProgram,
                                   const CKFFSamplerLayoutPlan &samplerLayoutPlan)
{
    if (!context)
        return;
    context->ShaderKey = key;
    context->FragmentProgram = fragmentProgram;
    context->SamplerLayoutPlan = samplerLayoutPlan;
}

#endif // CKFFPROGRAM_H
