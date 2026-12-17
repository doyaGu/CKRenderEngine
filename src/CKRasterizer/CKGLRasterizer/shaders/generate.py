"""Embed GLSL 330 built from the same fixed-function arithmetic and ABI as SDL_gpu."""
from pathlib import Path
import argparse
import re
import subprocess
import sys
import tempfile

MODEL = Path(__file__).resolve().parents[2] / "CKFFPLib" / "ShaderModel"
sys.path.insert(0, str(MODEL))
from shader_abi_codegen import ATTRIBUTES, BLOCKS, VARYINGS, sampler_layouts, write_if_changed

SHARED = MODEL / "shaders"
LAYOUTS = sampler_layouts(MODEL / "CKFFSamplerLayout.def")
TYPES = {"float4x4": "mat4", "float4": "vec4", "float3": "vec3", "uint4": "uvec4"}


def expand(name):
    source = (SHARED / name).read_text(encoding="utf-8")
    if name == "fs_ff_stage.sc":
        # Resource-bearing helpers use HLSL handles. Keep the combiner and
        # program decoder and supply the GL sampler dispatch at this boundary.
        start = source.index('#include "ff_sampler_layout.sh"')
        end = source.index('#include "ff_texture_ops.sc"')
        source = source[:start] + '#include "fs_ff_common.sc"\n' + source[end:]
    return re.sub(r'^#include "([^"]+)"', lambda m: expand(m[1]), source, flags=re.M)


def uniforms(source):
    result = []
    for index, (kind, name, count) in enumerate(BLOCKS):
        if name in source:
            suffix = f"[{count}]" if count != 1 else ""
            result.append(f"layout(std140) uniform Block{index} {{ {TYPES[kind]} {name}{suffix}; }};")
    return "\n".join(result) + "\n"


def varying_type(name):
    return "vec2" if name == "v_lineOffset" else "vec4"


def interface(vertex):
    rows = []
    for name in VARYINGS:
        flat = "flat " if name.startswith("v_flat") else ""
        rows.append(f"{flat}{'out' if vertex else 'in'} {varying_type(name)} {name};")
    return "\n".join(rows) + "\n"


def clip_interface(vertex):
    direction = "out" if vertex else "in"
    instance = "clipOutput" if vertex else "clipInput[]"
    fields = "".join(f"    {varying_type(name)} {name};\n" for name in VARYINGS)
    return ("struct ClipVaryings {\n" + fields + """
#if CKFF_VS_CLIP_DISTANCE
    vec4 distances0, distances1;
#endif
};
""" + f"{direction} ClipInterface {{ ClipVaryings varyings; }} {instance};\n")


PRELUDE = """
#define vec2_splat(x) vec2(x)
#define vec3_splat(x) vec3(x)
#define vec4_splat(x) vec4(x)
#define mul(a,b) ((a)*(b))
#define CKFF_NDC_MINUS_ONE_TO_ONE 1
#define CKFF_DEFER_COMBINER_DECODE 0
"""


def vertex_shader(name):
    source = expand(name + ".sc")
    # AA line normals are computed after the target origin flip. Remove the
    # second flip from the viewport scale when expanding those normals.
    source = source.replace("pointOffset * u_viewport.xy",
                            "pointOffset * vec2(u_viewport.x, edgeAntialias ? -u_viewport.y : u_viewport.y)")
    attributes = "".join(f"layout(location={i}) in {TYPES[kind]} {field};\n"
                         for i, (kind, field) in enumerate(ATTRIBUTES) if field in source)
    variables = "".join(f"{varying_type(name)} {name};\n" for name in VARYINGS)
    copies = "".join(f"    clipOutput.varyings.{name} = {name};\n" for name in VARYINGS)
    outputs = ("#ifdef CKGL_CLIP_TRIANGLES\n" + variables + clip_interface(True) + "#else\n" +
               interface(True) + "#endif\n")
    return (PRELUDE + uniforms(source) + attributes + outputs +
            "vec4 v_clipDistance0, v_clipDistance1;\n" +
            source.replace("void main()", "void evaluateVertex()") + """
void main() {
    evaluateVertex();
#ifdef CKGL_CLIP_TRIANGLES
""" + copies + """
#if CKFF_VS_CLIP_DISTANCE
    clipOutput.varyings.distances0 = v_clipDistance0;
    clipOutput.varyings.distances1 = v_clipDistance1;
#endif
#else
#if CKFF_VS_CLIP_DISTANCE
    gl_ClipDistance[0] = v_clipDistance0.x;
    gl_ClipDistance[1] = v_clipDistance0.y;
    gl_ClipDistance[2] = v_clipDistance0.z;
    gl_ClipDistance[3] = v_clipDistance0.w;
    gl_ClipDistance[4] = v_clipDistance1.x;
    gl_ClipDistance[5] = v_clipDistance1.y;
#endif
#endif
}
""")

def clip_shader():
    smooth = [name for name in VARYINGS if not name.startswith("v_flat")]
    mix_fields = "".join(f"    result.{name} = mix(a.{name}, b.{name}, t);\n" for name in smooth)
    flat = "".join(f"    {name} = clipInput[0].varyings.{name};\n"
                   for name in VARYINGS if name.startswith("v_flat"))
    emit_fields = "".join(f"    {name} = value.{name};\n" for name in smooth)
    source = Path(__file__).with_name("clip.glsl").read_text(encoding="utf-8")
    return (clip_interface(False) + interface(True) +
            source.replace("MIX_VARYINGS", mix_fields).replace("EMIT_VARYINGS", emit_fields + flat))


def samplers(layout, simple=None):
    # Constant sampler references are required by GLSL 3.30. Comparison
    # samplers occupy the leading units of the 2D group.
    declarations = ["#if defined(GL_ARB_texture_query_lod) && !defined(CKGL_APPLE_CUBE_LOD)",
                    "#extension GL_ARB_texture_query_lod : enable", "#endif", "uniform int taps[16];"]
    declarations += ["#if COMPARE_COUNT > 0", "uniform vec4 shadowBorder[COMPARE_COUNT];", "#endif"]
    cases = []
    for group, kind in enumerate(("2D", "Cube", "3D")):
        count = layout.counts[group] if simple is None else (simple if group == 0 else 0)
        for i in range(count):
            slot = layout.bases[group] + i
            name = f"tex{slot}"
            if group == 0:
                declarations += [f"#if COMPARE_COUNT > {i}",
                                 f"uniform sampler2DShadow {name};", "#else"]
            declarations.append(f"uniform sampler{kind} {name};")
            cases.append(f"    case {slot}:")
            if group == 0:
                declarations.append("#endif")
                cases += [f"#if COMPARE_COUNT > {i}",
                          f"        return vec4(sampleShadow({name}, uv.xyz, dx.xy, dy.xy, shadowBorder[{slot}], compareFunc));",
                          "#else",
                          f"        value = sample2D({name}, uv.xy, dx.xy, dy.xy, taps[{slot}]);",
                          "        return kind == 2 ? value.rrrr : value;", "#endif"]
            elif kind == "Cube":
                cases.append(f"        return sampleCube({name}, uv.xyz, dx, dy, taps[{slot}], {slot}, reflection);")
            else:
                cases.append(f"        return sample{kind}({name}, uv.xyz, dx, dy, taps[{slot}]);")
    # Native anisotropy is optional and can ignore 3D textures. Split the
    # longest footprint into bounded sub-footprints for deterministic taps.
    helpers = "" if simple is not None else Path(__file__).with_name("cube.glsl").read_text()
    helpers += """
#if COMPARE_COUNT > 0
float compareBorderDepth(float ref, float depth, int func) {
    switch (func) {
    case 1: return float(ref < depth);
    case 2: return float(ref <= depth);
    case 3: return float(ref == depth);
    case 4: return float(ref >= depth);
    case 5: return float(ref > depth);
    case 6: return float(ref != depth);
    case 7: return 0.0;
    default: return 1.0;
    }
}

float sampleShadow(sampler2DShadow tex, vec3 p, vec2 dx, vec2 dy, vec4 border, int func) {
    bvec2 useBorder = greaterThan(border.xy, vec2(0.0));
    if (!any(useBorder)) return textureGrad(tex, p, dx, dy);

    // The contribution of real texels is separable along the two axes.
    // Clamp only the border axes to the outermost texel centers and let
    // the shadow sampler filter those texels with their native comparisons.
    vec2 extent = vec2(textureSize(tex, 0));
    vec2 halfTexel = 0.5 / extent;
    vec2 point = p.xy * extent;
    vec2 inside;
    if (border.z != 0.0)
        inside = clamp(min(point, extent - point) + 0.5, 0.0, 1.0);
    else
        inside = step(vec2(0.0), point) - step(extent, point);
    inside = mix(vec2(1.0), inside, useBorder);
    vec2 clamped = mix(p.xy, clamp(p.xy, halfTexel, 1.0 - halfTexel), useBorder);
    float value = textureGrad(tex, vec3(clamped, p.z), dx, dy);
    return mix(compareBorderDepth(clamp(p.z, 0.0, 1.0), border.w, func), value, inside.x * inside.y);
}
#endif
"""
    for kind, vec in (("2D", "vec2"), ("3D", "vec3")):
        scale = f"{vec}(textureSize(tex, 0))"
        helpers += f"""
vec4 sample{kind}(sampler{kind} tex, {vec} p, {vec} dx, {vec} dy, int limit) {{
    if (limit <= 1) return textureGrad(tex, p, dx, dy);
    {vec} extent = {scale};
    float x = length(dx * extent), y = length(dy * extent);
    int n = min(limit, int(ceil(max(x,y) / max(1.0, min(x,y)))));
    if (n <= 1) return textureGrad(tex, p, dx, dy);
    {vec} axis = x > y ? dx : dy;
    if (x > y) dx /= float(n); else dy /= float(n);
    vec4 sum = vec4(0);
    for (int i=0; i<n; ++i)
        sum += textureGrad(tex, p + axis * ((float(i)+0.5)/float(n)-0.5), dx, dy);
    return sum / float(n);
}}
"""
    body = helpers + """
vec4 CKFFSampleTexture(int stage, vec4 uv, int kind, int compareFunc,
                       int ordinal, int mirrorMask, bool bound, bool reflection) {
    if (!bound) return vec4(0,0,0,1);
    vec3 dx = dFdx(uv.xyz), dy = dFdy(uv.xyz);
    if (kind != 1) {
        if ((mirrorMask & 1) != 0) uv.x = min(abs(uv.x), 1.0);
        if ((mirrorMask & 2) != 0) uv.y = min(abs(uv.y), 1.0);
        if ((mirrorMask & 4) != 0 && kind == 3) uv.z = min(abs(uv.z), 1.0);
    }
    vec4 value;
    int slot = ordinal + (kind == 1 ? CUBE_BASE : (kind == 3 ? VOLUME_BASE : 0));
    switch (slot) {
CASES
    }
    return vec4(0,0,0,1);
}
"""
    return ("\n".join(declarations) + "\n" +
            body.replace("CASES", "\n".join(cases)).replace("CUBE_BASE", str(layout.bases[1]))
            .replace("VOLUME_BASE", str(layout.bases[2])))


def sources():
    yield "Vertex", vertex_shader("vs_ff_3d")
    yield "PositionT", vertex_shader("vs_ff_positiont")
    yield "ClipTriangles", clip_shader()
    fragment = expand("fs_ff_stage.sc").replace("gl_FragColor", "outColor")
    fragment = fragment.replace("void main()\n{", """void main()
{
#ifdef CKGL_SHADER_SCISSOR
    vec2 at = gl_FragCoord.xy;
    if (any(lessThan(at, ckScissor.xy)) || any(greaterThanEqual(at, ckScissor.zw)))
        discard;
#endif
""", 1)
    yield "Fragment", PRELUDE + uniforms(fragment) + interface(False) + """
layout(location=0) out vec4 outColor;
#ifdef CKGL_SHADER_SCISSOR
uniform vec4 ckScissor;
#endif
""" + fragment
    yield "Dither", """
layout(location=0) out vec4 outColor;
uniform sampler2D tex0;
uniform vec4 quantize;
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    const int matrix[16] = int[16](0,8,2,10, 12,4,14,6, 3,11,1,9, 15,7,13,5);
    float rank = float(matrix[(p.x & 3) + ((p.y & 3) << 2)]);
    float bias = quantize.w > 0.0 ? (rank+0.5)/16.0 : 0.5;
    vec4 c = clamp(texelFetch(tex0, p, 0), 0.0, 1.0);
    outColor.rgb = floor(c.rgb * quantize.xyz + bias) / quantize.xyz;
    outColor.a = quantize.y > 31.0 ? 1.0 :
        (quantize.x == 15.0 ? floor(c.a*15.0+0.5)/15.0 : step(0.5, c.a));
}
"""
    for layout in LAYOUTS:
        yield f"Layout{layout.value}", samplers(layout)
    for count in range(3):
        yield f"Simple{count}", samplers(LAYOUTS[0], count)
    yield "Screen", """
out vec4 v_texcoord0;
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    v_texcoord0 = vec4(p,0,1);
    gl_Position = vec4(2.0*p-1.0,0,1);
}
"""
    post = expand("fs_postprocess.sc").replace("gl_FragColor", "outColor")
    yield "Post", """
in vec4 v_texcoord0;
uniform vec4 u_postParams;
layout(location=0) out vec4 outColor;
#define SAMPLER2D(name,index) uniform sampler2D name
#define texture2D texture
""" + post


def validate(compiler, programs):
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        def check(name, prefix, stage):
            path = directory / f"{name}.{stage}"
            path.write_text("#version 330 core\n" + prefix + programs[name])
            subprocess.run([compiler, str(path)], check=True)
            return path
        check("Dither", "", "frag")
        check("Post", "", "frag")
        check("Screen", "", "vert")
        fragment = check("Fragment", "#define COMPARE_COUNT 0\n" + programs["Simple0"], "frag")
        for clip in range(2):
            prefix = f"#define CKFF_VS_CLIP_DISTANCE {clip}\n"
            geometry = check("ClipTriangles", prefix, "geom")
            for name in ("Vertex", "PositionT"):
                check(name, prefix, "vert")
                vertex = check(name, prefix + "#define CKGL_CLIP_TRIANGLES 1\n", "vert")
                subprocess.run([compiler, "-l", str(vertex), str(geometry), str(fragment)], check=True)
        for name in ("Simple0", "Simple1", "Simple2", "Layout0", "Layout1", "Layout2"):
            for count in range({"Layout0": 9, "Layout1": 5, "Layout2": 5}.get(name, 1)):
                check("Fragment", f"#define COMPARE_COUNT {count}\n" + programs[name], "frag")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("--validate", metavar="GLSLANG")
    args = parser.parse_args()
    programs = dict(sources())
    if args.validate:
        validate(args.validate, programs)
    lines = ["// Generated GLSL 330. Edit the shared shader model or generate.py.", "namespace CKGLShaders {"]
    names = ", ".join(f'"{field}"' for _, field in ATTRIBUTES)
    lines.append("constexpr const char *Attributes[] = {" + names + "};")
    for name, source in programs.items():
        # MSVC limits the size of an individual raw string literal.
        chunks = [source[i:i+8000] for i in range(0, len(source), 8000)]
        lines.append(f"constexpr char {name}[] =")
        lines.append("\n".join(f'R"glsl({part})glsl"' for part in chunks) + ";")
    lines.append("}\n")
    write_if_changed(args.output, "\n".join(lines))


if __name__ == "__main__":
    main()
