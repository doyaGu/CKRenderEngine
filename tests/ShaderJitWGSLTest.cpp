#include "CKJitBuilder.h"
#include "CKJitWGSL.h"
#include <cstdio>
#include <cstring>

int main()
{
    CKJitVertexShader vs;
    CKJitFragmentShader fs;
    CKJitWGSLLayout layout;
    XArray<char> source;
    if (CKJitEmitWGSL(vs, fs, layout, source))
        return 1;

    CKJitBuilder v(1), f(1);
    auto position = v.Input({0, 4, CKJIT_INPUT_ATTRIBUTE});
    auto color = v.Input({4, 4, CKJIT_INPUT_ATTRIBUTE});
    auto plane = v.Component(position, 0);
    if (!v.FinishVertex(position, {{15, CKJIT_INPUT_FLAT, color}, {8, CKJIT_INPUT_SMOOTH, position}}, vs,
                        {plane}))
        return 2;
    auto tint = f.Input({15, 4, CKJIT_INPUT_FLAT});
    if (!f.Finish(tint, {}, fs))
        return 3;
    layout.attributes[0] = 3;
    layout.defaults[4][3] = 1.f;
    layout.clampDepth = true;
    if (!CKJitEmitWGSL(vs, fs, layout, source))
        return 4;
    if (!std::strstr(source.Begin(), "@location(0) @interpolate(flat)") ||
        std::strstr(source.Begin(), "@location(15)") || std::strstr(source.Begin(), "@location(4)") ||
        !std::strstr(source.Begin(), "@builtin(frag_depth)") || !std::strstr(source.Begin(), "discard;")) {
        std::fprintf(stderr, "%s\n", source.Begin());
        return 5;
    }
    layout.nativeClip = true;
    layout.clampDepth = false;
    if (!CKJitEmitWGSL(vs, fs, layout, source) ||
        std::strstr(source.Begin(), "enable clip_distances;") != source.Begin() ||
        std::strstr(source.Begin(), "@builtin(frag_depth)"))
        return 6;
    // A complete WGSL module can exceed the 16-bit length of XString.
    CKJitBuilder large(1);
    auto input = large.Input({15, 4, CKJIT_INPUT_FLAT});
    auto result = input;
    for (int i = 0; i < 3500; ++i)
        result = large.Add(result, input);
    CKJitFragmentShader longFragment;
    if (!large.Finish(result, {}, longFragment) || !CKJitEmitWGSL(vs, longFragment, layout, source))
        return 8;
    if (source.Size() <= 65536 || source.Back() ||
        std::strlen(source.Begin()) + 1 != size_t(source.Size()) ||
        !std::strstr(source.Begin(), "return FOut("))
        return 9;

    vs.Outputs[0].Kind = CKJIT_INPUT_SMOOTH;
    return CKJitEmitWGSL(vs, fs, layout, source) ? 7 : 0;
}
