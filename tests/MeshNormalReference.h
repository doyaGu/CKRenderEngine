#ifndef CKRE_MESH_NORMAL_REFERENCE_H
#define CKRE_MESH_NORMAL_REFERENCE_H

#include <cmath>
#include "VxVector.h"

inline float MeshInverseLength(float square) {
#if defined(VX_SIMD_SSE) && defined(VX_SIMD_X86) && !defined(VX_SIMD_X64) && !defined(VX_SIMD_USE_SIMDE)
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(square)));
#else
    return 1.f / std::sqrt(square);
#endif
}

inline float MeshAxisNormal(float component) {
    return component * MeshInverseLength(component * component);
}

inline float UnitDirectionTolerance(float tolerance) {
#if defined(VX_SIMD_SSE) && defined(VX_SIMD_X86) && !defined(VX_SIMD_X64) && !defined(VX_SIMD_USE_SIMDE)
    // Native SSE RSQRT has a relative error bound of 1.5 * 2^-12.
    return tolerance + 0x1.8p-12f;
#else
    return tolerance;
#endif
}

#endif
