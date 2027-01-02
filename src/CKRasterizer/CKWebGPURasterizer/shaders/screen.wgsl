struct Params {
    color: vec4f,
    rect: vec4f,
    extra: vec4f,
}

@group(0) @binding(0) var<uniform> params: Params;
@group(0) @binding(1) var image: texture_2d<f32>;
@group(0) @binding(2) var linearSampler: sampler;
@group(0) @binding(3) var volume: texture_3d<f32>;

struct Vertex {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
}

@vertex fn vs(@builtin(vertex_index) index: u32) -> Vertex {
    let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
    return Vertex(vec4f(uv * vec2f(2, -2) + vec2f(-1, 1), 0, 1), uv);
}

@fragment fn present(vertex: Vertex) -> @location(0) vec4f {
    return vec4f(textureSample(image, linearSampler, vertex.uv).rgb, 1);
}

@fragment fn mip(vertex: Vertex) -> @location(0) vec4f {
    return textureSample(image, linearSampler, vertex.uv);
}

// Each cube face is a separate 2D view. Match VxGenerateMipMap's
// integer average before the render target rounds to normalized bytes.
@fragment fn cubeMip(vertex: Vertex) -> @location(0) vec4f {
    let p = 2 * vec2i(vertex.pos.xy);
    let sum = textureLoad(image, p, 0) + textureLoad(image, p + vec2i(1, 0), 0)
            + textureLoad(image, p + vec2i(0, 1), 0) + textureLoad(image, p + vec2i(1, 1), 0);
    return floor(round(sum * 255.0) * 0.25) / 255.0;
}

@fragment fn mip3(vertex: Vertex) -> @location(0) vec4f {
    return textureSample(volume, linearSampler, vec3f(vertex.uv, params.extra.x));
}

@fragment fn blit(vertex: Vertex) -> @location(0) vec4f {
    return textureLoad(image, vec2i(params.rect.xy + vertex.uv * params.rect.zw), 0);
}

@fragment fn depthUpload(vertex: Vertex) -> @builtin(frag_depth) f32 {
    return textureLoad(image, vec2i(vertex.pos.xy - params.rect.xy), 0).r;
}

@fragment fn clear() -> @location(0) vec4f {
    return params.color;
}

@fragment fn clearZ() -> @builtin(frag_depth) f32 {
    return params.extra.x;
}

@fragment fn quantize(vertex: Vertex) -> @location(0) vec4f {
    let bayer = array<u32, 16>(
         0, 8,  2, 10,
        12, 4, 14,  6,
         3, 11, 1,  9,
        15, 7, 13,  5);
    let xy = vec2u(vertex.pos.xy);
    let rank = f32(bayer[(xy.x & 3u) + 4u * (xy.y & 3u)]);
    let bias = select(0.5, (rank + 0.5) / 16, params.color.w > 0);
    let color = textureLoad(image, vec2i(xy), 0);
    let alpha = select(step(0.5, color.a), floor(color.a * 15 + 0.5) / 15, params.color.x == 15);
    return vec4f(floor(color.rgb * params.color.rgb + bias) / params.color.rgb,
                 select(alpha, 1.0, params.color.y > 31));
}

fn rgb(uv: vec2f) -> vec3f {
    return textureSampleLevel(image, linearSampler, uv, 0).rgb;
}

fn luma(color: vec3f) -> f32 {
    return dot(color, vec3f(0.299, 0.587, 0.114));
}

@fragment fn post(vertex: Vertex) -> @location(0) vec4f {
    let uv = vertex.uv;
    let texel = 1.0 / vec2f(textureDimensions(image));
    var color = rgb(uv);

    // FXAA samples along the edge estimated from the four diagonal neighbors.
    if (params.extra.x > 0) {
        let topLeft = luma(rgb(uv - texel));
        let topRight = luma(rgb(uv + texel * vec2f(1, -1)));
        let bottomLeft = luma(rgb(uv + texel * vec2f(-1, 1)));
        let bottomRight = luma(rgb(uv + texel));
        let direction = vec2f(bottomLeft + bottomRight - topLeft - topRight,
                              topLeft + bottomLeft - topRight - bottomRight);
        let scale = min(abs(direction.x), abs(direction.y)) +
                    max((topLeft + topRight + bottomLeft + bottomRight) / 32, 1.0 / 128);
        let stepUV = clamp(direction / scale, vec2f(-8), vec2f(8)) * texel;
        let near = (rgb(uv - stepUV / 6) + rgb(uv + stepUV / 6)) * 0.5;
        let far = near * 0.5 + (rgb(uv - stepUV * 0.5) + rgb(uv + stepUV * 0.5)) * 0.25;
        let minLuma = min(luma(color), min(min(topLeft, topRight), min(bottomLeft, bottomRight)));
        let maxLuma = max(luma(color), max(max(topLeft, topRight), max(bottomLeft, bottomRight)));
        color = select(far, near, luma(far) < minLuma || luma(far) > maxLuma);
    }

    // Limit sharpening by the local luminance range.
    let x = vec2f(texel.x, 0);
    let y = vec2f(0, texel.y);
    if (params.extra.y <= 0.001) {
        return vec4f(color, 1);
    }

    let north = rgb(uv - y);
    let south = rgb(uv + y);
    let west = rgb(uv - x);
    let east = rgb(uv + x);
    let minLuma = min(luma(color), min(min(luma(north), luma(south)), min(luma(west), luma(east))));
    let maxLuma = max(luma(color), max(max(luma(north), luma(south)), max(luma(west), luma(east))));
    let contrast = maxLuma - minLuma;
    let detail = color - (north + south + west + east) * 0.25;
    let limit = max(contrast * 0.35, 0.001);
    let strength = params.extra.y * smoothstep(0.015, 0.12, contrast) *
                   limit / max(abs(luma(detail)), limit);
    let result = color + detail * strength;
    let lum = luma(result);
    let pad = contrast * 0.25;
    return vec4f(saturate(result + (clamp(lum, max(0., minLuma - pad), min(1., maxLuma + pad)) - lum)), 1);
}
