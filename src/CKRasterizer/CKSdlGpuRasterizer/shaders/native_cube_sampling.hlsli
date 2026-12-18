// Resolve a face per anisotropic tap. Bilinear and mip filtering within
// that tap stay on its face, even on hardware with seamless cube sampling.
float ckCubeFace(float3 v, out bool x, out bool y)
{
    float3 a = abs(v);
    x = a.x > a.y && a.x > a.z;
    y = !x && a.y > a.z;
    return x ? v.x : (y ? v.y : v.z);
}

float2 ckCubeMinor(float3 v, bool x, bool y, float sign)
{
    return x ? float2(-sign * v.z, -v.y) : (y ? float2(v.x, sign * v.z) : float2(sign * v.x, -v.y));
}

float3 ckCubeDirection(float2 uv, bool x, bool y, float sign)
{
    float2 v = uv * 2.0 - 1.0;
    return x ? float3(sign, -v.y, -sign * v.x) : (y ? float3(v.x, sign, sign * v.y) : float3(sign * v.x, -v.y, sign));
}

float4 ckCubeTexel(CKFFTextureCube image, CKFFSampler state, float2 p,
                    float extent, uint mip, bool x, bool y, float sign)
{
    float2 uv = (clamp(p, 0.0, extent - 1.0) + 0.5) / extent;
    return image.SampleLevel(state, ckCubeDirection(uv, x, y, sign), float(mip));
}

float4 ckCubeLevel(CKFFTextureCube image, CKFFSampler state, float2 uv,
                    uint mip, bool filtered, bool x, bool y, float sign)
{
    uint width, height, levels;
    image.GetDimensions(mip, width, height, levels);
    float2 scaled = uv * float(width) - (filtered ? 0.5 : 0.0);
    float2 p = floor(scaled);
    float2 weight = filtered ? frac(scaled) : 0.0;
    float4 a = ckCubeTexel(image, state, p, float(width), mip, x, y, sign);
    if (!filtered) return a;
    float4 b = ckCubeTexel(image, state, p + float2(1,0), float(width), mip, x, y, sign);
    float4 c = ckCubeTexel(image, state, p + float2(0,1), float(width), mip, x, y, sign);
    float4 d = ckCubeTexel(image, state, p + float2(1,1), float(width), mip, x, y, sign);
    return lerp(lerp(a,b,weight.x), lerp(c,d,weight.x), weight.y);
}

// Check the footprint of the same lane in all eight adjacent 2x2 quads.
// Its far corners are 2.5 pixels away on each axis. The linear estimate
// must stay on the target and inside the ball of interpolated unit rays.
bool ckCubeReflectionSupported(float3 d, float3 dx, float3 dy, float4 bounds)
{
    float2 edge = min(gl_FragCoord.xy - bounds.xy, bounds.zw - gl_FragCoord.xy);
    // max(|d + g|^2, |d - g|^2) = |d|^2 + |g|^2 + 2 |d.g|.
    float3 a = 2.5 * (dx + dy), b = 2.5 * (dx - dy);
    float reach = max(dot(a, a) + 2.0 * abs(dot(d, a)), dot(b, b) + 2.0 * abs(dot(d, b)));
    return all(edge >= 2.5) && dot(d, d) + reach <= 1.0;
}

float4 ckSampleCubeBias(CKFFTextureCube image, CKFFSampler state, uint slot,
                       float3 direction, float bias, bool reflection)
{
    uint width, height, unusedLevels;
    image.GetDimensions(0, width, height, unusedLevels);
    float4 info = ck_samplerInfo[slot];
    uint packed = uint(info.w);
    uint levels = ((packed >> CKFF_NATIVE_SAMPLER_MIP_COUNT_SHIFT) &
                   CKFF_NATIVE_SAMPLER_MIP_COUNT_MASK) + 1;
    bool x, y;
    float signedMajor = ckCubeFace(direction, x, y);
    float3 axes = abs(direction);
    float major = max(max(max(axes.x, axes.y), axes.z), 1.0e-20);
    float sign = signedMajor < 0.0 ? -1.0 : 1.0;
    if (levels == 1 && info.y == info.z && info.y != 7.0) {
        // The cheap single-level path cannot change the selected filter/mip.
        // Project to a unit major axis before clamping. Scaling the border
        // by an arbitrary major axis can round outside the edge texel center.
        float limit = 1.0 - 1.0 / float(width);
        float3 inside = clamp(direction / major, -limit, limit);
        float3 at = float3(x ? sign : inside.x, y ? sign : inside.y,
                          (!x && !y) ? sign : inside.z);
        return image.SampleBias(state, at, bias);
    }
    float2 projected = ckCubeMinor(direction, x, y, sign) / major;
    float2 uv = projected * 0.5 + 0.5;
    float3 dx3 = ddx(direction), dy3 = ddy(direction);
    float dxMajor = (x ? dx3.x : (y ? dx3.y : dx3.z)) * sign;
    float dyMajor = (x ? dy3.x : (y ? dy3.y : dy3.z)) * sign;
    float2 dx = (ckCubeMinor(dx3, x, y, sign) - projected * dxMajor) / major * 0.5;
    float2 dy = (ckCubeMinor(dy3, x, y, sign) - projected * dyMajor) / major * 0.5;
    float minMip = float((packed >> CKFF_NATIVE_SAMPLER_MIN_MIP_SHIFT) &
                         CKFF_NATIVE_SAMPLER_MIN_MIP_MASK);
    float lod = max(image.CalculateLevelOfDetailUnclamped(state, direction) + bias, minMip);
    uint mipFilter = (packed >> CKFF_NATIVE_SAMPLER_MIP_FILTER_SHIFT) &
                     CKFF_NATIVE_SAMPLER_MIP_FILTER_MASK;
    float tapLimit = clamp(float((packed >> CKFF_NATIVE_SAMPLER_ANISOTROPY_SHIFT) &
                                 CKFF_NATIVE_SAMPLER_ANISOTROPY_MASK), 1.0, 16.0);
    bool unmodified = minMip == 0.0 && bias == 0.0;
    bool native = unmodified && info.y == 7.0 && info.z == 2.0 && mipFilter == 7 &&
                  (packed & CKFF_NATIVE_SAMPLER_EXPLICIT_CUBE_ANISOTROPY) == 0;
    bool pointMip = unmodified && levels > 1 && info.y == 1.0 && mipFilter == 3 &&
                    (info.z == 1.0 || info.z == 2.0);
    bool twoTap = native && tapLimit == 2.0 && levels > 1;
    uint filter = uint(lod > 0.0 ? info.y : info.z);
    uint taps = 1;
    float2 step = 0.0;
    float pixelSpan = max(length(dx), length(dy));
#if defined(CKFF_CUBE_COMPACT) || defined(CKFF_CUBE_NO_DISCARD)
    bool metalPowerOfTwo = (width & (width - 1u)) == 0u;
#endif
    if (twoTap) {
        // Use the quad center for the footprint, never for the lookup.
        float2 offset = 0.5 - fmod(floor(gl_FragCoord.xy), 2.0);
        float3 center = direction + dx3 * offset.x + dy3 * offset.y;
        bool qx = x, qy = y;
        float qs = sign;
        bool sharedFace = false;
#if defined(CKFF_CUBE_COMPACT) || defined(CKFF_CUBE_NO_DISCARD)
        // Match the native Apple footprint for power-of-two mip chains
        // in the Metal single-cube variants, even across a face boundary.
        sharedFace = metalPowerOfTwo;
        if (sharedFace) {
            qs = ckCubeFace(center, qx, qy) < 0.0 ? -1.0 : 1.0;
            dxMajor = (qx ? dx3.x : (qy ? dx3.y : dx3.z)) * qs;
            dyMajor = (qx ? dy3.x : (qy ? dy3.y : dy3.z)) * qs;
        }
#endif
        float m = (qx ? center.x : (qy ? center.y : center.z)) * qs;
        float2 st = ckCubeMinor(center, qx, qy, qs);
        if (m > 1.0e-20 && all(abs(st) < m)) {
            st /= m;
            dx = (ckCubeMinor(dx3, qx, qy, qs) - st * dxMajor) / m * 0.5;
            dy = (ckCubeMinor(dy3, qx, qy, qs) - st * dyMajor) / m * 0.5;
        } else {
            // At a tie or a degenerate center keep the pixel projection.
            sharedFace = false;
        }
        // DX8 material anisotropy. Check both diagonal directions of the
        // pixel quad as well as its axes. As anisotropy rises from 1 to 2,
        // move each center from the midpoint to a quarter of the major
        // gradient. The minor diameter includes the one-texel lower bound.
        // Apple diagonal seam probes put the taps at about 97% of the
        // Euclidean distance. 11/16 approximates that projection scale.
        float diagonal = sharedFace ? 11.0 / 16.0 : 0.70710678;
        float2 dp = (dx + dy) * diagonal;
        float2 dm = (dx - dy) * diagonal;
        bool rotate = max(length(dp), length(dm)) > max(length(dx), length(dy));
        if (rotate) {
            dx = dp;
            dy = dm;
        }
        float lx = length(dx * float(width)), ly = length(dy * float(width));
        float longest = max(lx, ly);
        float minor = max(1.0, max(min(lx, ly), longest * 0.5));
        if (longest > minor) {
            taps = 2;
            step = (lx > ly ? dx : dy) * (0.5 * (longest / minor - 1.0));
            if (sharedFace) {
                // Orient the offset from the first lane of the chosen
                // axis. The descending diagonal starts at the top right.
                float3 slope = rotate ? (lx > ly ? dx3 + dy3 : dy3 - dx3)
                                      : (lx > ly ? dx3 : dy3);
                bool sx, sy;
                ckCubeFace(center - slope * 0.5, sx, sy);
                if ((sx && qy) || (sy && qx)) step = step.yx;
            }
        }
        // Keep the sampler's anisotropic LOD through the edge transition.
    } else if (filter == 7 && lod > 0.0) {
        float lx = length(dx * float(width)), ly = length(dy * float(width));
        float longest = max(lx, ly);
        float minor = max(min(lx, ly), longest / tapLimit);
        taps = uint(clamp(ceil(longest / max(minor, 1.0)), 1.0, tapLimit));
        step = (lx > ly ? dx : dy) / float(taps);
        lod = max(log2(max(minor, 1.0)) + bias, minMip);
    }
    float span = max(length(dx), length(dy));
    // Seamless hardware taps can cross the silhouette even if the
    // projected footprint fits. Guard them just like explicit taps.
    bool supported = !reflection || ckCubeReflectionSupported(direction, dx3, dy3, ck_borderColor[slot]);
    if (native || pointMip) {
        // Keep the implicit lookup uniform. Rounding a queried LOD can
        // choose a different mip from the hardware point sampler. Keep
        // linear magnification and exact face ties on the explicit path.
        float4 nativeColor = image.SampleBias(state, direction, bias);
        float2 edge = min(uv, 1.0 - uv) * float(width);
        bool insideFace = all(edge > 1.0 + span * float(width));
        if (twoTap) {
            // Hardware taps need not coincide with the explicit pair at +/-1/4.
            // Reserve half the projected diameter plus the bilinear radius
            // of the coarser mip before allowing seamless cube filtering.
            float coarse = ceil(clamp(lod, 0.0, float(levels - 1)));
            float2 extent = 0.5 * max(pixelSpan, span);
#if defined(CKFF_CUBE_COMPACT) || defined(CKFF_CUBE_NO_DISCARD)
            if (metalPowerOfTwo) {
                // A footprint along the seam only needs its perpendicular reach
                // to fit. Keep the pixel gradient as a conservative floor and
                // include the actual tap offset after any U/V exchange.
                float2 quadExtent = 0.25 * max(abs(dx), abs(dy));
                extent = max(max(0.25 * pixelSpan, quadExtent), 0.5 * abs(step));
            }
#endif
            insideFace = supported && all(edge > extent * float(width) + 0.5 * exp2(coarse));
        }
        // An implicit lookup may magnify even when the computed LOD is
        // positive. Keep its linear base-level support inside this face.
        bool safeMag = info.z == 1.0 || all(edge >= 0.5);
        if (pointMip ? (filter == 1 && safeMag && all(abs(projected) < 1.0)) : insideFace)
            return nativeColor;
    }
    lod = mipFilter == 0 ? 0.0 : clamp(lod, 0.0, float(levels - 1));
    bool blend = mipFilter == 2 || mipFilter == 7;
    uint lower = uint(floor(blend ? lod : lod + 0.5));
    uint upper = min(lower + 1, levels - 1);
    bool crossFace = twoTap && span < 0.5 && supported;
    float4 sum = 0.0;
    [loop] for (uint tap = 0; tap < taps; ++tap) {
        float2 at = uv + (float(tap) - float(taps - 1) * 0.5) * step;
        bool tx = x, ty = y;
        float ts = sign;
        // At a grazing silhouette the differential can span more than
        // the distance from face center to edge. Do not extrapolate that
        // local tangent into a different face.
        if (crossFace && any(abs(at - 0.5) > 0.5)) {
            float3 ray = ckCubeDirection(at, x, y, sign);
            float m = ckCubeFace(ray, tx, ty);
            ts = m < 0.0 ? -1.0 : 1.0;
            at = ckCubeMinor(ray, tx, ty, ts) / abs(m) * 0.5 + 0.5;
        }
        float4 color = ckCubeLevel(image, state, at, lower, filter != 1, tx, ty, ts);
        if (blend) color = lerp(color, ckCubeLevel(image, state, at, upper, filter != 1, tx, ty, ts), frac(lod));
        sum += color;
    }
    return sum / float(taps);
}
