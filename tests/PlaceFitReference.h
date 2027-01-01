#ifndef CKRE_PLACE_FIT_REFERENCE_H
#define CKRE_PLACE_FIT_REFERENCE_H

#include "VxMatrix.h"

// A point or axis-aligned set uses two RSQRT(1) axes and their cross
// product. Both the projection and the inverse transform use these axes.
inline float PlaceAxisScale(int axis) {
    const float unit = VxReciprocalSqrtEstimate(1.0f);
    return axis == 2 ? unit * unit : unit;
}

inline void ExpectPlaceCenter(const VxMatrix &box, const VxVector &center) {
    for (int axis = 0; axis < 3; ++axis) {
        const float scale = PlaceAxisScale(axis);
        EXPECT_FLOAT_EQ((center[axis] * scale) * scale, box[3][axis]);
    }
}

#endif
