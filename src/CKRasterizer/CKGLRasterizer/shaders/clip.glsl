// The Apple Software Renderer can drop triangles during viewport clipping.
// Pass a clipped polygon to the driver while preserving interpolation and winding.
layout(triangles) in;
layout(triangle_strip, max_vertices=7) out;

struct ClipVertex {
    vec4 position;
    ClipVaryings varyings;
};

ClipVaryings interpolate(ClipVaryings a, ClipVaryings b, float t) {
    ClipVaryings result = a;
MIX_VARYINGS
#if CKFF_VS_CLIP_DISTANCE
    result.distances0 = mix(a.distances0, b.distances0, t);
    result.distances1 = mix(a.distances1, b.distances1, t);
#endif
    return result;
}

float clipDistance(vec4 position, int plane) {
    // Bias each generated boundary position slightly inward so rounding
    // cannot send it back through the software driver's clipper.
    float sign = plane % 2 == 0 ? -1.0 : 1.0;
    return 0.99999 * position.w + sign * position[plane / 2];
}

void emit(ClipVertex vertex) {
    gl_Position = vertex.position;
    ClipVaryings value = vertex.varyings;
EMIT_VARYINGS
#if CKFF_VS_CLIP_DISTANCE
    gl_ClipDistance[0] = value.distances0.x;
    gl_ClipDistance[1] = value.distances0.y;
    gl_ClipDistance[2] = value.distances0.z;
    gl_ClipDistance[3] = value.distances0.w;
    gl_ClipDistance[4] = value.distances1.x;
    gl_ClipDistance[5] = value.distances1.y;
#endif
    EmitVertex();
}

bool insideSidePlanes(vec4 position) {
    return all(lessThanEqual(abs(position.xy), vec2(0.99999 * position.w)));
}

void main() {
    // A triangle clipped against four planes has at most seven vertices.
    ClipVertex polygon[7], clipped[7];
    int count = 3;
    for (int i = 0; i < count; ++i) {
        polygon[i].position = gl_in[i].gl_Position;
        polygon[i].varyings = clipInput[i].varyings;
    }
    if (insideSidePlanes(polygon[0].position) && insideSidePlanes(polygon[1].position) &&
        insideSidePlanes(polygon[2].position)) {
        for (int i = 0; i < count; ++i) emit(polygon[i]);
        EndPrimitive();
        return;
    }
    for (int plane = 0; plane < 4; ++plane) {
        int nextCount = 0;
        ClipVertex previous = polygon[count - 1];
        float dp = clipDistance(previous.position, plane);
        for (int i = 0; i < count; ++i) {
            ClipVertex current = polygon[i];
            float dc = clipDistance(current.position, plane);
            if ((dp < 0.0) != (dc < 0.0)) {
                float t = dp / (dp - dc);
                clipped[nextCount++] = ClipVertex(mix(previous.position, current.position, t),
                                                  interpolate(previous.varyings, current.varyings, t));
            }
            if (dc >= 0.0) clipped[nextCount++] = current;
            previous = current;
            dp = dc;
        }
        if (nextCount < 3) return;
        count = nextCount;
        for (int i = 0; i < count; ++i) polygon[i] = clipped[i];
    }
    // Walk alternating ends of the convex polygon to form a triangle strip.
    emit(polygon[0]);
    for (int i = 1; i < count; ++i) {
        int index = i % 2 == 0 ? count - i / 2 : i / 2 + 1;
        emit(polygon[index]);
    }
    EndPrimitive();
}
