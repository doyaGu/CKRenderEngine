#ifndef CKRE_MESH_NORMAL_REFERENCE_H
#define CKRE_MESH_NORMAL_REFERENCE_H

#include <cmath>
#include "VxVector.h"

inline float MeshAxisNormal(float component) {
    return component * VxReciprocalSqrtEstimate(component * component);
}

inline float UnitDirectionTolerance(float tolerance) {
    // RSQRT has a relative error bound of 1.5 * 2^-12.
    return tolerance + 0x1.8p-12f;
}

#endif
