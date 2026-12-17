// Native samplers use CLAMP_TO_EDGE with GL_TEXTURE_CUBE_MAP_SEAMLESS
// disabled. Anisotropic taps may select distinct faces, as on DX8.
uniform vec4 cubeFilter[16]; // min, mag, mip filter, highest available mip
uniform vec4 cubeLod[16];    // bias, minimum mip, native footprint, reserved
uniform vec4 cubeBounds;     // render target bounds for reflection taps

vec2 minorAxes(vec3 v, bool x, bool y, float s) {
    return x ? vec2(-s*v.z, -v.y) : (y ? vec2(v.x, s*v.z) : vec2(s*v.x, -v.y));
}

vec3 cubeDirection(vec2 v, bool x, bool y, float s) {
    return x ? vec3(s, -v.y, -s*v.x) : (y ? vec3(v.x, s, s*v.y) : vec3(s*v.x, -v.y, s));
}

vec4 faceTexel(samplerCube tex, vec2 p, float size, float level, bool x, bool y, float s) {
    vec2 v = (clamp(p, 0.0, size-1.0) + 0.5) * (2.0/size) - 1.0;
    return textureLod(tex, cubeDirection(v, x, y, s), level);
}

vec4 faceLevel(samplerCube tex, vec2 uv, float level, bool linear, bool x, bool y, float s) {
    float width = float(textureSize(tex, int(level)).x);
    vec2 pos = uv * width - (linear ? 0.5 : 0.0);
    vec2 p = floor(pos), w = fract(pos);
    vec4 a = faceTexel(tex, p, width, level, x, y, s);
    if (!linear) return a;
    vec4 b = faceTexel(tex, p+vec2(1,0), width, level, x, y, s);
    vec4 c = faceTexel(tex, p+vec2(0,1), width, level, x, y, s);
    vec4 d = faceTexel(tex, p+vec2(1,1), width, level, x, y, s);
    return mix(mix(a,b,w.x), mix(c,d,w.x), w.y);
}

vec4 sampleCube(samplerCube tex, vec3 p, vec3 dx, vec3 dy, int limit, int slot, bool reflection) {
    vec4 info = cubeFilter[slot];
    vec3 a = abs(p);
    bool x = a.x > a.y && a.x > a.z;
    bool y = !x && a.y > a.z;
    float major = max(1e-20, max(a.x, max(a.y, a.z)));
    float s = (x ? p.x : (y ? p.y : p.z)) < 0.0 ? -1.0 : 1.0;
    vec2 projected = minorAxes(p, x, y, s) / major;
    vec2 uv = projected * 0.5 + 0.5;
    vec2 du = (minorAxes(dx,x,y,s) - projected * (x ? dx.x : (y ? dx.y : dx.z))*s) / major * 0.5;
    vec2 dv = (minorAxes(dy,x,y,s) - projected * (x ? dy.x : (y ? dy.y : dy.z))*s) / major * 0.5;
    float width = float(textureSize(tex,0).x);
    float lx = length(du*width), ly = length(dv*width);
    float longest = max(lx, ly);
    float bias = cubeLod[slot].x;
    float minLod = cubeLod[slot].y;
#if defined(CKGL_APPLE_CUBE_LOD)
    // Apple's desktop GL query uses the unprojected direction. Match the
    // native footprint at the 2x2 pixel quad center, keeping both gradients
    // on this fragment's face. The diagonals span sqrt(2) pixels.
    vec2 offset = 0.5 - mod(floor(gl_FragCoord.xy), 2.0);
    vec3 center = p + dx * offset.x + dy * offset.y;
    float m = max(1e-20, abs(x ? center.x : (y ? center.y : center.z)));
    vec2 unit = minorAxes(center,x,y,s) / m;
    vec2 u = (minorAxes(dx,x,y,s) - unit * (x ? dx.x : (y ? dx.y : dx.z))*s) / m * 0.5;
    vec2 v = (minorAxes(dy,x,y,s) - unit * (x ? dy.x : (y ? dy.y : dy.z))*s) / m * 0.5;
    float axis = max(length(u), length(v));
    float diagonal = max(length(u + v), length(u - v)) * inversesqrt(2.0);
    float baseLod = log2(max(width * max(axis, diagonal), 1e-20));
#elif defined(GL_ARB_texture_query_lod)
    float baseLod = textureQueryLOD(tex, p).y;
#else
    float baseLod = log2(max(longest, 1e-20));
#endif
    bool twoTap = info.x == 7.0 && info.y == 2.0 && info.z == 7.0 && info.w > 0.0 &&
                  limit == 2 && bias == 0.0 && minLod == 0.0;
    if (cubeLod[slot].z != 0.0) {
        // Perform the implicit lookup before branching on the footprint.
        // Drivers resolve exact face ties differently. Retain the explicit
        // Z/Y/X priority for point samples, including constant directions.
        vec4 nativeColor = texture(tex, p);
        bool tie = max(abs(projected.x), abs(projected.y)) == 1.0;
        float edge = (1.0 - max(abs(projected.x), abs(projected.y))) * width * 0.5;
        if ((twoTap && longest > 0.0) || (info.x != 7.0 && !tie) || edge > 1.0 + longest)
            return nativeColor;
    }
    float lod = max(baseLod + bias, minLod);
    float mode = lod > 0.0 ? info.x : info.y;
    int count = 1;
    vec2 delta = vec2(0);
    if (twoTap) {
        // With no native footprint, use the same pair of linear samples
        // as ckSampleCubeBias. The point sampler has no anisotropic LOD.
        vec2 lane = 0.5 - mod(floor(gl_FragCoord.xy), 2.0);
        vec3 mid = p + dx * lane.x + dy * lane.y;
        float den = (x ? mid.x : (y ? mid.y : mid.z)) * s;
        vec2 st = minorAxes(mid, x, y, s);
        if (den > 1e-20 && all(lessThan(abs(st), vec2(den)))) {
            st /= den;
            du = (minorAxes(dx,x,y,s) - st * ((x ? dx.x : (y ? dx.y : dx.z))*s)) / den * 0.5;
            dv = (minorAxes(dy,x,y,s) - st * ((x ? dy.x : (y ? dy.y : dy.z))*s)) / den * 0.5;
            lx = length(du * width);
            ly = length(dv * width);
            longest = max(lx, ly);
        }
        vec2 dp = (du + dv) * 0.70710678, dm = (du - dv) * 0.70710678;
        if (max(length(dp), length(dm)) * width > longest) {
            du = dp;
            dv = dm;
            lx = length(du * width);
            ly = length(dv * width);
            longest = max(lx, ly);
        }
        float diameter = max(1.0, max(min(lx, ly), longest * 0.5));
        if (longest > diameter) {
            count = 2;
            delta = (lx > ly ? du : dv) * (0.5 * (longest / diameter - 1.0));
        }
        lod = log2(diameter);
    } else if (mode == 7.0 && limit > 1 && lod > 0.0) {
        float minor = max(min(lx, ly), longest/float(limit));
        count = int(clamp(ceil(longest/max(minor,1.0)), 1.0, float(limit)));
        delta = (lx > ly ? du : dv) / float(count);
        lod = max(log2(max(minor,1.0)) + bias, minLod);
    }
    lod = info.z == 0.0 ? 0.0 : clamp(lod, 0.0, info.w);
    bool blend = info.z == 2.0 || info.z == 7.0;
    float low = floor(blend ? lod : lod+0.5);
    // Match ckCubeReflectionSupported for the explicit two-tap path.
    vec2 edge = min(gl_FragCoord.xy - cubeBounds.xy, cubeBounds.zw - gl_FragCoord.xy);
    vec3 plus = 2.5 * (dx + dy), minus = 2.5 * (dx - dy);
    float reach = max(dot(plus, plus) + 2.0 * abs(dot(p, plus)),
                      dot(minus, minus) + 2.0 * abs(dot(p, minus)));
    bool crossFace = twoTap && longest < 0.5 * width &&
                     (!reflection || (all(greaterThanEqual(edge, vec2(2.5))) && dot(p, p) + reach <= 1.0));
    vec4 sum = vec4(0);
    for (int i = 0; i < count; ++i) {
        vec2 at = uv + (float(i) - 0.5*float(count-1))*delta;
        bool tx = x, ty = y;
        float ts = s;
        // Do not project a grazing tangent farther than half a face.
        if (crossFace && any(greaterThan(abs(at - 0.5), vec2(0.5)))) {
            vec3 ray = cubeDirection(at * 2.0 - 1.0, x, y, s);
            vec3 axes = abs(ray);
            tx = axes.x > axes.y && axes.x > axes.z;
            ty = !tx && axes.y > axes.z;
            float dir = tx ? ray.x : (ty ? ray.y : ray.z);
            ts = sign(dir);
            at = minorAxes(ray, tx, ty, ts) / abs(dir) * 0.5 + 0.5;
        }
        vec4 value = faceLevel(tex, at, low, mode != 1.0, tx, ty, ts);
        if (blend && low < info.w)
            value = mix(value, faceLevel(tex, at, low+1.0, mode != 1.0, tx, ty, ts), fract(lod));
        sum += value;
    }
    return sum / float(count);
}
