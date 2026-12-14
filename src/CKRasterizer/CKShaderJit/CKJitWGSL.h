#pragma once
#include "CKJitIR.h"
#include <string>

struct CKJitWGSLLayout {
    uint32_t rows[2][CKJIT_MAX_UNIFORM_BUFFERS]{};
    uint32_t totalRows = 0;
    uint8_t attributes[16]{};
    float defaults[16][4]{};
    int dimensions[16]{};
    uint32_t textures = 0, samplers = 0;
    bool clampDepth = false, nativeClip = false;
};

bool CKJitEmitWGSL(const CKJitVertexShader &vs, const CKJitFragmentShader &fs, CKJitWGSLLayout &layout,
                   std::string &source);
