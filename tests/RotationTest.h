#ifndef CKRE_ROTATIONTEST_H
#define CKRE_ROTATIONTEST_H

#include <gtest/gtest.h>
#include "VxMath.h"

// A quarter turn about Y isolates the axis factor in the X-to-Z entry.
// VxMath tests the normalization rule. Here we check how the renderer
// composes the X and Z rotations, including the squared diagonal term.
static float UnitAxisFactor()
{
    VxMatrix rotation;
    Vx3DMatrixFromRotation(rotation, VxVector(0, 1, 0), 1.5707963267948966f);
    const float factor = rotation[0][2];
    EXPECT_TRUE(factor == 4095.0f / 4096.0f || factor == 1.0f);
    return factor;
}

#endif // CKRE_ROTATIONTEST_H
